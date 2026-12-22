/* SPDX-License-Identifier: GPL-2.0-or-later */
// ONNX Runtime 1.23 plugin EP for Windows ML. Only fuse a graph when the
// actual model, constants and selected device satisfy the V83 contract.
#include "ort/onnxruntime_c_api.h"
#include "qconv_tiles.h"
#include "ort_matrix.h"
#include "vip_device.h"
#include "vip_float_conv.h"
#include "ort_nbg.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#if defined(_M_ARM64)
#include <arm64_neon.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {
struct Factory : OrtEpFactory {
    const OrtApi *api;
};

struct Provider : OrtEp {
    const OrtApi *api;
    SUNXI_NPU_EP_HANDLE device;
    uint32_t capabilities = 0;
    ~Provider() { SunxiNpuEpClose(device); }
};

struct FloatBinding {
    sunxi::ortops::Tensor in[3], y;
    size_t count = 0, slot[3] = {};
    std::unique_ptr<uint8_t[]> constant[3];
};

struct Plan {
    std::unique_ptr<FloatBinding> floating;
    sunxi::Plane plane;
    unsigned groups = 1, inputs = 0, outputs = 0, depth = 0;
    uint8_t xZero = 0, yZero = 0, xSign = 0, ySign = 0;
    int same = 0; // 1 = SAME_UPPER, -1 = SAME_LOWER
    bool geometry(unsigned batch, sunxi::Plane &p, bool fp = false) const {
        if (!batch || batch > sunxi::MaxBatch || !p.h || !p.w ||
            p.h > sunxi::MaxPlane || p.w > sunxi::MaxPlane) return false;
        if (same) {
            for (unsigned i = 0; i < 2; ++i) {
                unsigned n = i ? p.w : p.h;
                unsigned end = (n - 1) / p.stride[i] * p.stride[i] + p.extent(i);
                unsigned extra = end > n ? end - n : 0;
                p.pad[i] = (extra + (same < 0 ? 1u : 0u)) / 2;
                p.pad[i + 2] = extra - p.pad[i];
            }
        }
        return p.valid(fp) && size_t(batch) * inputs * p.h * p.w <= sunxi::MaxTensorBytes &&
               size_t(batch) * outputs * p.rows() * p.cols() <= sunxi::MaxTensorBytes;
    }
    struct Filter {
        uint8_t weights[SUNXI_WIDE_WEIGHTS];
        uint32_t bias, scale;
        float scaleF;
        int32_t int16Center;
        uint32_t int16Bias;
        bool int16PosAmbig;
        bool int16NegAmbig;
        sunxi::Requantization rounding;
    };
    std::unique_ptr<Filter[]> filter;
};

struct Kernel : OrtNodeComputeInfo {
    Provider *provider;
    Plan conv;
    sunxi::ortops::Op op;
    sunxi::ortops::FloatMatrix matrix;
    std::unique_ptr<sunxi::ortops::NbgContext> graph;
};

static bool Ok(const OrtApi *api, OrtStatus *status)
{
    if (!status) return true;
    api->ReleaseStatus(status);
    return false;
}

static bool Attributes(const OrtApi *api, const OrtNode *node, Plan &plan)
{
    size_t count = 0;
    bool pads = false, autoPad = false;
    const OrtOpAttr *attrs[6] = {};
    if (!Ok(api, api->Node_GetNumAttributes(node, &count)) || count > 6) return false;
    if (count && !Ok(api, api->Node_GetAttributes(node, attrs, count))) return false;
    for (size_t i = 0; i < count; ++i) {
        const char *name = nullptr;
        if (!Ok(api, api->OpAttr_GetName(attrs[i], &name)) || !name) return false;
        int64_t values[4] = {};
        size_t bytes = 0;
        if (strcmp(name, "auto_pad") == 0) {
            char mode[16] = {};
            if (!Ok(api, api->ReadOpAttr(attrs[i], ORT_OP_ATTR_STRING, mode, sizeof(mode), &bytes)) ||
                bytes >= sizeof(mode)) return false;
            if (!strcmp(mode, "NOTSET")) continue;
            autoPad = true;
            if (!strcmp(mode, "SAME_UPPER")) plan.same = 1;
            else if (!strcmp(mode, "SAME_LOWER")) plan.same = -1;
            else if (strcmp(mode, "VALID")) return false;
            continue;
        }
        const size_t length = !strcmp(name, "group") ? 1 : !strcmp(name, "pads") ? 4 : 2;
        const auto type = length == 1 ? ORT_OP_ATTR_INT : ORT_OP_ATTR_INTS;
        if (!Ok(api, api->ReadOpAttr(attrs[i], type, values, sizeof(values), &bytes)) ||
            bytes != length * sizeof(int64_t)) return false;
        if (length == 1) {
            if (values[0] < 1 || values[0] > sunxi::MaxChannels) return false;
            plan.groups = static_cast<unsigned>(values[0]);
        } else if (!strcmp(name, "kernel_shape")) {
            if (values[0] != plan.plane.kernel || values[1] != plan.plane.kernel) return false;
        } else if (length == 4) {
            pads = true;
            for (size_t j = 0; j < 4; ++j) {
                if (values[j] < 0 || values[j] > 64) return false;
                plan.plane.pad[j] = static_cast<unsigned>(values[j]);
            }
        } else {
            const bool stride = !strcmp(name, "strides");
            if (!stride && strcmp(name, "dilations")) return false;
            for (size_t j = 0; j < 2; ++j) {
                if (values[j] < 1 || values[j] > (stride ? 2 : 32)) return false;
                (stride ? plan.plane.stride : plan.plane.dilation)[j] = static_cast<unsigned>(values[j]);
            }
        }
    }
    return !(pads && autoPad);
}

static bool Tensor(const OrtApi *api, const OrtValueInfo *value, ONNXTensorElementDataType type,
                   int64_t dims[4], size_t *rank)
{
    const OrtTypeInfo *info = nullptr;
    const OrtTensorTypeAndShapeInfo *tensor = nullptr;
    ONNXTensorElementDataType actual;
    return value && Ok(api, api->GetValueInfoTypeInfo(value, &info)) && info &&
        Ok(api, api->CastTypeInfoToTensorInfo(info, &tensor)) && tensor &&
        Ok(api, api->GetTensorElementType(tensor, &actual)) && actual == type &&
        Ok(api, api->GetDimensionsCount(tensor, rank)) && *rank <= 4 &&
        Ok(api, api->GetDimensions(tensor, dims, *rank));
}

#include "ort_float_conv.inl"

static bool Lower(const OrtApi *api, const OrtNode *node, Plan &op, const OrtGraph *partition = nullptr)
{
    const char *name = nullptr, *domain = nullptr;
    size_t count = 0;
    const OrtValueInfo *in[9] = {};
    const OrtValueInfo *out[1] = {};
    if (!Ok(api, api->Node_GetOperatorType(node, &name)) || !name) return false;
    if (!std::strcmp(name,"Conv")) return LowerFloatConv(api,node,partition,op);
    if (strcmp(name, "QLinearConv") ||
        !Ok(api, api->Node_GetDomain(node, &domain)) ||
        (domain && *domain && strcmp(domain, "ai.onnx")) ||
        !Ok(api, api->Node_GetNumInputs(node, &count)) || (count != 8 && count != 9) ||
        !Ok(api, api->Node_GetInputs(node, in, count)) ||
        !Ok(api, api->Node_GetOutputs(node, out, 1))) return false;

    constexpr auto u8 = ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8;
    constexpr auto s8 = ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8;
    constexpr auto fp = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
    constexpr auto i32 = ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32;
    int64_t dims[4] = {}, inputDims[4] = {}, outputDims[4] = {};
    size_t rank = 0;
    const auto quant = [&](const OrtValueInfo *arg, int64_t *shape, uint8_t &sign) {
        sign = 0;
        if (!Tensor(api, arg, u8, shape, &rank)) {
            sign = 128;
            if (!Tensor(api, arg, s8, shape, &rank)) return false;
        }
        return rank == 4;
    };
    uint8_t wSign = 0;
    if (!quant(in[0], inputDims, op.xSign) || !quant(out[0], outputDims, op.ySign) ||
        !quant(in[3], dims, wSign) || dims[0] < 1 || dims[0] > sunxi::MaxChannels ||
        dims[1] < 1 || dims[1] > sunxi::MaxChannels ||
        (dims[2] != 1 && dims[2] != 3) || dims[2] != dims[3]) return false;
    op.plane.kernel = static_cast<unsigned>(dims[2]);
    if (!Attributes(api, node, op)) return false;
    op.depth = static_cast<unsigned>(dims[1]);
    op.inputs = op.depth * op.groups;
    op.outputs = static_cast<unsigned>(dims[0]);
    if (op.inputs > sunxi::MaxChannels || op.outputs % op.groups ||
        op.plane.hwDepth(op.depth) > SUNXI_WIDE_CHANNELS ||
        (inputDims[1] != -1 && inputDims[1] != op.inputs) ||
        (outputDims[1] != -1 && outputDims[1] != op.outputs) ||
        (outputDims[0] != -1 && inputDims[0] != -1 && inputDims[0] != outputDims[0])) return false;
    for (unsigned d = 0; d < 4; ++d) {
        const int64_t limit = d ? sunxi::MaxPlane : sunxi::MaxBatch;
        if (inputDims[d] == 0 || outputDims[d] == 0 || inputDims[d] < -1 || outputDims[d] < -1 ||
            inputDims[d] > limit || outputDims[d] > limit) return false;
    }
    if (inputDims[2] > 0 && inputDims[3] > 0) {
        auto p = op.plane;
        p.h = static_cast<unsigned>(inputDims[2]);
        p.w = static_cast<unsigned>(inputDims[3]);
        if (!op.geometry(inputDims[0] < 0 ? 1u : static_cast<unsigned>(inputDims[0]), p) ||
            (outputDims[2] > 0 && outputDims[2] != p.rows()) ||
            (outputDims[3] > 0 && outputDims[3] != p.cols())) return false;
    }
    const auto wt = wSign ? s8 : u8;
    const ONNXTensorElementDataType types[] = {
        op.xSign ? s8 : u8, fp, op.xSign ? s8 : u8, wt, fp, wt, fp, op.ySign ? s8 : u8, i32};
    const void *data[9] = {};
    bool perChannel[9] = {};
    for (size_t i = 1; i < count; ++i) {
        const OrtValue *init = nullptr;
        if (!Tensor(api, in[i], types[i], dims, &rank)) return false;
        if (i == 3) {
            if (rank != 4 || dims[0] != op.outputs || dims[1] != op.depth || dims[2] != op.plane.kernel || dims[3] != op.plane.kernel)
                return false;
        } else if (i == 8) {
            if (rank != 1 || dims[0] != op.outputs) return false;
        } else if ((i == 4 || i == 5) && rank == 1 && dims[0] == op.outputs) {
            perChannel[i] = true;
        } else if (rank > 1 || (rank && dims[0] != 1)) return false;
        if (!Ok(api, api->ValueInfo_GetInitializerValue(in[i], &init)) || !init ||
            !Ok(api, api->GetTensorData(init, &data[i])) || !data[i]) return false;
    }
    const float x = *static_cast<const float *>(data[1]);
    const float y = *static_cast<const float *>(data[6]);
    if (!(x > 0 && y > 0)) return false;
    op.filter.reset(new (std::nothrow) Plan::Filter[op.outputs]{});
    if (!op.filter) return false;
    op.xZero = *static_cast<const uint8_t *>(data[2]) ^ op.xSign;
    op.yZero = *static_cast<const uint8_t *>(data[7]) ^ op.ySign;
    for (unsigned i = 0; i < op.outputs; ++i) {
        if (static_cast<const uint8_t *>(data[5])[perChannel[5] ? i : 0] != (128 ^ wSign)) return false;
        const float w = static_cast<const float *>(data[4])[perChannel[4] ? i : 0];
        const float scale = x * w / y;
        if (!(w > 0) || !std::isnormal(scale)) return false;
        auto &f = op.filter[i];
        memcpy(&f.scale, &scale, sizeof(scale));
        f.rounding.prepare(scale, op.yZero);
        const unsigned filterBytes = op.depth * op.plane.kernel * op.plane.kernel;
        op.plane.filter(f.weights, static_cast<const uint8_t *>(data[3]) + i * filterBytes, op.depth, wSign);
        if (count == 9) memcpy(&f.bias, static_cast<const uint8_t *>(data[8]) + i * 4, 4);
        uint32_t margin = op.plane.hwDepth(op.depth) * 9u * 255u * 128u;
        if (f.bias > 0x7fffffffu - margin && f.bias < 0x80000000u + margin) return false;
        f.scaleF = scale;
        {
            const unsigned taps = op.depth * op.plane.kernel * op.plane.kernel;
            const double s = static_cast<double>(scale);
            const double accLo = std::floor((-0.5 - static_cast<double>(op.yZero)) / s);
            const double accHi = std::ceil((255.5 - static_cast<double>(op.yZero)) / s);
            double ideal = 0.0;
            if (accHi - accLo <= 65534.0) {
                ideal = std::nearbyint(0.5 * (accLo + accHi));
            } else if (op.yZero == 0u) {
                ideal = (accLo + 32767.0 > 0.0) ? (accLo + 32767.0) : 0.0;
            } else if (op.yZero == 255u) {
                ideal = (accHi - 32766.0 < 0.0) ? (accHi - 32766.0) : 0.0;
            }
            int32_t center = 0;
            if (ideal >= -1.0e9 && ideal <= 1.0e9) {
                const int32_t cand = static_cast<int32_t>(ideal);
                const int64_t shifted = static_cast<int64_t>(static_cast<int32_t>(f.bias)) - static_cast<int64_t>(cand);
                const int64_t m64 = static_cast<int64_t>(taps) * 255LL * 128LL + 65536LL;
                if (shifted <= 0x7fffffffLL - m64 && shifted >= -0x80000000LL + m64) center = cand;
            }
            f.int16Center = center;
            f.int16Bias = static_cast<uint32_t>(static_cast<int32_t>(f.bias) - center);
            const double posEdge = (32767.0 + static_cast<double>(center)) * s + static_cast<double>(op.yZero);
            const double negEdge = (-32768.0 + static_cast<double>(center)) * s + static_cast<double>(op.yZero);
            f.int16PosAmbig = (posEdge < 255.5);
            f.int16NegAmbig = (negEdge > -0.5);
        }
    }
    return true;
}

static OrtStatus *ORT_API_CALL Capability(OrtEp *ep, const OrtGraph *graph,
                                          OrtEpGraphSupportInfo *support) noexcept
{
    const auto *api = static_cast<Provider *>(ep)->api;
    size_t count = 0;
    if (auto *st = api->Graph_GetNumNodes(graph, &count)) return st;
    if (!count) return nullptr;
    std::unique_ptr<const OrtNode *[]> nodes(new (std::nothrow) const OrtNode *[count]);
    if (!nodes) return api->CreateStatus(ORT_FAIL, "NPU node allocation failed");
    if (auto *st = api->Graph_GetNodes(graph, nodes.get(), count)) return st;
    OrtNodeFusionOptions options = {};
    options.ort_version_supported = ORT_API_VERSION;
    // Compile copies the weights, bias and quantization parameters.
    options.drop_constant_initializers = true;
    for (size_t i = 0; i < count; ++i) {
        Plan op = {};
        sunxi::ortops::Op other;
        sunxi::ortops::FloatMatrix matrix;
        std::unique_ptr<sunxi::ortops::NbgContext> context;
        if (!Lower(api, nodes[i], op) && !other.lower(api, nodes[i]) && !matrix.lower(api, nodes[i]) &&
            !sunxi::ortops::NbgContext::lower(api, static_cast<Provider *>(ep)->capabilities,
                                             nodes[i], nullptr, context)) continue;
        if (auto *st = api->GetEpApi()->EpGraphSupportInfo_AddNodesToFuse(
                support, &nodes[i], 1, &options)) return st;
    }
    return nullptr;
}

struct NpuProfileStats {
    bool enabled = false;
    bool inited = false;
    double pwMs = 0, pwSubMs = 0, pwSatMs = 0, dwMs = 0, dwSubMs = 0, dwSatMs = 0, conv3Ms = 0, c3SatMs = 0, addMs = 0, matMs = 0, poolMs = 0, otherOpMs = 0;
    unsigned pwCalls = 0, pwBatches = 0, pwSatFilters = 0, pwSatCalls = 0;
    unsigned dwCalls = 0, dwSatFilters = 0, conv3Calls = 0, c3SatFilters = 0, addCalls = 0, matCalls = 0, poolCalls = 0, otherOpCalls = 0;
    void init() {
        if (!inited) {
            inited = true;
#if defined(_MSC_VER)
            char *val = nullptr;
            size_t len = 0;
            if (_dupenv_s(&val, &len, "SUNXI_NPU_PROFILE") == 0 && val) {
                enabled = (val[0] == '1');
                std::free(val);
            }
#else
            const char *val = std::getenv("SUNXI_NPU_PROFILE");
            enabled = (val && val[0] == '1');
#endif
        }
    }
    void dumpAndReset() {
        std::fprintf(stderr,
            "NPU_PROF: PW=%.2fms(sub=%.2f,sat=%u/%.2f) DW=%.2fms(sub=%.2f,sat=%u/%.2f) C3=%.2fms(sat=%u/%.2f) ADD=%.2f MAT=%.2f POOL=%.2f OTH=%.2f TOT=%.2fms\n",
            pwMs, pwSubMs, pwSatFilters, pwSatMs,
            dwMs, dwSubMs, dwSatFilters, dwSatMs,
            conv3Ms, c3SatFilters, c3SatMs,
            addMs, matMs, poolMs, otherOpMs,
            pwMs + dwMs + conv3Ms + addMs + matMs + poolMs + otherOpMs);
        pwMs = pwSubMs = pwSatMs = dwMs = dwSubMs = dwSatMs = conv3Ms = c3SatMs = addMs = matMs = poolMs = otherOpMs = 0;
        pwCalls = pwBatches = pwSatFilters = pwSatCalls = 0;
        dwCalls = dwSatFilters = conv3Calls = c3SatFilters = addCalls = matCalls = poolCalls = otherOpCalls = 0;
    }
};
static thread_local NpuProfileStats tlsProf;

#include "ort_bank.inl"
#include "ort_bank_pointwise.inl"

static OrtStatus *ORT_API_CALL Run(OrtNodeComputeInfo *info, void *, OrtKernelContext *ctx)
{
    auto *kernel = static_cast<Kernel *>(info);
    const auto *api = kernel->provider->api;
    tlsProf.init();
    const bool prof = tlsProf.enabled;
    const auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (kernel->conv.floating)
        return RunFloatConv(api,kernel->provider->device,kernel->conv,ctx);
    if (kernel->graph) return kernel->graph->compute(api, kernel->provider->device, ctx);
    if (kernel->matrix.operands) return kernel->matrix.compute(api, kernel->provider->device, ctx);
    if (kernel->op.kind != sunxi::ortops::Kind::None) {
        auto *st = kernel->op.compute(api, kernel->provider->device, ctx);
        if (prof) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            const auto k = kernel->op.kind;
            if (k == sunxi::ortops::Kind::Add) { tlsProf.addMs += ms; ++tlsProf.addCalls; }
            else if (k == sunxi::ortops::Kind::Matrix) { tlsProf.matMs += ms; ++tlsProf.matCalls; }
            else if (k == sunxi::ortops::Kind::Avg || k == sunxi::ortops::Kind::Max) { tlsProf.poolMs += ms; ++tlsProf.poolCalls; }
            else {
                tlsProf.otherOpMs += ms; ++tlsProf.otherOpCalls;
                if (k == sunxi::ortops::Kind::Unpack && tlsProf.pwCalls >= 20u) tlsProf.dumpAndReset();
            }
        }
        return st;
    }
    const OrtValue *input = nullptr;
    if (auto *st = api->KernelContext_GetInput(ctx, 0, &input)) return st;
    const void *data = nullptr;
    if (!input) return api->CreateStatus(ORT_INVALID_ARGUMENT, "NPU input missing");
    if (auto *st = api->GetTensorData(input, &data)) return st;
    const Plan &plan = kernel->conv;
    auto p = plan.plane;
    OrtTensorTypeAndShapeInfo *shape = nullptr;
    if (auto *st = api->GetTensorTypeAndShape(input, &shape)) return st;
    int64_t actual[4] = {};
    size_t rank = 0;
    const bool valid = Ok(api, api->GetDimensionsCount(shape, &rank)) && rank == 4 &&
                       Ok(api, api->GetDimensions(shape, actual, 4));
    api->ReleaseTensorTypeAndShapeInfo(shape);
    if (!valid || actual[0] < 1 || actual[0] > sunxi::MaxBatch || actual[1] != plan.inputs ||
        actual[2] < 1 || actual[2] > sunxi::MaxPlane || actual[3] < 1 || actual[3] > sunxi::MaxPlane)
        return api->CreateStatus(ORT_INVALID_ARGUMENT, "Invalid NPU input dimensions");
    const unsigned batch = static_cast<unsigned>(actual[0]);
    p.h = static_cast<unsigned>(actual[2]);
    p.w = static_cast<unsigned>(actual[3]);
    size_t byteCount = 0;
    if (auto *st = api->GetTensorSizeInBytes(input, &byteCount)) return st;
    if (!data || !plan.geometry(batch, p) || byteCount != size_t(batch) * plan.inputs * p.w * p.h)
        return api->CreateStatus(ORT_INVALID_ARGUMENT, "NPU convolution exceeds tensor limits");
    const int64_t dims[] = {actual[0], plan.outputs, p.rows(), p.cols()};
    OrtValue *output = nullptr;
    if (auto *st = api->KernelContext_GetOutput(ctx, 0, dims, 4, &output)) return st;
    void *result = nullptr;
    if (auto *st = api->GetTensorMutableData(output, &result)) return st;
    if (!result) return api->CreateStatus(ORT_FAIL, "NPU output missing");
    // Fast path: native V83 1x1 pointwise bank (direct NCHW, zero 3x3 pack/scatter).
    if (p.kernel == 1u && plan.groups == 1u && p.stride[0] == 1u && p.stride[1] == 1u &&
        !p.pad[0] && !p.pad[1] && !p.pad[2] && !p.pad[3] &&
        plan.depth >= 2u && plan.depth <= SUNXI_PW_BANK_MAX_DEPTH &&
        sunxi::SupportsPwBank(kernel->provider->device)) {
        bool pwOk = true;
        for (unsigned image = 0; image < batch; ++image) {
            const auto *imgSrc = static_cast<const uint8_t *>(data) + size_t(image) * plan.inputs * p.h * p.w;
            auto *imgDst = static_cast<uint8_t *>(result) + size_t(image) * plan.outputs * p.rows() * p.cols();
            const int rc = RunPointwiseBank(kernel->provider->device, plan, p, imgSrc, imgDst);
            if (rc < 0) return api->CreateStatus(ORT_EP_FAIL, "VIP9000 pointwise bank did not complete");
            if (rc > 0) {
                if (image > 0) return api->CreateStatus(ORT_EP_FAIL, "VIP9000 pointwise bank partial fallback");
                pwOk = false;
                break;
            }
        }
        if (pwOk) {
            if (prof) {
                tlsProf.pwMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                ++tlsProf.pwCalls;
            }
            return nullptr;
        }
    }
    // Fast path: native V83 8-core INT16 3x3 and depthwise 3x3 bank (direct NCHW strips).
    if (p.kernel == 3u && p.dilation[0] == 1u && p.dilation[1] == 1u &&
        (p.stride[0] == 1u || p.stride[0] == 2u) && p.stride[1] == p.stride[0] &&
        plan.outputs >= 2u &&
        (plan.groups == 1u || (plan.groups == plan.outputs && plan.depth == 1u)) &&
        sunxi::SupportsConv3x3Multi(kernel->provider->device)) {
        bool c3Ok = true;
        for (unsigned image = 0; image < batch; ++image) {
            const auto *imgSrc = static_cast<const uint8_t *>(data) + size_t(image) * plan.inputs * p.h * p.w;
            auto *imgDst = static_cast<uint8_t *>(result) + size_t(image) * plan.outputs * p.rows() * p.cols();
            const int rc = RunConv3x3MultiBank(kernel->provider->device, plan, p, imgSrc, imgDst);
            if (rc < 0) return api->CreateStatus(ORT_EP_FAIL, "VIP9000 3x3 multi-core bank did not complete");
            if (rc > 0) {
                if (image > 0) return api->CreateStatus(ORT_EP_FAIL, "VIP9000 3x3 multi-core bank partial fallback");
                c3Ok = false;
                break;
            }
        }
        if (c3Ok) {
            if (prof) {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (plan.groups > 1u) { tlsProf.dwMs += ms; ++tlsProf.dwCalls; }
                else { tlsProf.conv3Ms += ms; ++tlsProf.conv3Calls; }
            }
            return nullptr;
        }
    }
    // Use per-invocation scratch. A session can be run concurrently and
    // may share a compiled plan across calls. Allocation failure leaves the
    // original single-tile transport available before any work is submitted.
    std::unique_ptr<SUNXI_NPU_ESCAPE_BATCH> tiles;
    if (sunxi::SupportsTileBatch(kernel->provider->device))
        tiles.reset(new (std::nothrow) SUNXI_NPU_ESCAPE_BATCH{});
    SUNXI_QCONV_WIDE op = {};
    op.InputZero = plan.xZero;
    op.OutputZero = plan.yZero;
    op.FilterZero = 128;
    const unsigned multiplier = plan.outputs / plan.groups;
    // Every output filter in this group consumes the same spatial layout.
    // Keep one packed group per invocation, never in a shared ORT kernel.
    const bool independent = multiplier == 1 && plan.groups > 1 &&
                              sunxi::SupportsBank(kernel->provider->device,true);
    bool useLargeBank = sunxi::SupportsLargeBank(kernel->provider->device,independent);
    const bool useLarge3x3 = useLargeBank && p.kernel != 1u &&
                             sunxi::SupportsLarge3x3(kernel->provider->device);
    const sunxi::TileGrid grid(p,plan.depth,tiles != nullptr,useLargeBank,useLarge3x3);
    const size_t packedBytes = size_t(grid.tiles) * grid.inputBytes();
    const unsigned bankLimit = useLargeBank ? SUNXI_LARGE_BANK_FILTERS : SUNXI_BANK_FILTERS;
    const unsigned sets = independent ? (plan.outputs < bankLimit ?
                                        plan.outputs : bankLimit) : 1u;
    // Reuse exception-free thread-local scratch across nodes (safe for concurrent sessions).
    struct TlsBuf {
        std::unique_ptr<uint8_t[]> ptr;
        size_t cap = 0;
        uint8_t *ensure(size_t n) {
            if (cap < n) {
                std::unique_ptr<uint8_t[]> next(new (std::nothrow) uint8_t[n]);
                if (!next) return nullptr;
                ptr = std::move(next);
                cap = n;
            }
            return ptr.get();
        }
    };
    thread_local TlsBuf tlsPacked, tlsBank;
    uint8_t *packed = nullptr;
    uint8_t *bank = nullptr;
    if ((multiplier > 1 || independent) && packedBytes <= (4u << 20) / sets)
        packed = tlsPacked.ensure(sets * packedBytes);
    if (packed && useLargeBank)
        bank = tlsBank.ensure(SUNXI_LARGE_BANK_MAX_BYTES);
    if (!bank) {
        useLargeBank = false;
        if (packed && !useLarge3x3 && sunxi::SupportsBank(kernel->provider->device,independent))
            bank = tlsBank.ensure(SUNXI_BANK_MAX_BYTES);
    }
    for (unsigned plane = 0; plane < batch * plan.outputs; ++plane) {
        const unsigned i = plane % plan.outputs;
        const unsigned image = plane / plan.outputs;
        auto &f = plan.filter[i];
        memcpy(op.Filter, f.weights, 9u * p.hwDepth(plan.depth));
        op.ScaleBits = f.scale;
        op.BiasBits = f.bias;
        auto src = static_cast<const uint8_t *>(data) + (image * plan.inputs + (i / multiplier) * plan.depth) * p.h * p.w;
        const unsigned left = independent ? plan.outputs - i : multiplier - (i % multiplier);
        const unsigned maxFilters = useLargeBank ? SUNXI_LARGE_BANK_FILTERS : SUNXI_BANK_FILTERS;
        unsigned count = left < maxFilters ? left : maxFilters;
        if (useLargeBank && independent && count > 1) {
            SUNXI_NPU_BANK_LARGE probe = {};
            probe.Width = grid.width();
            probe.Height = grid.height();
            probe.Depth = static_cast<uint8_t>(grid.channels);
            probe.Tiles = 1;
            probe.Independent = 1;
            while (count > 1) {
                probe.Filters = static_cast<uint8_t>(count);
                if (SunxiLargeBankBytes(&probe)) break;
                --count;
            }
        }
        if (packed && i % multiplier == 0) {
            const unsigned inputs = independent && bank ? count : 1u;
            for (unsigned fidx = 0; fidx < inputs; ++fidx) {
                const auto *group = src + size_t(fidx)*plan.depth*p.h*p.w;
                auto *base = packed + fidx*packedBytes;
                for (unsigned t = 0; t < grid.tiles; ++t)
                    grid.pack(t,group,base + size_t(t) * grid.inputBytes(),op.InputZero,plan.xSign);
            }
        }
        auto dst = static_cast<uint8_t *>(result) + plane * p.rows() * p.cols();
        if (bank && (count > 1 || (useLargeBank && sunxi::SupportsLargeBankDyn(kernel->provider->device, independent)))) {
            const int status = useLargeBank
                ? RunFilterBankLarge(kernel->provider->device,plan,grid,packed,dst,i,count,
                                     independent,bank)
                : RunFilterBank(kernel->provider->device,plan,grid,packed,dst,i,count,
                                independent,bank);
            if (status < 0) return api->CreateStatus(ORT_EP_FAIL, "VIP9000 filter bank did not complete");
            if (!status) {
                plane += count-1u;
                continue;
            }
            bank = nullptr;
            useLargeBank = false;
        }
        if (sunxi::RunPlane(kernel->provider->device, op, p, plan.depth, src, dst, nullptr, plan.xSign, plan.ySign, &f.rounding, tiles.get(), useLarge3x3 ? nullptr : packed))
            return api->CreateStatus(ORT_EP_FAIL, "VIP9000 QLinearConv tile did not complete");
    }
    if (prof) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (plan.groups > 1u) { tlsProf.dwMs += ms; ++tlsProf.dwCalls; }
        else { tlsProf.conv3Ms += ms; ++tlsProf.conv3Calls; }
    }
    return nullptr;
}

static void ORT_API_CALL ReleaseKernels(OrtEp *, OrtNodeComputeInfo **infos, size_t count) noexcept
{
    for (size_t i = 0; i < count; ++i) {
        delete static_cast<Kernel *>(infos[i]);
        infos[i] = nullptr;
    }
}

static OrtStatus *ORT_API_CALL CompileNodes(OrtEp *ep, const OrtGraph **graphs, const OrtNode **,
    size_t count, OrtNodeComputeInfo **infos, OrtNode **contexts) noexcept
{
    auto *provider = static_cast<Provider *>(ep);
    const auto *api = provider->api;
    for (size_t i = 0; i < count; ++i) {
        if (contexts) contexts[i] = nullptr;
        const OrtNode *node = nullptr;
        size_t n = 0;
        std::unique_ptr<Kernel> k(new (std::nothrow) Kernel{});
        if (!k || !Ok(api, api->Graph_GetNumNodes(graphs[i], &n)) || n != 1 ||
            !Ok(api, api->Graph_GetNodes(graphs[i], &node, 1)) ||
            (!Lower(api, node, k->conv, graphs[i]) && !k->op.lower(api, node, graphs[i]) && !k->matrix.lower(api, node) &&
             !sunxi::ortops::NbgContext::lower(api, provider->capabilities, node, graphs[i], k->graph))) {
            ReleaseKernels(ep, infos, i);
            return api->CreateStatus(ORT_EP_FAIL, "Invalid VIP9000 partition");
        }
        k->provider = provider;
        k->ort_version_supported = ORT_API_VERSION;
        k->CreateState = [](OrtNodeComputeInfo *self, OrtNodeComputeContext *, void **state)
            -> OrtStatus * { *state = self; return nullptr; };
        k->ReleaseState = [](OrtNodeComputeInfo *, void *) {};
        k->Compute = Run;
        infos[i] = k.release();
    }
    return nullptr;
}

static bool OpenVip(SUNXI_NPU_EP_HANDLE *handle, uint64_t &luid, uint32_t *caps = nullptr,
                    const uint64_t *target = nullptr)
{
    if (target ? SunxiNpuEpOpenByLuid(*target,handle) : SunxiNpuEpOpen(handle)) return false;
    SUNXI_NPU_EP_DEVICE_INFO info = {};
    if (!SunxiNpuEpQueryDeviceInfo(*handle, &info) &&
        (info.Capabilities & SUNXI_NPU_CAP_QCONV3) &&
        info.ChipId == 0x9000 && info.ChipRev == 0x9202 && info.CustomerId == 0x1000003b) {
        if (caps) *caps = info.Capabilities;
        luid = (static_cast<uint64_t>(static_cast<uint32_t>(info.AdapterLuidHigh)) << 32) |
               info.AdapterLuidLow;
        if (!target || *target == luid) return true;
    }
    SunxiNpuEpClose(*handle);
    *handle = nullptr;
    return false;
}

static bool MatchDevice(const OrtApi *api, const OrtHardwareDevice *const *devices,
                        size_t count, uint64_t luid, size_t &index)
{
    sunxi::AdapterMatch match{luid};
    for (size_t i = 0; i < count; ++i) {
        if (!devices[i] || api->HardwareDevice_Type(devices[i]) != OrtHardwareDeviceType_NPU) continue;
        const auto *metadata = api->HardwareDevice_Metadata(devices[i]);
        match.consider(i, api->HardwareDevice_VendorId(devices[i]),
                       metadata ? api->GetKeyValue(metadata, "LUID") : nullptr);
    }
    return match.select(index);
}

static OrtStatus *ORT_API_CALL Devices(OrtEpFactory *factory, const OrtHardwareDevice *const *devices,
    size_t count, OrtEpDevice **out, size_t capacity, size_t *used) noexcept
{
    const auto *api = static_cast<Factory *>(factory)->api;
    *used = 0;
    if (!capacity) return nullptr;
    auto unwind = [&](OrtStatus *failure) {
        while (*used) {
            --*used;
            api->GetEpApi()->ReleaseEpDevice(out[*used]);
            out[*used] = nullptr;
        }
        return failure;
    };
    // A DXCore LUID is only a candidate. Require an exact KMT open and
    // verify the silicon before exposing that device. If DXCore omits
    // the identifier, both the KMT and metadata match must be unique.
    for (size_t i = 0; i < count; ++i) {
        const auto *hw = devices[i];
        if (!hw || api->HardwareDevice_Type(hw) != OrtHardwareDeviceType_NPU) continue;
        const auto *props = api->HardwareDevice_Metadata(hw);
        const char *key = props ? api->GetKeyValue(props,"LUID") : nullptr;
        uint64_t target = 0, id = 0;
        const bool explicitId = key && *key;
        if (explicitId && !sunxi::ParseLuid(key,target)) continue;
        SUNXI_NPU_EP_HANDLE handle = nullptr;
        if (!OpenVip(&handle,id,nullptr,explicitId ? &target : nullptr)) continue;
        SunxiNpuEpClose(handle);
        size_t selected = 0;
        if (!MatchDevice(api,devices,count,id,selected) || selected != i) continue;
        if (*used == capacity) return unwind(api->CreateStatus(ORT_FAIL,"Too many VIP9000 adapters"));
        char luid[32] = {};
        std::snprintf(luid,sizeof(luid),"%llu",static_cast<unsigned long long>(id));
        OrtKeyValuePairs *metadata = nullptr;
        api->CreateKeyValuePairs(&metadata);
        if (!metadata) return unwind(api->CreateStatus(ORT_FAIL,"NPU metadata allocation failed"));
        api->AddKeyValuePair(metadata,sunxi::AdapterMetadata,luid);
        OrtStatus *st = api->GetEpApi()->CreateEpDevice(factory,hw,metadata,nullptr,out+*used);
        api->ReleaseKeyValuePairs(metadata);
        if (st) return unwind(st);
        ++*used;
    }
    return nullptr;
}

static OrtStatus *ORT_API_CALL CreateProvider(OrtEpFactory *factory,
    const OrtHardwareDevice *const *devices, const OrtKeyValuePairs *const *metadata, size_t count,
    const OrtSessionOptions *, const OrtLogger *, OrtEp **out) noexcept
{
    *out = nullptr;
    const auto *api = static_cast<Factory *>(factory)->api;
    if (count != 1 || !devices || !devices[0] || api->HardwareDevice_Type(devices[0]) != OrtHardwareDeviceType_NPU)
        return api->CreateStatus(ORT_INVALID_ARGUMENT, "A single VIP9000 NPU is required");
    std::unique_ptr<Provider> provider(new (std::nothrow) Provider{});
    const char *saved = metadata && metadata[0] ? api->GetKeyValue(metadata[0],sunxi::AdapterMetadata) : nullptr;
    uint64_t target = 0, luid = 0;
    size_t selected = 0;
    if (!sunxi::ParseLuid(saved,target) || !MatchDevice(api,devices,1,target,selected))
        return api->CreateStatus(ORT_EP_FAIL,"Invalid VIP9000 adapter metadata");
    if (!provider || !OpenVip(&provider->device,luid,&provider->capabilities,&target))
        return api->CreateStatus(ORT_EP_FAIL,"VIP9000 adapter changed after enumeration");
    provider->api = api;
    provider->ort_version_supported = ORT_API_VERSION;
    provider->GetName = [](const OrtEp *) noexcept { return SUNXI_NPU_EP_NAME; };
    provider->GetCapability = Capability;
    provider->Compile = CompileNodes;
    provider->ReleaseNodeComputeInfos = ReleaseKernels;
    *out = provider.release();
    return nullptr;
}
} // namespace

extern "C" SUNXI_EP_API OrtStatus *CreateEpFactories(const char *, const OrtApiBase *base,
    const OrtLogger *, OrtEpFactory **factories, size_t capacity, size_t *count)
{
    if (!count) return nullptr;
    *count = 0;
    if (!base || !capacity || !factories) return nullptr;
    const OrtApi *api = base->GetApi(ORT_API_VERSION);
    if (!api || !api->GetEpApi()) return nullptr;
    auto *f = new (std::nothrow) Factory{};
    if (!f) return api->CreateStatus(ORT_FAIL, "NPU factory allocation failed");
    f->api = api;
    f->ort_version_supported = ORT_API_VERSION;
    f->GetName = [](const OrtEpFactory *) noexcept { return SUNXI_NPU_EP_NAME; };
    f->GetVendor = [](const OrtEpFactory *) noexcept { return SUNXI_NPU_EP_VENDOR; };
    f->GetVendorId = [](const OrtEpFactory *) noexcept -> uint32_t { return 0x1f3au; };
    f->GetVersion = [](const OrtEpFactory *) noexcept { return "1.0.0"; };
    f->GetSupportedDevices = Devices;
    // ORT calls CreateDataTransfer during registration even on hosts with
    // zero matching devices. All inputs and outputs use ORT's CPU allocator.
    f->CreateDataTransfer = [](OrtEpFactory *, OrtDataTransferImpl **out) noexcept -> OrtStatus * {
        *out = nullptr;
        return nullptr;
    };
    f->CreateAllocator = [](OrtEpFactory *, const OrtMemoryInfo *, const OrtKeyValuePairs *,
                            OrtAllocator **out) noexcept -> OrtStatus * {
        *out = nullptr;
        return nullptr;
    };
    f->ReleaseAllocator = [](OrtEpFactory *, OrtAllocator *) noexcept {};
    f->IsStreamAware = [](const OrtEpFactory *) noexcept { return false; };
    f->CreateSyncStreamForDevice = [](OrtEpFactory *factory, const OrtMemoryDevice *,
                                     const OrtKeyValuePairs *, OrtSyncStreamImpl **out) noexcept {
        *out = nullptr;
        return static_cast<Factory *>(factory)->api->CreateStatus(ORT_NOT_IMPLEMENTED, "Synchronous NPU");
    };
    f->ValidateCompiledModelCompatibilityInfo = [](OrtEpFactory *, const OrtHardwareDevice *const *,
        size_t, const char *, OrtCompiledModelCompatibility *out) noexcept -> OrtStatus * {
        *out = OrtCompiledModelCompatibility_EP_NOT_APPLICABLE;
        return nullptr;
    };
    f->CreateEp = CreateProvider;
    f->ReleaseEp = [](OrtEpFactory *, OrtEp *ep) noexcept { delete static_cast<Provider *>(ep); };
    factories[0] = f;
    *count = 1;
    return nullptr;
}

extern "C" SUNXI_EP_API OrtStatus *ReleaseEpFactory(OrtEpFactory *factory)
{
    delete static_cast<Factory *>(factory);
    return nullptr;
}

static_assert(std::is_same<decltype(&CreateEpFactories), CreateEpApiFactoriesFn>::value, "ORT create ABI");
static_assert(std::is_same<decltype(&ReleaseEpFactory), ReleaseEpApiFactoryFn>::value, "ORT release ABI");

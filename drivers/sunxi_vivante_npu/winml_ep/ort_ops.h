/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ort/onnxruntime_c_api.h"
#include "vip_matrix.h"
#include <memory>
#include <initializer_list>
#include <new>

namespace sunxi {
namespace ortops {
inline bool Good(const OrtApi *api, OrtStatus *s) {
    if (!s) return true;
    api->ReleaseStatus(s);
    return false;
}

struct Tensor {
    int64_t dims[4] = {};
    size_t rank = 0, count = 1;
    ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    const void *data = nullptr;
    // Only shape-aware operators may opt into symbolic dimensions. A zero
    // count records a deferred shape, never a zero-length constant.
    bool load(const OrtApi *api, const OrtValueInfo *v, bool symbolic = false) {
        const OrtTypeInfo *ti = nullptr;
        const OrtTensorTypeAndShapeInfo *ts = nullptr;
        if (!v || !Good(api, api->GetValueInfoTypeInfo(v, &ti)) || !ti ||
            !Good(api, api->CastTypeInfoToTensorInfo(ti, &ts)) || !ts ||
            !Good(api, api->GetTensorElementType(ts, &type)) ||
            !Good(api, api->GetDimensionsCount(ts, &rank)) || rank > 4 ||
            !Good(api, api->GetDimensions(ts, dims, rank))) return false;
        bool deferred = false;
        for (size_t i = 0; i < rank; ++i) {
            if (symbolic && dims[i] == -1) {
                deferred = true;
                continue;
            }
            if (dims[i] < 1 || size_t(dims[i]) > MaxTensorBytes / count) return false;
            count *= size_t(dims[i]);
        }
        if (deferred) count = 0;
        const OrtValue *val = nullptr;
        if (!Good(api, api->ValueInfo_GetInitializerValue(v, &val))) return false;
        if (!val) return true;
        if (!count) return false;
        size_t bytes = 0;
        const size_t width = type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ? 8 :
            type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ? 2 :
            type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32 ? 4 : 1;
        return Good(api, api->GetTensorSizeInBytes(val, &bytes)) && bytes == count * width &&
               Good(api, api->GetTensorData(val, &data)) && data;
    }
    bool bind(const OrtApi *api, const OrtValue *arg, size_t width) {
        auto &t = *this;
        OrtTensorTypeAndShapeInfo *shape = nullptr;
        if (!Good(api, api->GetTensorTypeAndShape(arg, &shape)) || !shape) return false;
        size_t actualRank = 0;
        int64_t actualDims[4] = {};
        ONNXTensorElementDataType actual;
        const bool ok = Good(api, api->GetTensorElementType(shape, &actual)) && actual == t.type &&
            Good(api, api->GetDimensionsCount(shape, &actualRank)) && actualRank == t.rank &&
            Good(api, api->GetDimensions(shape, actualDims, actualRank));
        api->ReleaseTensorTypeAndShapeInfo(shape);
        if (!ok) return false;
        t.count = 1;
        for (size_t i = 0; i < actualRank; ++i) {
            if (actualDims[i] <= 0 || (t.dims[i] != -1 && t.dims[i] != actualDims[i]) ||
                size_t(actualDims[i]) > MaxTensorBytes / width / t.count) return false;
            t.dims[i] = actualDims[i];
            t.count *= size_t(actualDims[i]);
        }
        return true;
    }

    // ORT API 23 can report zero axes on an intermediate value whose
    // shape was not inferred. Supply a rank only when the operator
    // contract fixes it. The bound tensor still has to match at Run.
    void inferRank(size_t axes) {
        if (!rank && !data && axes && axes <= 4) {
            rank = axes;
            count = 0;
            for (size_t i = 0; i < rank; ++i) dims[i] = -1;
        }
    }
    bool byte() const {
        return type == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8 || type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8;
    }
    uint8_t sign() const { return type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8 ? 128 : 0; }
    bool quant(const Tensor &s, const Tensor &z, float &scale, uint8_t &zero) const {
        if (!byte() || z.type != type || s.count != 1 || z.count != 1 || !s.data || !z.data ||
            (s.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
             s.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16)) return false;
        scale = FloatValue(s.data, 0, s.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16);
        zero = *static_cast<const uint8_t *>(z.data) ^ sign();
        return std::isnormal(scale) && scale > 0;
    }
    bool same(const Tensor &other) const {
        return rank == other.rank && !std::memcmp(dims, other.dims, rank * sizeof(int64_t));
    }
    size_t from(size_t i, const Tensor &out) const {
        if (count == out.count) return i;
        size_t n = 0, pitch = 1;
        for (size_t k = 1; k <= rank; ++k) {
            size_t size = static_cast<size_t>(out.dims[out.rank - k]);
            if (dims[rank - k] != 1) n += i % size * pitch;
            pitch *= static_cast<size_t>(dims[rank - k]);
            i /= size;
        }
        return n;
    }
};

enum class Kind { None, Clip, Add, Mul, Max, Avg, Matrix, Sigmoid, Pack, Unpack, Reshape,
                  FloatAdd, FloatSub, FloatMul, FloatRelu, FloatClip, FloatPool, FloatAvg };

#include "ort_vector_shape.inl"

struct Op : VectorLayout {
    float scale = 1.f;
    uint8_t xz = 0, yz = 0, oz = 0;
    int lo = 0, hi = 255;
    unsigned runtimeSlot[2] = {0,1};
    uint8_t weights[256] = {};
    std::unique_ptr<uint8_t[]> params;
    std::unique_ptr<float[]> columnScale;
    unsigned addLeft = 0, addTerms = 0;
    int32_t addBias = 0;

    bool poolAttrs(const OrtApi *api, const OrtNode *node, size_t num, bool global) {
        const bool fp = vectorWidth > 1;
        if (a.rank != 4 || y.rank != 4 ||
            (a.dims[0] > 0 && y.dims[0] > 0 && a.dims[0] != y.dims[0]) ||
            (a.dims[1] > 0 && y.dims[1] > 0 && a.dims[1] != y.dims[1]) ||
            a.dims[2] > MaxPlane || a.dims[3] > MaxPlane || num > 8) return false;
        bool explicitPad = false;
        globalPool = global;
        if (global) {
            window[0] = unsigned(a.dims[2]);
            window[1] = unsigned(a.dims[3]);
        }
        const OrtOpAttr *attrs[8] = {};
        if (num && !Good(api, api->Node_GetAttributes(node, attrs, num))) return false;
        for (size_t i = 0; i < num; ++i) {
            const char *key = nullptr;
            int64_t v[4] = {};
            size_t bytes = 0;
            if (!Good(api, api->OpAttr_GetName(attrs[i], &key)) || !key) return false;
            if (!strcmp(key, "auto_pad")) {
                char mode[16] = {};
                if (!Good(api, api->ReadOpAttr(attrs[i], ORT_OP_ATTR_STRING, mode, sizeof(mode), &bytes)) ||
                    bytes >= sizeof(mode)) return false;
                if (!strcmp(mode,"NOTSET")) continue;
                if (!fp || global) return false;
                if (!strcmp(mode,"SAME_UPPER")) samePad = 1;
                else if (!strcmp(mode,"SAME_LOWER")) samePad = -1;
                else if (strcmp(mode,"VALID")) return false;
                continue;
            }
            const bool kernel = !strcmp(key, "kernel_shape");
            const bool dil = !strcmp(key, "dilations");
            size_t length = !strcmp(key, "pads") ? 4 :
                (kernel || dil || !strcmp(key, "strides")) ? 2 : 1;
            if (!Good(api, api->ReadOpAttr(attrs[i], length == 1 ? ORT_OP_ATTR_INT : ORT_OP_ATTR_INTS,
                                         v, sizeof(v), &bytes)) || bytes != length * sizeof(*v)) return false;
            if (length == 1) {
                if (!strcmp(key,"ceil_mode") && fp && !global) {
                    if (v[0] < 0 || v[0] > 1) return false;
                    ceilMode = v[0] != 0;
                } else if (!strcmp(key, "count_include_pad") && (kind == Kind::Avg || kind == Kind::FloatAvg)) {
                    if (v[0] < 0 || v[0] > 1) return false;
                    includePad = v[0] != 0;
                } else if (v[0] || (strcmp(key, "ceil_mode") && strcmp(key, "storage_order") &&
                                    strcmp(key, "channels_last"))) return false;
            } else {
                if (global) return false;
                for (size_t k = 0; k < length; ++k) {
                    if (v[k] < (length == 4 ? 0 : 1) || v[k] > MaxPlane) return false;
                    if (dil) {
                        if (!fp && v[k] != 1) return false;
                        dilation[k] = unsigned(v[k]);
                    } else if (length == 4) { pad[k] = unsigned(v[k]); explicitPad = true; }
                    else (kernel ? window : stride)[k] = unsigned(v[k]);
                }
            }
        }
        if (fp) {
            if (samePad && explicitPad) return false;
            if (!global && (!window[0] || !window[1] ||
                window[0]*window[1] > SUNXI_QCONV_MAX_WEIGHTS)) return false;
            VectorLayout layout = *this;
            return !a.count || layout.resolveFloat();
        }
        for (unsigned d = 0; d < 2; ++d) {
            const unsigned span = unsigned(a.dims[d+2]) + pad[d] + pad[d+2];
            if (!window[d] || window[d] <= pad[d] || window[d] <= pad[d+2] || span < window[d] ||
                y.dims[d+2] != (span - window[d]) / stride[d] + 1) return false;
        }
        return window[0] * window[1] <= SUNXI_QCONV_MAX_WEIGHTS;
    }

    bool pairSlots(const OrtApi *api, const OrtGraph *partition, const OrtValueInfo *const *inputs) {
        if (!partition) return true;
        const OrtValueInfo *ordered[2] = {};
        size_t n = 0;
        if (!Good(api,api->Graph_GetNumInputs(partition,&n)) || !n || n > 2 ||
            !Good(api,api->Graph_GetInputs(partition,ordered,n))) return false;
        for (unsigned j = 0; j < 2; ++j) {
            const char *arg = nullptr;
            if (!Good(api,api->GetValueInfoName(inputs[j],&arg)) || !arg || !*arg) return false;
            unsigned i = 0;
            for (; i < n; ++i) {
                const char *name = nullptr;
                if (!Good(api,api->GetValueInfoName(ordered[i],&name)) || !name) return false;
                if (!std::strcmp(name,arg)) break;
            }
            if (i == n) return false;
            runtimeSlot[j] = i;
        }
        return (n==1) == (runtimeSlot[0]==runtimeSlot[1]);
    }

    bool lower(const OrtApi *api, const OrtNode *node, const OrtGraph *partition = nullptr) {
        const char *name = nullptr, *domain = nullptr;
        size_t count = 0, outputs = 0, attrs = 0;
        const OrtValueInfo *inputs[9] = {}, *output[1] = {};
        if (!Good(api, api->Node_GetOperatorType(node, &name)) || !name ||
            !Good(api, api->Node_GetDomain(node, &domain)) ||
            !Good(api, api->Node_GetNumAttributes(node, &attrs)) ||
            !Good(api, api->Node_GetNumInputs(node, &count)) || !count || count > 9 ||
            !Good(api, api->Node_GetInputs(node, inputs, count)) ||
            !Good(api, api->Node_GetNumOutputs(node, &outputs)) || outputs != 1 ||
            !Good(api, api->Node_GetOutputs(node, output, 1))) return false;
        const bool ms = domain && !strcmp(domain, "com.microsoft");
        if (!ms && domain && *domain && strcmp(domain, "ai.onnx")) return false;
        const bool shapeAware = !ms && (!strcmp(name,"Add") || !strcmp(name,"Mul") ||
            !strcmp(name,"Sub") || !strcmp(name,"Clip") || !strcmp(name,"Relu") ||
            !strcmp(name,"MaxPool") || !strcmp(name,"AveragePool") ||
            !strcmp(name,"GlobalAveragePool") || !strcmp(name,"GlobalMaxPool") ||
            !strcmp(name,"Flatten") || !strcmp(name,"Reshape"));
        Tensor in[9];
        for (size_t i = 0; i < count; ++i)
            if (!in[i].load(api, inputs[i],shapeAware)) return false;
        const bool reversed = !ms && count==2 && (!std::strcmp(name,"Add") || !std::strcmp(name,"Sub") || !std::strcmp(name,"Mul")) && in[0].data && !in[1].data &&
            (in[0].type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || in[0].type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16);
        a = in[reversed ? 1 : 0];
        if (a.data || !y.load(api, output[0],shapeAware)) return false;
        if (shapeAware && a.byte() && (!a.count || !y.count)) return false;
        // Explicit EP boundary conversions for models with floating-point I/O.
        if (!ms && count == 3 && a.same(y) &&
            (!strcmp(name, "QuantizeLinear") || !strcmp(name, "DequantizeLinear"))) {
            // Per-tensor scales are scalars. An axis is immaterial and
            // saturate only changes float8 behaviour.
            const OrtOpAttr *options[4] = {};
            if (attrs > 4 || (attrs && !Good(api, api->Node_GetAttributes(node, options, attrs)))) return false;
            for (size_t k = 0; k < attrs; ++k) {
                const char *key = nullptr;
                if (!Good(api, api->OpAttr_GetName(options[k], &key)) || !key ||
                    (strcmp(key, "axis") && strcmp(key, "saturate"))) return false;
            }
            if (!strcmp(name, "QuantizeLinear") && a.type == in[1].type &&
                y.quant(in[1], in[2], scale, oz)) {
                kind = Kind::Pack;
                return a.count <= MaxTensorBytes / sizeof(float);
            }
            if (!strcmp(name, "DequantizeLinear") && y.type == in[1].type &&
                a.quant(in[1], in[2], scale, xz)) {
                kind = Kind::Unpack;
                return y.count <= MaxTensorBytes / sizeof(float);
            }
        }
        const bool half = a.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
        const bool floating = half || a.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
        if (floating) {
            vectorWidth = half ? 2u : 4u;
            const size_t cap = MaxTensorBytes/vectorWidth;
            if (ms || y.type != a.type || a.count > cap || y.count > cap) return false;
            if (!strcmp(name,"Reshape") && count == 2 && in[1].rank == 1)
                y.inferRank(in[1].count);
            if (!strcmp(name,"Relu") || !strcmp(name,"Clip")) {
                a.inferRank(y.rank);
                y.inferRank(a.rank);
            }
            if (!attrs && !strcmp(name,"Relu") && count == 1 && a.rank == y.rank) {
                kind = Kind::FloatRelu;
                return true;
            }
            if (!attrs && !strcmp(name,"Clip") && count == 3 && a.rank == y.rank) {
                for (unsigned j = 1; j <= 2; ++j)
                    if (in[j].type != a.type || in[j].count != 1 || !in[j].data) return false;
                low = FloatValue(in[1].data,0,half);
                high = FloatValue(in[2].data,0,half);
                kind = Kind::FloatClip;
                return std::isfinite(low) && std::isfinite(high) && low <= high;
            }
            if (count == 1) {
                const bool global = !strcmp(name,"GlobalMaxPool") || !strcmp(name,"GlobalAveragePool");
                const bool maximum = !strcmp(name,"MaxPool") || !strcmp(name,"GlobalMaxPool");
                if (maximum || global || !strcmp(name,"AveragePool")) {
                    a.inferRank(4);
                    y.inferRank(4);
                    kind = maximum ? Kind::FloatPool : Kind::FloatAvg;
                    return poolAttrs(api,node,attrs,global);
                }
            }
            if (!attrs && count == 2 && (!strcmp(name,"Add") || !strcmp(name,"Sub") || !strcmp(name,"Mul"))) {
                b = in[reversed ? 0 : 1];
                if (b.type != a.type || b.count > cap || y.rank != (a.rank>b.rank ? a.rank : b.rank)) return false;
                for (size_t i = 1; i <= y.rank; ++i) {
                    const auto left = i <= a.rank ? a.dims[a.rank-i] : 1;
                    const auto right = i <= b.rank ? b.dims[b.rank-i] : 1;
                    const auto outDim = y.dims[y.rank-i];
                    if (left > 0 && right > 0) {
                        if (left != right && left != 1 && right != 1) return false;
                        if (outDim > 0 && outDim != (left>right ? left : right)) return false;
                    } else if (outDim > 0 && ((left > 1 && left != outDim) ||
                                               (right > 1 && right != outDim))) return false;
                }
                if (partition && b.data) {
                    params.reset(new (std::nothrow) uint8_t[b.count*vectorWidth]);
                    if (!params) return false;
                    std::memcpy(params.get(),b.data,b.count*vectorWidth);
                    b.data = nullptr;
                } else if (!pairSlots(api,partition,inputs)) return false;
                reverseSub = reversed && !strcmp(name,"Sub");
                kind = !strcmp(name,"Sub") ? Kind::FloatSub : !strcmp(name,"Mul") ? Kind::FloatMul : Kind::FloatAdd;
                return true;
            }
        } else if (!a.byte() || !y.byte()) return false;
        if (!ms && !strcmp(name,"Flatten") && count == 1 && attrs <= 1 &&
            y.rank == 2 && y.type == a.type && (!a.count || !y.count || a.count == y.count)) {
            int64_t axis = 1;
            if (attrs) {
                const OrtOpAttr *attr = nullptr;
                const char *key = nullptr;
                size_t n = 0;
                if (!Good(api,api->Node_GetAttributes(node,&attr,1)) ||
                    !Good(api,api->OpAttr_GetName(attr,&key)) || !key || strcmp(key,"axis") ||
                    !Good(api,api->ReadOpAttr(attr,ORT_OP_ATTR_INT,&axis,sizeof(axis),&n)) ||
                    n!=sizeof(axis)) return false;
            }
            if (axis < 0) axis += int64_t(a.rank);
            if (axis < 0 || axis > int64_t(a.rank)) return false;
            flattenAxis = static_cast<int>(axis);
            kind = Kind::Reshape;
            VectorLayout layout = *this;
            return !a.count || layout.resolveFloat();
        }
        if (floating && !strcmp(name,"Reshape") && count == 2 && !attrs && !in[1].data &&
            in[1].type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 && in[1].rank == 1 &&
            in[1].count == y.rank && y.rank && pairSlots(api,partition,inputs)) {
            kind = Kind::Reshape;
            runtimeShape = true;
            b = in[1];
            return true;
        }
        if (!ms && !strcmp(name, "Reshape") && count == 2 && !attrs && in[1].data &&
            in[1].type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 && in[1].rank == 1 &&
            in[1].count == y.rank && y.type == a.type && (!a.count || !y.count || a.count == y.count)) {
            const auto *dims = static_cast<const int64_t *>(in[1].data);
            bool infer = false;
            for (size_t k = 0; k < y.rank; ++k) {
                target[k] = dims[k];
                if (dims[k] == -1 && !infer) infer = true;
                else if (!dims[k] && k < a.rank) continue;
                else if (dims[k] <= 0 || (y.dims[k] > 0 && dims[k] != y.dims[k])) return false;
            }
            kind = Kind::Reshape;
            VectorLayout layout = *this;
            return !a.count || layout.resolveFloat();
        }
        if (floating) return false;
        if (!ms && !attrs && (!strcmp(name, "Clip") || !strcmp(name, "Relu"))) {
            if (y.type != a.type || !a.same(y)) return false;
            kind = Kind::Clip;
            if (!strcmp(name, "Relu")) {
                lo = a.sign();
                return count == 1;
            }
            if (count < 2 || count > 3) return false;
            for (size_t i = 1; i < count; ++i) {
                if (in[i].count != 1 || in[i].type != a.type || !in[i].data) return false;
                (i == 1 ? lo : hi) = *static_cast<const uint8_t *>(in[i].data) ^ a.sign();
            }
            return lo <= hi;
        }
        if (!ms && !strcmp(name, "MaxPool") && count == 1 && y.type == a.type) {
            kind = Kind::Max;
            return poolAttrs(api, node, attrs, false);
        }
        float xs = 0, bs = 0, ys = 0;
        if (count < 5 || !a.quant(in[1], in[2], xs, xz)) return false;
        if (ms && count == 5 && y.quant(in[3], in[4], ys, oz)) {
            if (!strcmp(name, "QLinearAveragePool") || !strcmp(name, "QLinearGlobalAveragePool")) {
                kind = Kind::Avg;
                scale = xs / ys;
                return std::isnormal(scale) && poolAttrs(api, node, attrs, !strcmp(name, "QLinearGlobalAveragePool"));
            }
            if (!strcmp(name, "QLinearSigmoid") && !attrs && a.same(y)) {
                kind = Kind::Sigmoid;
                // Two banks of 128 coefficients. Each sample selects one
                // tap by a one-hot input, then VIP computes the dot product.
                for (int i = 0; i < 256; ++i) {
                    const double val = 1.0 / ((1.0 + std::exp((xz - i) * double(xs))) * ys);
                    double q = std::nearbyint(val) + oz;
                    weights[i] = static_cast<uint8_t>(q > 255 ? 255 : q);
                }
                return true;
            }
        }
        if (count != 8 || attrs || !y.quant(in[6], in[7], ys, oz)) return false;
        b = in[3];
        if (!ms && !strcmp(name, "QLinearMatMul")) {
            if (!b.byte() || !b.data || a.rank != 2 || b.rank != 2 || y.rank != 2 ||
                a.dims[1] != b.dims[0] || y.dims[0] != a.dims[0] || y.dims[1] != b.dims[1] ||
                b.dims[0] > SUNXI_WIDE_WEIGHTS || b.dims[1] > MaxPlane) return false;
            const size_t cols = size_t(b.dims[1]);
            if (in[4].type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || in[5].type != b.type ||
                !in[4].data || !in[5].data ||
                (in[4].count != 1 && in[4].count != cols) ||
                (in[5].count != 1 && in[5].count != cols)) return false;
            params.reset(new (std::nothrow) uint8_t[b.count]);
            columnScale.reset(new (std::nothrow) float[cols]);
            if (!params || !columnScale) return false;
            for (size_t j = 0; j < cols; ++j) {
                bs = static_cast<const float *>(in[4].data)[in[4].count == 1 ? 0 : j];
                columnScale[j] = xs * bs / ys;
                if (!(bs > 0) || !std::isnormal(columnScale[j])) return false;
                yz = static_cast<const uint8_t *>(in[5].data)[in[5].count == 1 ? 0 : j] ^ b.sign();
                for (size_t i = 0; i < size_t(b.dims[0]); ++i) {
                    int value = (static_cast<const uint8_t *>(b.data)[i * cols + j] ^ b.sign()) - yz;
                    if (value < -128 || value > 127) return false;
                    params[j * b.dims[0] + i] = static_cast<uint8_t>(value + 128);
                }
            }
            b.data = nullptr;
            kind = Kind::Matrix;
            return true;
        }
        if (!b.quant(in[4], in[5], bs, yz)) return false;
        if (!ms || (strcmp(name, "QLinearMul") && strcmp(name, "QLinearAdd"))) return false;
        if (y.rank != (a.rank > b.rank ? a.rank : b.rank)) return false;
        for (size_t k = 1; k <= y.rank; ++k) {
            auto m = k <= a.rank ? a.dims[a.rank - k] : 1;
            auto n = k <= b.rank ? b.dims[b.rank - k] : 1;
            if ((m != n && m != 1 && n != 1) || y.dims[y.rank - k] != (m > n ? m : n)) return false;
        }
        if (b.data) {
            params.reset(new (std::nothrow) uint8_t[b.count]);
            if (!params) return false;
            std::memcpy(params.get(), b.data, b.count);
            b.data = nullptr;
        }
        if (!strcmp(name, "QLinearMul")) {
            kind = Kind::Mul;
            scale = xs * bs / ys;
            return std::isnormal(scale);
        }
        // Find a common multiplier for two quantization scales. Split
        // large integer coefficients across repeated input taps, retaining
        // a single bias and a single hardware rounding step.
        const double left = double(xs) / ys, right = double(bs) / ys;
        unsigned m = 0, n = 0;
        for (unsigned i = 1; i <= 16000; ++i) {
            double ratio = (right / left) * i;
            if (ratio > 16000.5) break;
            unsigned j = unsigned(std::round(ratio));
            if (!j) continue;
            const float candidate = static_cast<float>((left + right) / (i + j));
            if (!std::isnormal(candidate)) continue;
            if (std::fabs(double(candidate) * i - left) + std::fabs(double(candidate) * j - right)
                    > 0.000001) continue;
            m = i;
            n = j;
            scale = candidate;
            break;
        }
        if (!m || !n) return false;
        addBias = -int32_t(m * xz + n * yz);
        for (unsigned amount : {m, n}) {
            while (amount) {
                const unsigned portion = amount > 127 ? 127 : amount;
                weights[addTerms++] = static_cast<uint8_t>(portion + 128);
                amount -= portion;
            }
            if (!addLeft) addLeft = addTerms;
        }
        kind = Kind::Add;
        return true;
    }

    bool pool(SUNXI_NPU_EP_HANDLE device, const uint8_t *src, uint8_t *out) const {
        const unsigned ih = unsigned(a.dims[2]), iw = unsigned(a.dims[3]);
        const unsigned oh = unsigned(y.dims[2]), ow = unsigned(y.dims[3]);
        const unsigned taps = window[0] * window[1];
        auto sample = [&](size_t pos, unsigned tap, uint8_t empty) -> uint8_t {
            const unsigned r = unsigned(pos / ow % oh) * stride[0] + tap / window[1] - pad[0];
            const unsigned c = unsigned(pos % ow) * stride[1] + tap % window[1] - pad[1];
            if (r >= ih || c >= iw) return empty;
            return src[(pos / (oh * ow) * ih + r) * iw + c] ^ a.sign();
        };
        uint8_t coeff[SUNXI_QCONV_MAX_WEIGHTS];
        std::memset(coeff, 129, taps);
        constexpr size_t chunk = 1024;
        if (kind == Kind::Max) {
            uint8_t x[chunk], z[chunk];
            for (size_t offset = 0; offset < y.count; offset += chunk) {
                size_t n = y.count - offset < chunk ? y.count - offset : chunk;
                for (size_t i = 0; i < n; ++i) x[i] = sample(i + offset, 0, 0);
                if (taps == 1 && !Affine(device, n, x, x, 0)) return false;
                // max(a,b) = sat(a - b) + b in the unsigned domain.
                for (unsigned j = 1; j < taps; ++j) {
                    for (size_t i = 0; i < n; ++i) z[i] = sample(i + offset, j, 0);
                    if (!Affine(device, n, x, x, 0, z, -1) || !Affine(device, n, x, x, 0, z, 1))
                        return false;
                }
                for (size_t i = 0; i < n; ++i) out[offset + i] = x[i] ^ y.sign();
            }
            return true;
        }
        // For excluded padding, group outputs by the number of actual
        // samples. Each group then has a single exact divisor.
        auto divisor = [&](size_t i) -> unsigned {
            if (includePad) return taps;
            unsigned n = 1;
            for (unsigned d = 0; d < 2; ++d) {
                const int start = int(d ? i % ow : i / ow % oh) * int(stride[d]) - int(pad[d]);
                const int end = start + int(window[d]), limit = int(a.dims[d+2]);
                const int len = (end > limit ? limit : end) - (start < 0 ? 0 : start);
                if (len <= 0) return 0;
                n *= unsigned(len);
            }
            return n;
        };
        size_t pos[chunk];
        for (size_t k = 0; k < y.count; k += chunk) {
            const size_t len = y.count-k < chunk ? y.count-k : chunk;
            unsigned used[chunk];
            for (size_t j = 0; j < len; ++j) {
                used[j] = divisor(k + j);
                if (!used[j]) return false;
            }
            for (size_t j = 0; j < len; ++j) {
                if (!used[j]) continue;
                unsigned div = used[j], n = 0;
                for (size_t i = j; i < len; ++i)
                    if (used[i] == div) { pos[n++] = k + i; used[i] = 0; }
                const float ratio = scale / div;
                auto read = [&](size_t i, unsigned t) { return sample(pos[i], t, xz); };
                auto write = [&](size_t i, uint8_t v) { out[pos[i]] = v ^ y.sign(); };
                // A reciprocal such as 1/6 lies just above the exact value.
                // Bracket it with adjacent floats. Non-ties round identically,
                // and averaging the bracketing bytes on VIP rounds ties to even.
                if (scale == 1.f && !(div & 1u) && (div & (div - 1u))) {
                    uint8_t pair[2][chunk];
                    for (unsigned k2 = 0; k2 < 2; ++k2) {
                        const float factor = std::nextafter(ratio, k2 ? 1.f : 0.f);
                        if (!Linear(device, n, taps, coeff, xz, 0, factor, oz, read,
                                    [&](size_t i, uint8_t v) { pair[k2][i] = v; })) return false;
                    }
                    if (!Linear(device, n, 2, coeff, 0, 0, 0.5f, 0,
                                [&](size_t i, unsigned t) { return pair[t][i]; }, write)) return false;
                } else {
                    int32_t bias = 0;
                    uint8_t zero = oz;
                    AlignZeroPoint(ratio, bias, zero);
                    if (!Linear(device, n, taps, coeff, xz, bias, ratio, zero, read, write)) return false;
                }
            }
        }
        return true;
    }

    bool run(SUNXI_NPU_EP_HANDLE device, const uint8_t *src, const uint8_t *rhs, uint8_t *dst) const {
        auto first = [&](size_t i) -> uint8_t { return src[a.from(i, y)] ^ a.sign(); };
        auto second = [&](size_t i) -> uint8_t { return rhs[b.from(i, y)] ^ b.sign(); };
        auto write = [&](size_t i, uint8_t v) { dst[i] = v ^ y.sign(); };
        switch (kind) {
        case Kind::Reshape:
            std::memmove(dst,src,y.count*vectorWidth);
            return true;
        case Kind::Pack: {
            const bool half = a.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
            for (size_t i = 0; i < y.count; ++i) {
                const float v = std::nearbyint(FloatValue(src, i, half) / scale) + oz;
                if (std::isnan(v)) return false;
                write(i, static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v));
            }
            return true;
        }
        case Kind::Unpack: {
            const bool half = y.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
            for (size_t i = 0; i < y.count; ++i) {
                float value = (first(i) - xz) * scale;
                if (half) reinterpret_cast<uint16_t *>(dst)[i] = ToHalf(value);
                else reinterpret_cast<float *>(dst)[i] = value;
            }
            return true;
        }
        case Kind::Clip:
            for (size_t i = 0; i < y.count; ++i) dst[i] = first(i);
            if (!Clip(device, y.count, dst, lo, hi)) return false;
            if (y.sign()) for (size_t i = 0; i < y.count; ++i) dst[i] ^= y.sign();
            return true;
        case Kind::Max:
        case Kind::Avg:
            return pool(device, src, dst);
        case Kind::Add: {
            int32_t bias = addBias;
            uint8_t zero = oz;
            AlignZeroPoint(scale, bias, zero);
            // Fast direct-memcpy path for contiguous uint8 residual QLinearAdd via native 1x1 PW bank.
            if (a.count == y.count && b.count == y.count && !a.sign() && !b.sign() && !y.sign() &&
                addTerms >= 2u && addTerms <= SUNXI_PW_BANK_MAX_DEPTH && SupportsPwBank(device)) {
                uint32_t scaleBits = 0;
                std::memcpy(&scaleBits, &scale, sizeof(scale));
                SUNXI_NPU_PW_BANK probe = {};
                probe.Depth = static_cast<uint16_t>(addTerms);
                probe.Filters = 1;
                probe.Tiles = 1;
                const size_t n = y.count;
                unsigned sw = n < SUNXI_PW_BANK_MAX_SIDE ? static_cast<unsigned>(n) : SUNXI_PW_BANK_MAX_SIDE;
                unsigned sh = static_cast<unsigned>((n + sw - 1) / sw);
                if (sh > SUNXI_PW_BANK_MAX_SIDE) sh = SUNXI_PW_BANK_MAX_SIDE;
                if (sw * sh > SUNXI_PW_BANK_MAX_PIXELS) sh = SUNXI_PW_BANK_MAX_PIXELS / sw;
                while (sh > 1u) {
                    probe.Width = static_cast<uint16_t>(sw);
                    probe.Height = static_cast<uint16_t>(sh);
                    if (SunxiPwBankBytes(&probe)) break;
                    --sh;
                }
                probe.Width = static_cast<uint16_t>(sw);
                probe.Height = static_cast<uint16_t>(sh);
                if (SunxiPwBankBytes(&probe)) {
                    const unsigned perTile = sw * sh;
                    unsigned maxT = SUNXI_PW_BANK_TILES;
                    while (maxT > 1u) {
                        probe.Tiles = static_cast<uint8_t>(maxT);
                        if (SunxiPwBankBytes(&probe)) break;
                        --maxT;
                    }
                    thread_local std::unique_ptr<uint8_t[]> tlsPwAdd;
                    if (!tlsPwAdd) tlsPwAdd.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
                    if (tlsPwAdd) {
                        auto *pkt = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsPwAdd.get());
                        auto *pay = tlsPwAdd.get() + sizeof(*pkt);
                        bool ok = true;
                        for (size_t start = 0; start < n; ) {
                            const size_t rem = n - start;
                            const size_t needT = (rem + perTile - 1) / perTile;
                            unsigned tw = sw, th = sh, count = 1;
                            if (needT == 1u && rem < perTile) {
                                tw = rem < SUNXI_PW_BANK_MAX_SIDE ? static_cast<unsigned>(rem) : SUNXI_PW_BANK_MAX_SIDE;
                                th = static_cast<unsigned>((rem + tw - 1) / tw);
                            } else {
                                count = needT < maxT ? static_cast<unsigned>(needT) : maxT;
                            }
                            const unsigned padded = tw * th;
                            *pkt = {};
                            pkt->Width = static_cast<uint16_t>(tw);
                            pkt->Height = static_cast<uint16_t>(th);
                            pkt->Depth = static_cast<uint16_t>(addTerms);
                            pkt->Filters = 1;
                            pkt->Tiles = static_cast<uint8_t>(count);
                            pkt->InputZero = 0;
                            pkt->OutputZero = zero;
                            pkt->Scale[0] = scaleBits;
                            pkt->Bias[0] = static_cast<uint32_t>(bias);
                            const unsigned wire = SunxiPwBankBytes(pkt);
                            if (!wire) { ok = false; break; }
                            std::memcpy(pay, weights, addTerms);
                            uint8_t *inBase = pay + addTerms;
                            const size_t tileBytes = size_t(addTerms) * padded;
                            for (unsigned ti = 0; ti < count; ++ti) {
                                const size_t tStart = start + size_t(ti) * padded;
                                const unsigned len = static_cast<unsigned>(n - tStart < padded ? n - tStart : padded);
                                uint8_t *tIn = inBase + size_t(ti) * tileBytes;
                                for (unsigned t = 0; t < addTerms; ++t) {
                                    uint8_t *ch = tIn + size_t(t) * padded;
                                    std::memcpy(ch, (t < addLeft ? src : rhs) + tStart, len);
                                    if (padded > len) std::memset(ch + len, 0, padded - len);
                                }
                            }
                            const size_t used = sizeof(*pkt) + addTerms + size_t(count) * tileBytes;
                            if (used < wire) std::memset(tlsPwAdd.get() + used, 0, wire - used);
                            const int rc = SubmitPwBank(device, pkt);
                            if (rc) {
                                if (rc == 1 && start == 0) { ok = false; break; }
                                return false;
                            }
                            for (unsigned ti = 0; ti < count; ++ti) {
                                const size_t tStart = start + size_t(ti) * padded;
                                const unsigned len = static_cast<unsigned>(n - tStart < padded ? n - tStart : padded);
                                std::memcpy(dst + tStart, pay + size_t(ti) * padded, len);
                            }
                            start += size_t(count) * padded;
                        }
                        if (ok) return true;
                    }
                }
            }
            return Linear(device, y.count, addTerms, weights, 0, bias, scale, zero,
                [&](size_t i, unsigned t) { return t < addLeft ? first(i) : second(i); }, write);
        }
        case Kind::Mul:
            return Product(device, y.count, first, second, write, xz, yz, oz, scale);
        case Kind::Matrix: {
            unsigned rows = unsigned(a.dims[0]), k = unsigned(a.dims[1]), cols = unsigned(b.dims[1]);
            const int status = QuantizedBank(device,rows,k,cols,params.get(),xz,columnScale.get(),oz,
                [&](size_t i, unsigned t) -> uint8_t { return src[i*k+t] ^ a.sign(); },write);
            if (status <= 0) return status == 0;
            for (unsigned j = 0; j < cols; ++j)
                if (!Linear(device, rows, k, params.get() + k*j, xz, 0, columnScale[j], oz,
                    [&](size_t i, unsigned t) -> uint8_t { return src[i*k+t] ^ a.sign(); },
                    [&](size_t i, uint8_t v) { write(i*cols+j, v); })) return false;
            return true;
        }
        case Kind::Sigmoid: {
            for (unsigned bank = 0; bank < 2; ++bank) {
                for (size_t offset = 0; offset < y.count; offset += 256) {
                    size_t pos[256], n = 0;
                    for (size_t i = offset; i < y.count && i < offset + 256; ++i)
                        if (unsigned(first(i) >> 7) == bank) pos[n++] = i;
                    if (n && !Linear(device, n, 128, weights + bank*128, 0, 0, 1.f, 128,
                        [&](size_t i, unsigned t) -> uint8_t { return (first(pos[i]) & 127u) == t; },
                        [&](size_t i, uint8_t v) { write(pos[i], v); })) return false;
                }
            }
            return true;
        }
        default: return false;
        }
    }

    OrtStatus *compute(const OrtApi *api, SUNXI_NPU_EP_HANDLE device, OrtKernelContext *ctx) const {
        VectorLayout call = *this;
        const void *p[2] = {nullptr, params.get()};
        const bool binary = kind == Kind::Add || kind == Kind::Mul || floatPair() || runtimeShape;
        const bool alias = binary && !params && runtimeSlot[0] == runtimeSlot[1];
        const size_t expected = binary && !params && !alias ? 2 : 1;
        size_t count = 0;
        if (auto *s = api->KernelContext_GetInputCount(ctx, &count)) return s;
        if (count != expected) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Unexpected VIP9000 input count");
        for (size_t i = 0; i < count; ++i) {
            const OrtValue *arg = nullptr;
            size_t size = 0;
            if (auto *s = api->KernelContext_GetInput(ctx, runtimeSlot[i], &arg)) return s;
            if (!arg) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Missing VIP9000 operand");
            if (auto *s = api->GetTensorSizeInBytes(arg, &size)) return s;
            const size_t width = i && runtimeShape ? sizeof(int64_t) : kind != Kind::Pack ? vectorWidth :
                (a.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ? 2 : 4);
            Tensor &operand = i ? call.b : call.a;
            if (vectorWidth > 1 && !operand.bind(api,arg,width))
                return api->CreateStatus(ORT_INVALID_ARGUMENT,"VIP9000 operand dimensions or type");
            if (size != operand.count * width)
                return api->CreateStatus(ORT_INVALID_ARGUMENT, "VIP9000 operand size changed");
            if (auto *s = api->GetTensorData(arg, &p[i])) return s;
            if (!p[i]) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Empty VIP9000 operand");
        }
        if (alias) {
            p[1] = p[0];
            call.b = call.a;
        }
        if (runtimeShape) std::memcpy(call.target,p[1],y.rank*sizeof(int64_t));
        if (vectorWidth > 1 && !call.resolveFloat())
            return api->CreateStatus(ORT_INVALID_ARGUMENT,"Invalid VIP9000 vector shape or tensor limit");
        OrtValue *output = nullptr;
        void *out = nullptr;
        if (auto *s = api->KernelContext_GetOutput(ctx, 0, call.y.dims, call.y.rank, &output)) return s;
        if (auto *s = api->GetTensorMutableData(output, &out)) return s;
        if (vectorWidth > 1) {
            size_t capacity = 0;
            if (auto *s = api->GetTensorSizeInBytes(output,&capacity)) return s;
            if (!out || capacity != call.y.count*vectorWidth)
                return api->CreateStatus(ORT_INVALID_ARGUMENT,"Invalid VIP9000 output storage");
            if (!call.runFloat(device,p[0],p[1],out))
                return api->CreateStatus(ORT_EP_FAIL,"VIP9000 floating vector execution failed");
            return nullptr;
        }
        if (!out || !run(device, static_cast<const uint8_t *>(p[0]),
                        static_cast<const uint8_t *>(p[1]), static_cast<uint8_t *>(out)))
            return api->CreateStatus(ORT_EP_FAIL, "VIP9000 vector submission failed");
        return nullptr;
    }
};
} // namespace ortops
} // namespace sunxi

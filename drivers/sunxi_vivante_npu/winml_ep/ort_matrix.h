/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ort_ops.h"
#include "vip_matrix.h"

namespace sunxi {
namespace ortops {
// Only this small value object is copied for an invocation. Compiled
// constants and declared dimensions remain immutable across Run calls.
struct MatrixLayout {
    Matrix matrix;
    Tensor in[3], out;
    unsigned operands = 0;

    bool bind(const OrtApi *api, unsigned index, const OrtValue *arg) {
        return in[index].bind(api,arg,matrix.half ? 2u : 4u);
    }

    bool resolve() {
        const auto &a = in[0], &b = in[1];
        const auto accept = [&](size_t index, int64_t dim) {
            if (dim <= 0 || (out.dims[index] != -1 && out.dims[index] != dim)) return false;
            out.dims[index] = dim;
            return true;
        };
        for (size_t j = 3; j <= out.rank; ++j) {
            const int64_t l = j <= a.rank ? a.dims[a.rank-j] : 1;
            const int64_t r = j <= b.rank ? b.dims[b.rank-j] : 1;
            if ((l != r && l != 1 && r != 1) || !accept(out.rank-j, l > r ? l : r))
                return false;
        }
        matrix.rows = unsigned(a.dims[a.rank - (matrix.transposeA ? 1 : 2)]);
        matrix.depth = unsigned(a.dims[a.rank - (matrix.transposeA ? 2 : 1)]);
        matrix.cols = unsigned(b.dims[b.rank - (matrix.transposeB ? 2 : 1)]);
        if (b.dims[b.rank - (matrix.transposeB ? 1 : 2)] != matrix.depth ||
            !accept(out.rank - 2, matrix.rows) || !accept(out.rank - 1, matrix.cols))
            return false;
        if (operands == 3) {
            const auto &bias = in[2];
            if (bias.rank == 2) matrix.biasRows = unsigned(bias.dims[0]);
            if (bias.rank) matrix.biasCols = unsigned(bias.dims[bias.rank - 1]);
            if ((matrix.biasRows != 1 && matrix.biasRows != matrix.rows) ||
                (matrix.biasCols != 1 && matrix.biasCols != matrix.cols)) return false;
        }
        const size_t width = matrix.half ? 2u : 4u;
        out.count = 1;
        for (size_t i = 0; i < out.rank; ++i) {
            if (size_t(out.dims[i]) > MaxTensorBytes / width / out.count) return false;
            out.count *= size_t(out.dims[i]);
        }
        return true;
    }

    size_t batches() const { return out.count / (size_t(matrix.rows) * matrix.cols); }

    // Return the batch index, broadcasting singleton leading dimensions.
    size_t source(const Tensor &arg, size_t batch) const {
        size_t index = 0, stride = 1;
        for (size_t i = 3; i <= arg.rank; ++i) {
            const size_t extent = size_t(out.dims[out.rank - i]);
            if (arg.dims[arg.rank - i] != 1) index += batch % extent * stride;
            stride *= size_t(arg.dims[arg.rank - i]);
            batch /= extent;
        }
        return index;
    }

};

struct FloatMatrix : MatrixLayout {
    std::unique_ptr<uint8_t[]> constant[3];

    bool lower(const OrtApi *api, const OrtNode *node) {
        const char *op = nullptr, *domain = nullptr;
        if (!Good(api, api->Node_GetOperatorType(node, &op)) || !op ||
            !Good(api, api->Node_GetDomain(node, &domain)) ||
            (domain && *domain && strcmp(domain, "ai.onnx"))) return false;
        const bool gemm = !strcmp(op, "Gemm");
        if (!gemm && strcmp(op, "MatMul")) return false;
        const OrtValueInfo *args[3] = {}, *y = nullptr;
        size_t count = 0, attrs = 0;
        if (!Good(api, api->Node_GetNumInputs(node, &count)) || (count != 2 && !(gemm && count == 3)) ||
            !Good(api, api->Node_GetInputs(node, args, count)) ||
            !Good(api, api->Node_GetOutputs(node, &y, 1)) || !out.load(api, y, true) ||
            !Good(api, api->Node_GetNumAttributes(node, &attrs)) || attrs > 4 || (attrs && !gemm))
            return false;
        matrix.half = out.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
        if (!matrix.half && out.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) return false;
        const unsigned width = matrix.half ? 2 : 4;
        if (out.count > MaxTensorBytes / width) return false;
        for (size_t j = 0; j < count; ++j) {
            if (!in[j].load(api, args[j], true) || in[j].type != out.type ||
                in[j].count > MaxTensorBytes / width) return false;
            if (in[j].data) {
                const size_t size = in[j].count * width;
                constant[j].reset(new (std::nothrow) uint8_t[size]);
                if (!constant[j]) return false;
                std::memcpy(constant[j].get(), in[j].data, size);
                in[j].data = nullptr;
            }
        }
        const OrtOpAttr *attr[4] = {};
        if (attrs && !Good(api, api->Node_GetAttributes(node, attr, attrs))) return false;
        for (size_t i = 0; i < attrs; ++i) {
            const char *key = nullptr;
            size_t bytes = 0;
            if (!Good(api, api->OpAttr_GetName(attr[i], &key)) || !key) return false;
            if (!strcmp(key, "alpha") || !strcmp(key, "beta")) {
                float x = 0;
                if (!Good(api, api->ReadOpAttr(attr[i], ORT_OP_ATTR_FLOAT, &x, sizeof(x), &bytes)) ||
                    bytes != sizeof(x) || !std::isfinite(x)) return false;
                (!strcmp(key, "alpha") ? matrix.alpha : matrix.beta) = x;
            } else if (!strcmp(key, "transA") || !strcmp(key, "transB")) {
                int64_t x = 0;
                if (!Good(api, api->ReadOpAttr(attr[i], ORT_OP_ATTR_INT, &x, sizeof(x), &bytes)) ||
                    bytes != sizeof(x) || (x != 0 && x != 1)) return false;
                (!strcmp(key, "transA") ? matrix.transposeA : matrix.transposeB) = x != 0;
            } else return false;
        }
        const auto &a = in[0], &b = in[1];
        if (a.rank < 2 || b.rank < 2 || (gemm && (a.rank != 2 || b.rank != 2)) ||
            out.rank != (a.rank > b.rank ? a.rank : b.rank) ||
            (count == 3 && in[2].rank > 2)) return false;
        const auto ak = a.dims[a.rank - (matrix.transposeA ? 2 : 1)];
        const auto bk = b.dims[b.rank - (matrix.transposeB ? 1 : 2)];
        if (ak > 0 && bk > 0 && ak != bk) return false;
        operands = unsigned(count);
        for (unsigned j = 0; j < operands; ++j)
            if (!in[j].count) return true;
        return resolve();
    }

    OrtStatus *compute(const OrtApi *api, SUNXI_NPU_EP_HANDLE device, OrtKernelContext *ctx) const {
        MatrixLayout call = *this;
        const uint8_t *p[3] = {};
        const unsigned bytes = matrix.half ? 2 : 4;
        size_t n = 0;
        if (auto *s = api->KernelContext_GetInputCount(ctx, &n)) return s;
        size_t argument = 0;
        for (unsigned j = 0; j < operands; ++j) {
            if (constant[j]) {
                p[j] = constant[j].get();
                continue;
            }
            const OrtValue *v = nullptr;
            if (argument >= n) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Missing matrix");
            if (auto *s = api->KernelContext_GetInput(ctx, argument++, &v)) return s;
            size_t size = 0;
            if (!v) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Null matrix");
            if (auto *s = api->GetTensorSizeInBytes(v, &size)) return s;
            if (!call.bind(api, j, v) || size != call.in[j].count * bytes)
                return api->CreateStatus(ORT_INVALID_ARGUMENT, "Invalid matrix input shape or size");
            const void *data = nullptr;
            if (auto *s = api->GetTensorData(v, &data)) return s;
            if (!data) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Empty matrix");
            p[j] = static_cast<const uint8_t *>(data);
        }
        if (!call.resolve())
            return api->CreateStatus(ORT_INVALID_ARGUMENT, "Invalid matrix dimensions or tensor size limit");
        OrtValue *value = nullptr;
        void *dst = nullptr;
        if (auto *s = api->KernelContext_GetOutput(ctx, 0, call.out.dims, call.out.rank, &value)) return s;
        if (auto *s = api->GetTensorMutableData(value, &dst)) return s;
        if (!dst) return api->CreateStatus(ORT_INVALID_ARGUMENT, "Empty matrix output");
        const Matrix &op = call.matrix;
        for (size_t i = 0; i < call.batches(); ++i) {
            if (!op.multiply(device, p[0] + call.source(call.in[0], i) * op.rows * op.depth * bytes,
                             p[1] + call.source(call.in[1], i) * op.depth * op.cols * bytes, p[2],
                             static_cast<uint8_t *>(dst) + i * op.rows * op.cols * bytes))
                return api->CreateStatus(ORT_EP_FAIL, "VIP9000 matrix error or nonfinite input");
        }
        return nullptr;
    }
};
} // namespace ortops
} // namespace sunxi

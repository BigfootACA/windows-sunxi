/* SPDX-License-Identifier: GPL-2.0-or-later */
// Mapped DirectML bindings, one submission sequence per logical operator.
// Gather strided/broadcast inputs before executing and publish only on success.
namespace {
struct DmlTensor {
    UINT shape[4] = {};
    size_t stride[4] = {};
    size_t elements = 0, width = 0, span = 0;
    bool packed = true;
    std::unique_ptr<uint8_t[]> data;

    bool describe(const DML_TENSOR_DESC *desc, DML_TENSOR_DATA_TYPE type, size_t itemBytes) {
        const auto *t = Buffer(desc);
        if (!t || !t->Sizes || t->DataType != type || t->DimensionCount != 4) return false;
        width = itemBytes;
        const size_t limit = sunxi::MaxTensorBytes / width;
        size_t last = 0;
        elements = 1;
        for (unsigned j = 4; j > 0; --j) {
            const unsigned i = j-1;
            const UINT dim = t->Sizes[i];
            if (!dim || dim > limit / elements) return false;
            shape[i] = dim;
            stride[i] = t->Strides ? t->Strides[i] : elements;
            if (dim > 1) {
                if (stride[i] > (limit-1-last)/(dim-1u)) return false;
                last += stride[i]*(dim-1u);
                if (stride[i] != elements) packed = false;
            }
            elements *= dim;
        }
        span = (last+1)*width;
        return t->TotalTensorSizeInBytes >= ((span+3u) & ~size_t(3));
    }

    HRESULT read(const DML_BINDING_DESC &binding, const DML_TENSOR_DESC *desc) {
        if (FAILED(CheckBinding(binding,desc,span))) return E_INVALIDARG;
        std::unique_ptr<uint8_t[]> bytes(new (std::nothrow) uint8_t[span]);
        if (!bytes) return E_OUTOFMEMORY;
        HRESULT hr = Transfer(binding,desc,bytes.get(),span,false);
        if (FAILED(hr)) return hr;
        if (packed) {
            data = std::move(bytes);
            return S_OK;
        }
        data.reset(new (std::nothrow) uint8_t[elements*width]);
        if (!data) return E_OUTOFMEMORY;
        for (size_t index = 0; index < elements; ++index) {
            size_t off = 0, pos = index;
            for (unsigned j = 4; j > 0; --j) {
                off += pos % shape[j-1] * stride[j-1];
                pos /= shape[j-1];
            }
            std::memcpy(data.get()+index*width, bytes.get()+off*width, width);
        }
        return S_OK;
    }

    bool finite() const {
        for (size_t i = 0; i < elements; ++i)
            if (!std::isfinite(sunxi::FloatValue(data.get(), i, width == 2))) return false;
        return true;
    }
};

bool MatrixShape(const DmlTensor &a, const DmlTensor &b, const DmlTensor &y,
                 const sunxi::Matrix &op)
{
    return a.shape[0] == y.shape[0] && a.shape[1] == y.shape[1] &&
           b.shape[0] == y.shape[0] && b.shape[1] == y.shape[1] &&
           (op.transposeA ? a.shape[3] : a.shape[2]) == op.rows &&
           (op.transposeB ? b.shape[2] : b.shape[3]) == op.cols &&
           (op.transposeB ? b.shape[3] : b.shape[2]) == op.depth &&
           y.packed;
}

HRESULT MappedGemm(SUNXI_NPU_EP_HANDLE device, const DML_GEMM_OPERATOR_DESC &d,
                   const DML_BINDING_DESC *bindings, const DML_BINDING_DESC &output,
                   uint32_t &completed)
{
    if (!Buffer(d.ATensor) || !std::isfinite(d.Alpha) || !std::isfinite(d.Beta) ||
        (d.TransA != DML_MATRIX_TRANSFORM_NONE && d.TransA != DML_MATRIX_TRANSFORM_TRANSPOSE) ||
        (d.TransB != DML_MATRIX_TRANSFORM_NONE && d.TransB != DML_MATRIX_TRANSFORM_TRANSPOSE))
        return E_INVALIDARG;
    if (d.FusedActivation) {
        if (d.FusedActivation->Type != DML_OPERATOR_ACTIVATION_RELU || !d.FusedActivation->Desc)
            return DXGI_ERROR_UNSUPPORTED;
        const auto *relu = static_cast<const DML_ACTIVATION_RELU_OPERATOR_DESC *>(d.FusedActivation->Desc);
        if (relu->InputTensor || relu->OutputTensor) return E_INVALIDARG;
    }
    const auto type = Buffer(d.ATensor)->DataType;
    if (type != DML_TENSOR_DATA_TYPE_FLOAT32 && type != DML_TENSOR_DATA_TYPE_FLOAT16)
        return DXGI_ERROR_UNSUPPORTED;
    const size_t width = type == DML_TENSOR_DATA_TYPE_FLOAT32 ? 4u : 2u;
    DmlTensor a, b, c, y;
    if (!a.describe(d.ATensor,type,width) || !b.describe(d.BTensor,type,width) ||
        !y.describe(d.OutputTensor,type,width)) return E_INVALIDARG;
    sunxi::Matrix op;
    op.half = width == 2;
    op.transposeA = d.TransA == DML_MATRIX_TRANSFORM_TRANSPOSE;
    op.transposeB = d.TransB == DML_MATRIX_TRANSFORM_TRANSPOSE;
    op.rows = op.biasRows = y.shape[2];
    op.cols = op.biasCols = y.shape[3];
    op.depth = a.shape[op.transposeA ? 2 : 3];
    op.alpha = d.Alpha;
    op.beta = d.Beta;
    if (!MatrixShape(a,b,y,op) || FAILED(CheckBinding(output,d.OutputTensor,y.span)))
        return E_INVALIDARG;
    if (d.CTensor) {
        if (!c.describe(d.CTensor,type,width) ||
            std::memcmp(c.shape,y.shape,sizeof(c.shape))) return E_INVALIDARG;
        if (HRESULT hr = c.read(bindings[2],d.CTensor); FAILED(hr)) return hr;
        if (!c.finite()) return E_INVALIDARG;
    } else if (bindings[2].Type != DML_BINDING_TYPE_NONE) return E_INVALIDARG;
    if (HRESULT hr = a.read(bindings[0],d.ATensor); FAILED(hr)) return hr;
    if (HRESULT hr = b.read(bindings[1],d.BTensor); FAILED(hr)) return hr;
    if (!a.finite() || !b.finite()) return E_INVALIDARG;
    y.data.reset(new (std::nothrow) uint8_t[y.span]);
    if (!y.data) return E_OUTOFMEMORY;
    const size_t k = size_t(op.depth)*width, stride = size_t(op.rows)*op.cols*width;
    for (size_t i = 0; i < size_t(y.shape[0])*y.shape[1]; ++i) {
        if (!op.multiply(device, a.data.get()+i*k*op.rows, b.data.get()+i*k*op.cols,
                         c.data ? c.data.get()+i*stride : nullptr, y.data.get()+i*stride, &completed))
            return E_FAIL;
    }
    if (d.FusedActivation) {
        for (size_t i = 0; i < y.elements; ++i) {
            if (sunxi::FloatValue(y.data.get(), i, op.half) < 0)
                std::memset(y.data.get()+i*width, 0, width);
        }
    }
    return Transfer(output,d.OutputTensor,y.data.get(),y.span,true);
}

inline bool DmlByte(DML_TENSOR_DATA_TYPE t)
{
    return t == DML_TENSOR_DATA_TYPE_UINT8 || t == DML_TENSOR_DATA_TYPE_INT8;
}
inline uint8_t DmlSign(DML_TENSOR_DATA_TYPE t)
{
    return t == DML_TENSOR_DATA_TYPE_INT8 ? 128 : 0;
}

// A noncentral B zero point can require more than one signed tap per
// term. Repeat the A sample and split the coefficient before the dot
// product. Never round a partial sum or truncate the expanded column.
struct DmlColumn {
    uint8_t weights[SUNXI_WIDE_WEIGHTS];
    uint16_t source[SUNXI_WIDE_WEIGHTS];
    unsigned count;

    bool encode(const uint8_t *b, unsigned depth, unsigned cols, uint8_t sign, uint8_t zero) {
        count = 0;
        for (unsigned k = 0; k < depth; ++k) {
            int coefficient = int(b[k*cols] ^ sign) - zero;
            while (coefficient) {
                if (count >= SUNXI_WIDE_WEIGHTS) return false;
                const int term = coefficient < -128 ? -128 : coefficient > 127 ? 127 : coefficient;
                weights[count] = static_cast<uint8_t>(term+128);
                source[count++] = static_cast<uint16_t>(k);
                coefficient -= term;
            }
        }
        if (!count) {
            weights[0] = 128;
            source[0] = 0;
            count = 1;
        }
        return true;
    }
};

HRESULT MappedQuantizedMatrix(SUNXI_NPU_EP_HANDLE device,
    const DML_QUANTIZED_LINEAR_MATRIX_MULTIPLY_OPERATOR_DESC &d,
    const DML_BINDING_DESC *bindings, const DML_BINDING_DESC &output, uint32_t &completed)
{
    const auto *ta = Buffer(d.ATensor), *tb = Buffer(d.BTensor), *ty = Buffer(d.OutputTensor);
    if (!ta || !tb || !ty) return E_INVALIDARG;
    if (!DmlByte(ta->DataType) || !DmlByte(tb->DataType) || !DmlByte(ty->DataType))
        return DXGI_ERROR_UNSUPPORTED;
    DmlTensor a,b,y;
    if (!a.describe(d.ATensor,ta->DataType,1) || !b.describe(d.BTensor,tb->DataType,1) ||
        !y.describe(d.OutputTensor,ty->DataType,1)) return E_INVALIDARG;
    sunxi::Matrix op;
    op.rows = y.shape[2];
    op.cols = y.shape[3];
    op.depth = a.shape[3];
    if (!MatrixShape(a,b,y,op) || op.depth > SUNXI_WIDE_WEIGHTS ||
        FAILED(CheckBinding(output,d.OutputTensor,y.span))) return E_INVALIDARG;
    const uint8_t sign[] = {DmlSign(ta->DataType),DmlSign(tb->DataType),DmlSign(ty->DataType)};
    const DML_TENSOR_DESC *scales[] = {d.AScaleTensor,d.BScaleTensor,d.OutputScaleTensor};
    const DML_TENSOR_DESC *zeros[] = {d.AZeroPointTensor,d.BZeroPointTensor,d.OutputZeroPointTensor};
    const DML_TENSOR_DATA_TYPE types[] = {ta->DataType,tb->DataType,ty->DataType};
    const UINT slots[] = {1,4,6};
    float scale[3] = {};
    uint8_t zero[3] = {};
    for (unsigned i = 0; i < 3; ++i) {
        if (!Match(scales[i],DML_TENSOR_DATA_TYPE_FLOAT32,1,1,4)) return DXGI_ERROR_UNSUPPORTED;
        if (HRESULT hr = Transfer(bindings[slots[i]],scales[i],&scale[i],4,false); FAILED(hr)) return hr;
        if (!(scale[i] > 0) || !std::isnormal(scale[i])) return E_INVALIDARG;
        const auto &binding = bindings[slots[i]+1];
        if (zeros[i]) {
            if (!Match(zeros[i],types[i],1,1,1)) return DXGI_ERROR_UNSUPPORTED;
            if (HRESULT hr = Transfer(binding,zeros[i],&zero[i],1,false); FAILED(hr)) return hr;
        } else if (binding.Type != DML_BINDING_TYPE_NONE) return E_INVALIDARG;
        zero[i] ^= sign[i];
    }
    const float factor = scale[0]*scale[1]/scale[2];
    if (!std::isnormal(factor)) return E_INVALIDARG;
    if (HRESULT hr = a.read(bindings[0],d.ATensor); FAILED(hr)) return hr;
    if (HRESULT hr = b.read(bindings[3],d.BTensor); FAILED(hr)) return hr;
    y.data.reset(new (std::nothrow) uint8_t[y.span]);
    if (!y.data) return E_OUTOFMEMORY;
    DmlColumn column;
    // Validate every column before issuing the first device command.
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < size_t(y.shape[0])*y.shape[1]; ++i) {
            const auto *lhs = a.data.get()+i*op.rows*op.depth;
            const auto *rhs = b.data.get()+i*op.depth*op.cols;
            auto *result = y.data.get()+i*op.rows*op.cols;
            for (unsigned j = 0; j < op.cols; ++j) {
                if (!column.encode(rhs+j,op.depth,op.cols,sign[1],zero[1])) return DXGI_ERROR_UNSUPPORTED;
                if (pass && !sunxi::Linear(device,op.rows,column.count,column.weights,zero[0],0,factor,zero[2],
                        [&](size_t row, unsigned k) -> uint8_t {
                            return lhs[row*op.depth+column.source[k]] ^ sign[0];
                        },
                        [&](size_t row, uint8_t value) { result[row*op.cols+j] = value ^ sign[2]; },
                        &completed)) return E_FAIL;
            }
        }
    }
    return Transfer(output,d.OutputTensor,y.data.get(),y.span,true);
}

HRESULT RunDmlMatrix(SUNXI_NPU_EP_HANDLE device, const DML_OPERATOR_DESC &op, UINT count,
                     const DML_BINDING_DESC *bindings, const DML_BINDING_DESC &output,
                     uint32_t *sequence)
{
    uint32_t completed = 0;
    HRESULT hr;
    if (op.Type == DML_OPERATOR_GEMM) {
        if (count != 3) return E_INVALIDARG;
        hr = MappedGemm(device,*static_cast<const DML_GEMM_OPERATOR_DESC *>(op.Desc),bindings,output,completed);
    } else {
        if (count != 8) return E_INVALIDARG;
        hr = MappedQuantizedMatrix(device,
            *static_cast<const DML_QUANTIZED_LINEAR_MATRIX_MULTIPLY_OPERATOR_DESC *>(op.Desc),bindings,output,completed);
    }
    if (SUCCEEDED(hr) && sequence) *sequence = completed;
    return hr;
}
} // namespace

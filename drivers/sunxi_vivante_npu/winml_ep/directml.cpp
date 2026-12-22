/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_directml.h"
#include "vip_float_conv.h"
#include "../sunxi_npu_gpuva.h"
#include <memory>
#include <new>
#include <cmath>
#include <cstring>

namespace {
const DML_BUFFER_TENSOR_DESC *Buffer(const DML_TENSOR_DESC *tensor)
{
    if (!tensor || tensor->Type != DML_TENSOR_TYPE_BUFFER || !tensor->Desc) return nullptr;
    return static_cast<const DML_BUFFER_TENSOR_DESC *>(tensor->Desc);
}

bool Match(const DML_TENSOR_DESC *tensor, DML_TENSOR_DATA_TYPE type, UINT h, UINT w, size_t bytes,
           UINT channels = 1, UINT batch = 1)
{
    const auto *b = Buffer(tensor);
    if (!b || b->DataType != type || !b->Sizes || b->DimensionCount != 4 ||
        b->Sizes[0] != batch || b->Sizes[1] != channels || b->Sizes[2] != h || b->Sizes[3] != w ||
        b->TotalTensorSizeInBytes < ((bytes + 3u) & ~size_t(3))) return false;
    if (!b->Strides) return true;
    return (batch == 1 || b->Strides[0] == channels * h * w) &&
           (channels == 1 || b->Strides[1] == h * w) &&
           (w == 1 || b->Strides[3] == 1) && (h == 1 || b->Strides[2] == w);
}

HRESULT CheckBinding(const DML_BINDING_DESC &binding, const DML_TENSOR_DESC *tensor, size_t bytes)
{
    const auto *t = Buffer(tensor);
    if (!t || !bytes || bytes > sunxi::MaxTensorBytes ||
        binding.Type != DML_BINDING_TYPE_BUFFER || !binding.Desc) return E_INVALIDARG;
    const auto &b = *static_cast<const DML_BUFFER_BINDING *>(binding.Desc);
    if (!b.Buffer || (b.Offset & 3u) || b.SizeInBytes < t->TotalTensorSizeInBytes ||
        t->TotalTensorSizeInBytes < ((bytes + 3u) & ~size_t(3))) return E_INVALIDARG;
    const auto desc = b.Buffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        b.Offset > desc.Width || b.SizeInBytes > desc.Width - b.Offset ||
        b.Offset > SIZE_MAX - bytes) return E_INVALIDARG;
    return S_OK;
}

HRESULT Transfer(const DML_BINDING_DESC &binding, const DML_TENSOR_DESC *tensor,
                 void *value, size_t bytes, bool write)
{
    if (!value || FAILED(CheckBinding(binding, tensor, bytes))) return E_INVALIDARG;
    const auto &b = *static_cast<const DML_BUFFER_BINDING *>(binding.Desc);
    const D3D12_RANGE range = {static_cast<SIZE_T>(b.Offset), static_cast<SIZE_T>(b.Offset) + bytes};
    const D3D12_RANGE none = {0, 0};
    void *ptr = nullptr;
    HRESULT hr = b.Buffer->Map(0, write ? &none : &range, &ptr);
    if (FAILED(hr)) return hr;
    if (!ptr) {
        b.Buffer->Unmap(0, &none);
        return E_FAIL;
    }
    auto *tensorBytes = static_cast<uint8_t *>(ptr) + range.Begin;
    if (write) memcpy(tensorBytes, value, bytes);
    else memcpy(value, tensorBytes, bytes);
    b.Buffer->Unmap(0, write ? &range : &none);
    return S_OK;
}
}

static HRESULT GpuAddress(const DML_BINDING_DESC &binding, const DML_TENSOR_DESC *tensor,
                          size_t bytes, uint64_t *result)
{
    if (FAILED(CheckBinding(binding, tensor, bytes))) return E_INVALIDARG;
    const auto &b = *static_cast<const DML_BUFFER_BINDING *>(binding.Desc);
    const UINT64 base = b.Buffer->GetGPUVirtualAddress();
    if (!base || base > 0xffffffffu || b.Offset > 0xffffffffu - base) return E_INVALIDARG;
    *result = base + b.Offset;
    if (!bytes || bytes > 0x100000000ULL - *result) return E_INVALIDARG;
    return S_OK;
}

#include "dml_matrix.inl"

static HRESULT RunFloatingConvolution(SUNXI_NPU_EP_HANDLE device,
    const DML_CONVOLUTION_OPERATOR_DESC &d, UINT count, const DML_BINDING_DESC *bindings,
    const DML_BINDING_DESC &output, uint32_t *sequence)
{
    if (count != 3 || d.DimensionCount != 2 || !d.Strides || !d.Dilations ||
        !d.StartPadding || !d.EndPadding || !d.GroupCount || !Buffer(d.InputTensor))
        return E_INVALIDARG;
    if (d.Direction != DML_CONVOLUTION_DIRECTION_FORWARD ||
        (d.Mode != DML_CONVOLUTION_MODE_CROSS_CORRELATION && d.Mode != DML_CONVOLUTION_MODE_CONVOLUTION))
        return DXGI_ERROR_UNSUPPORTED;
    if (d.FusedActivation) {
        if (d.FusedActivation->Type != DML_OPERATOR_ACTIVATION_RELU || !d.FusedActivation->Desc)
            return DXGI_ERROR_UNSUPPORTED;
        const auto *activation = static_cast<const DML_ACTIVATION_RELU_OPERATOR_DESC *>(d.FusedActivation->Desc);
        if (activation->InputTensor || activation->OutputTensor) return E_INVALIDARG;
    }
    const auto type = Buffer(d.InputTensor)->DataType;
    if (type != DML_TENSOR_DATA_TYPE_FLOAT32 && type != DML_TENSOR_DATA_TYPE_FLOAT16)
        return DXGI_ERROR_UNSUPPORTED;
    sunxi::FloatConv conv;
    conv.half = type == DML_TENSOR_DATA_TYPE_FLOAT16;
    conv.relu = d.FusedActivation != nullptr;
    const size_t item = conv.width();
    DmlTensor x,w,b,y;
    if (!x.describe(d.InputTensor,type,item) || !w.describe(d.FilterTensor,type,item) ||
        !y.describe(d.OutputTensor,type,item) || !y.packed || w.shape[2] != w.shape[3])
        return E_INVALIDARG;
    conv.images = x.shape[0];
    conv.inputs = x.shape[1];
    conv.outputs = w.shape[0];
    conv.groups = d.GroupCount;
    conv.p.h = x.shape[2];
    conv.p.w = x.shape[3];
    conv.p.kernel = w.shape[2];
    for (unsigned i = 0; i < 2; ++i) {
        if (d.OutputPadding && d.OutputPadding[i]) return DXGI_ERROR_UNSUPPORTED;
        conv.p.stride[i] = d.Strides[i];
        conv.p.dilation[i] = d.Dilations[i];
        conv.p.pad[i] = d.StartPadding[i];
        conv.p.pad[i+2] = d.EndPadding[i];
    }
    if (!conv.valid() || w.shape[1] != conv.inputs/conv.groups || y.shape[0] != conv.images ||
        y.shape[1] != conv.outputs || y.shape[2] != conv.p.rows() || y.shape[3] != conv.p.cols() ||
        FAILED(CheckBinding(output,d.OutputTensor,y.span))) return E_INVALIDARG;
    if (d.BiasTensor) {
        if (!b.describe(d.BiasTensor,type,item) || b.shape[0] != 1 || b.shape[1] != conv.outputs ||
            b.shape[2] != 1 || b.shape[3] != 1) return E_INVALIDARG;
        if (HRESULT hr = b.read(bindings[2],d.BiasTensor); FAILED(hr)) return hr;
    } else if (bindings[2].Type != DML_BINDING_TYPE_NONE) return E_INVALIDARG;
    if (HRESULT hr = x.read(bindings[0],d.InputTensor); FAILED(hr)) return hr;
    if (HRESULT hr = w.read(bindings[1],d.FilterTensor); FAILED(hr)) return hr;
    if (d.Mode == DML_CONVOLUTION_MODE_CONVOLUTION) {
        const unsigned plane = conv.p.kernel * conv.p.kernel;
        for (size_t first = 0; first < w.elements; first += plane) {
            for (unsigned i = 0; i < plane/2; ++i) {
                for (size_t j = 0; j < item; ++j)
                    std::swap(w.data[(first+i)*item+j], w.data[(first+plane-1-i)*item+j]);
            }
        }
    }
    y.data.reset(new (std::nothrow) uint8_t[y.span]);
    if (!y.data) return E_OUTOFMEMORY;
    uint32_t completed = 0;
    int rc = conv.run(device,x.data.get(),w.data.get(),b.data.get(),y.data.get(),&completed);
    if (rc) return rc == -1 ? E_INVALIDARG : rc == -2 ? E_OUTOFMEMORY : E_FAIL;
    HRESULT hr = Transfer(output,d.OutputTensor,y.data.get(),y.span,true);
    if (SUCCEEDED(hr) && sequence) *sequence = completed;
    return hr;
}

struct DmlBatch {
    UINT groups = 0, outputs = 0, images = 0;
    std::unique_ptr<uint8_t[]> input, filters;
    uint8_t inputSign = 0, outputSign = 0;
    std::unique_ptr<uint32_t[]> bias, scales;
};

static HRESULT LowerDml(const DML_OPERATOR_DESC *op, UINT count, const DML_BINDING_DESC *inputs,
                        SUNXI_QCONV_WIDE &job, SUNXI_QCONV_EXECUTE *gpu,
                        sunxi::Plane &shape, DmlBatch &batch)
{
    if (!op || !op->Desc || !inputs || count != 9) return E_INVALIDARG;
    if (op->Type != DML_OPERATOR_QUANTIZED_LINEAR_CONVOLUTION) return DXGI_ERROR_UNSUPPORTED;
    const auto &c = *static_cast<const DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC *>(op->Desc);
    if (c.DimensionCount != 2 || !c.GroupCount || !c.Strides || !c.Dilations ||
        !c.StartPadding || !c.EndPadding) return E_INVALIDARG;
    const auto *filter = Buffer(c.FilterTensor);
    if (!filter || filter->DimensionCount != 4 || !filter->Sizes ||
        filter->Sizes[2] != filter->Sizes[3]) return E_INVALIDARG;
    shape.kernel = filter->Sizes[2];
    for (unsigned d = 0; d < 2; ++d) {
        shape.stride[d] = c.Strides[d];
        shape.dilation[d] = c.Dilations[d];
        shape.pad[d] = c.StartPadding[d];
        shape.pad[d + 2] = c.EndPadding[d];
        // Each GPU packet describes one unpadded, stride-one tile.
        if (gpu && (shape.kernel != 3 || c.Strides[d] != 1 || c.Dilations[d] != 1 ||
                    c.StartPadding[d] || c.EndPadding[d])) return DXGI_ERROR_UNSUPPORTED;
    }
    const auto *x = Buffer(c.InputTensor);
    if (!x || x->DimensionCount != 4 || !x->Sizes) return E_INVALIDARG;
    const auto *y = Buffer(c.OutputTensor);
    if (!y || y->DimensionCount != 4 || !y->Sizes) return E_INVALIDARG;
    const UINT h = x->Sizes[2], w = x->Sizes[3], channels = x->Sizes[1];
    batch.images = x->Sizes[0];
    if (!batch.images || batch.images > sunxi::MaxBatch) return DXGI_ERROR_UNSUPPORTED;
    batch.groups = c.GroupCount;
    batch.outputs = y->Sizes[1];
    if (!channels || channels > sunxi::MaxChannels || channels % batch.groups ||
        !batch.outputs || batch.outputs > sunxi::MaxChannels || batch.outputs % batch.groups)
        return DXGI_ERROR_UNSUPPORTED;
    const UINT depth = channels / batch.groups;
    if (shape.hwDepth(depth) > SUNXI_WIDE_CHANNELS)
        return DXGI_ERROR_UNSUPPORTED;
    job.ExtraChannels = static_cast<uint8_t>(shape.hwDepth(depth) - 1);
    shape.h = h;
    shape.w = w;
    if (!shape.valid() || size_t(batch.images) * channels * h * w > sunxi::MaxTensorBytes ||
        size_t(batch.images) * batch.outputs * shape.rows() * shape.cols() > sunxi::MaxTensorBytes)
        return DXGI_ERROR_UNSUPPORTED;
    const UINT inputBytes = batch.images * channels * h * w;
    const unsigned filterBytes = shape.kernel * shape.kernel * depth * batch.outputs;
    constexpr auto u8 = DML_TENSOR_DATA_TYPE_UINT8;
    constexpr auto f32 = DML_TENSOR_DATA_TYPE_FLOAT32;
    if (!DmlByte(x->DataType) || !DmlByte(filter->DataType) || !DmlByte(y->DataType))
        return DXGI_ERROR_UNSUPPORTED;
    if (gpu && (x->DataType != u8 || filter->DataType != u8 || y->DataType != u8))
        return DXGI_ERROR_UNSUPPORTED;
    batch.inputSign = DmlSign(x->DataType);
    batch.outputSign = DmlSign(y->DataType);
    const uint8_t weightSign = DmlSign(filter->DataType);
    const UINT bytes = shape.rows() * shape.cols() * batch.outputs * batch.images;
    if (!Match(c.OutputTensor, y->DataType, shape.rows(), shape.cols(), bytes, batch.outputs, batch.images))
        return DXGI_ERROR_UNSUPPORTED;
    // Scalar and per-output-channel parameters use contiguous [1,C,1,1].
    // The recorded metacommand still carries only one common scale/zero.
    const UINT scaleCount = !gpu && Match(c.FilterScaleTensor,f32,1,1,4u*batch.outputs,batch.outputs)
        ? batch.outputs : 1u;
    const UINT zeroCount = !gpu && Match(c.FilterZeroPointTensor,filter->DataType,1,1,batch.outputs,batch.outputs)
        ? batch.outputs : 1u;
    std::unique_ptr<float[]> weightsScale(new (std::nothrow) float[scaleCount]);
    std::unique_ptr<uint8_t[]> weightsZero(new (std::nothrow) uint8_t[zeroCount]());
    if (!weightsScale || !weightsZero) return E_OUTOFMEMORY;
    if (!gpu) {
        batch.input.reset(new (std::nothrow) uint8_t[inputBytes]);
        batch.filters.reset(new (std::nothrow) uint8_t[filterBytes]);
        batch.bias.reset(new (std::nothrow) uint32_t[batch.outputs]());
        batch.scales.reset(new (std::nothrow) uint32_t[batch.outputs]);
        if (!batch.input || !batch.filters || !batch.bias || !batch.scales) return E_OUTOFMEMORY;
    }

    job.Width = w;
    job.Height = h;
    float xs = 0, ys = 0;
    struct Port {
        const DML_TENSOR_DESC *tensor;
        DML_TENSOR_DATA_TYPE type;
        UINT height, width;
        void *ptr;
        size_t size;
    };
    const Port ports[] = {
        {c.InputTensor, x->DataType, h, w, batch.input.get(), inputBytes},
        {c.InputScaleTensor, f32, 1, 1, &xs, 4},
        {c.InputZeroPointTensor, x->DataType, 1, 1, &job.InputZero, 1},
        {c.FilterTensor, filter->DataType, shape.kernel, shape.kernel, batch.filters.get(), filterBytes},
        {c.FilterScaleTensor, f32, 1, 1, weightsScale.get(), 4u*scaleCount},
        {c.FilterZeroPointTensor, filter->DataType, 1, 1, weightsZero.get(), zeroCount},
        {c.BiasTensor, DML_TENSOR_DATA_TYPE_INT32, 1, 1, batch.bias.get(), 4 * batch.outputs},
        {c.OutputScaleTensor, f32, 1, 1, &ys, 4},
        {c.OutputZeroPointTensor, y->DataType, 1, 1, &job.OutputZero, 1}
    };
    for (UINT i = 0; i < count; ++i) {
        const Port &p = ports[i];
        if (!p.tensor && (i == 2 || i == 5 || i == 6 || i == 8) && inputs[i].Type == DML_BINDING_TYPE_NONE)
            continue;
        const UINT planes = i == 0 ? channels : i == 3 ? depth :
            i == 4 ? scaleCount : i == 5 ? zeroCount : i == 6 ? batch.outputs : 1u;
        const UINT items = i == 0 ? batch.images : i == 3 ? batch.outputs : 1u;
        if (!Match(p.tensor, p.type, p.height, p.width, p.size, planes, items))
            return DXGI_ERROR_UNSUPPORTED;
        uint64_t *address = nullptr;
        if (gpu && i == 0) address = &gpu->Input;
        if (gpu && i == 3) address = &gpu->Filter;
        if (gpu && i == 6) address = &gpu->Bias;
        HRESULT hr = address ? GpuAddress(inputs[i], p.tensor, p.size, address)
                             : Transfer(inputs[i], p.tensor, p.ptr, p.size, false);
        if (FAILED(hr)) return hr;
    }
    if (!(xs > 0 && ys > 0) || !std::isnormal(xs) || !std::isnormal(ys)) return E_INVALIDARG;
    job.InputZero ^= batch.inputSign;
    job.OutputZero ^= batch.outputSign;
    job.FilterZero = 128;
    const unsigned taps = filterBytes / batch.outputs;
    const uint32_t margin = 9u*shape.hwDepth(depth)*255u*128u;
    for (unsigned i = 0; i < batch.outputs; ++i) {
        const float ws = weightsScale[scaleCount == 1 ? 0 : i];
        const float scale = xs * ws / ys;
        if (!(ws > 0) || !std::isnormal(ws) || !std::isnormal(scale)) return E_INVALIDARG;
        const int center = weightsZero[zeroCount == 1 ? 0 : i] ^ weightSign;
        if (gpu) {
            if (center != 128) return DXGI_ERROR_UNSUPPORTED;
            std::memcpy(&job.ScaleBits, &scale, sizeof(scale));
            break;
        }
        std::memcpy(&batch.scales[i], &scale, sizeof(scale));
        if (batch.bias[i] > 0x7fffffffu-margin && batch.bias[i] < 0x80000000u+margin)
            return E_INVALIDARG;
        for (unsigned k = 0; k < taps; ++k) {
            auto &wgt = batch.filters[i*taps + k];
            const int value = int(wgt ^ weightSign) - center;
            if (value < -128 || value > 127) return DXGI_ERROR_UNSUPPORTED;
            wgt = static_cast<uint8_t>(value+128);
        }
    }
    return S_OK;
}

extern "C" SUNXI_EP_API HRESULT SunxiNpuRunDirectML(SUNXI_NPU_EP_HANDLE device,
    const DML_OPERATOR_DESC *op, UINT count, const DML_BINDING_DESC *inputs,
    const DML_BINDING_DESC *output, uint32_t *sequence)
{
    if (sequence) *sequence = 0;
    if (!device || !op || !op->Desc || !inputs || !output) return E_INVALIDARG;
    if (op->Type == DML_OPERATOR_CONVOLUTION)
        return RunFloatingConvolution(device,*static_cast<const DML_CONVOLUTION_OPERATOR_DESC *>(op->Desc),
                                      count,inputs,*output,sequence);
    if (op->Type == DML_OPERATOR_GEMM || op->Type == DML_OPERATOR_QUANTIZED_LINEAR_MATRIX_MULTIPLY)
        return RunDmlMatrix(device, *op, count, inputs, *output, sequence);
    SUNXI_QCONV_WIDE job = {};
    sunxi::Plane shape = {};
    DmlBatch batch;
    HRESULT hr = LowerDml(op, count, inputs, job, nullptr, shape, batch);
    if (FAILED(hr)) return hr;
    const auto &c = *static_cast<const DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC *>(op->Desc);
    UINT bytes = shape.rows() * shape.cols() * batch.outputs * batch.images;
    if (FAILED(CheckBinding(*output, c.OutputTensor, bytes))) return E_INVALIDARG;
    std::unique_ptr<uint8_t[]> result(new (std::nothrow) uint8_t[bytes]);
    if (!result) return E_OUTOFMEMORY;
    uint32_t completed = 0;
    const UINT depth = Buffer(c.InputTensor)->Sizes[1] / batch.groups;
    std::unique_ptr<SUNXI_NPU_ESCAPE_BATCH> tiles;
    if (sunxi::SupportsTileBatch(device)) tiles.reset(new (std::nothrow) SUNXI_NPU_ESCAPE_BATCH{});
    for (UINT plane = 0; plane < batch.images * batch.outputs; ++plane) {
        const UINT i = plane % batch.outputs;
        const UINT group = plane / (batch.outputs / batch.groups);
        const auto *src = batch.input.get() + group * depth * shape.h * shape.w;
        auto *dest = result.get() + plane * shape.rows() * shape.cols();
        shape.filter(job.Filter, batch.filters.get() + i * shape.kernel * shape.kernel * depth, depth);
        job.BiasBits = batch.bias[i];
        job.ScaleBits = batch.scales[i];
        const int rc = sunxi::RunPlane(device, job, shape, depth, src, dest, &completed,
                                      batch.inputSign, batch.outputSign, nullptr, tiles.get());
        if (rc) return rc == SUNXI_EP_UNSUPPORTED ? DXGI_ERROR_UNSUPPORTED : E_FAIL;
    }
    hr = Transfer(*output, c.OutputTensor, result.get(), bytes, true);
    if (SUCCEEDED(hr) && sequence) *sequence = completed;
    return hr;
}

extern "C" SUNXI_EP_API HRESULT SunxiNpuRecordDirectML(ID3D12Device5 *device,
    ID3D12GraphicsCommandList4 *list, const DML_OPERATOR_DESC *op, UINT count,
    const DML_BINDING_DESC *inputs, const DML_BINDING_DESC *output, ID3D12MetaCommand **retained)
{
    if (!retained) return E_INVALIDARG;
    *retained = nullptr;
    if (!device || !list || !output) return E_INVALIDARG;
    SUNXI_QCONV_WIDE job = {};
    SUNXI_QCONV_EXECUTE exec = {};
    sunxi::Plane shape = {};
    DmlBatch batch;
    HRESULT hr = LowerDml(op, count, inputs, job, &exec, shape, batch);
    if (FAILED(hr)) return hr;
    const auto &c = *static_cast<const DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC *>(op->Desc);
    SUNXI_QCONV_CREATE create = {};
    create.Width = job.Width;
    create.Height = job.Height;
    create.ScaleBits = job.ScaleBits;
    create.ZeroPoints = job.InputZero | (UINT64(job.FilterZero) << 8) | (UINT64(job.OutputZero) << 16) |
                        (UINT64(job.ExtraChannels) << 24) | (UINT64(batch.outputs - 1u) << 32) |
                        (UINT64(batch.groups - 1u) << 43) | (UINT64(batch.images - 1u) << 54);
    SUNXI_GPU_PLAN plan;
    if (!SunxiGpuPlan(&create, &plan)) return DXGI_ERROR_UNSUPPORTED;
    hr = GpuAddress(*output, c.OutputTensor, plan.Bytes[3], &exec.Output);
    if (FAILED(hr)) return hr;
    if (!SunxiGpuBindings(&plan, &exec)) return E_INVALIDARG;
    const GUID id = SUNXI_DML_MC_CONV_GUID_INIT;
    hr = device->CreateMetaCommand(id, 1, &create, sizeof(create), IID_PPV_ARGS(retained));
    if (FAILED(hr)) return hr;
    list->InitializeMetaCommand(*retained, nullptr, 0);
    list->ExecuteMetaCommand(*retained, &exec, sizeof(exec));
    return S_OK;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "windows.h"
#include <cassert>
#include <cstring>
#include <vector>

enum DML_TENSOR_DATA_TYPE { DML_TENSOR_DATA_TYPE_UINT8, DML_TENSOR_DATA_TYPE_INT32, DML_TENSOR_DATA_TYPE_FLOAT32,
                            DML_TENSOR_DATA_TYPE_FLOAT16, DML_TENSOR_DATA_TYPE_INT8 };
enum { DML_TENSOR_TYPE_BUFFER, DML_BINDING_TYPE_BUFFER, DML_BINDING_TYPE_NONE,
       D3D12_RESOURCE_DIMENSION_BUFFER, DML_OPERATOR_QUANTIZED_LINEAR_CONVOLUTION, DML_OPERATOR_GEMM,
       DML_OPERATOR_QUANTIZED_LINEAR_MATRIX_MULTIPLY, DML_OPERATOR_ACTIVATION_RELU,
       DML_OPERATOR_CONVOLUTION };
struct D3D12_RANGE { size_t Begin, End; };
struct ID3D12Resource {
    uint64_t address = 0;
    std::vector<uint8_t> data;
    bool mapped = false;
    struct Desc { int Dimension; uint64_t Width; };
    Desc GetDesc() const { return {D3D12_RESOURCE_DIMENSION_BUFFER, data.size()}; }
    uint64_t GetGPUVirtualAddress() const { return address; }
    HRESULT Map(unsigned sub, const D3D12_RANGE *r, void **ptr) {
        assert(!sub && !mapped && r->Begin <= r->End && r->End <= data.size());
        mapped = true;
        *ptr = data.data();
        return S_OK;
    }
    void Unmap(unsigned sub, const D3D12_RANGE *r) {
        assert(!sub && mapped && r->Begin <= r->End && r->End <= data.size());
        mapped = false;
    }
};
struct ID3D12MetaCommand { SUNXI_QCONV_CREATE create; };
struct ID3D12Device5 {
    ID3D12MetaCommand command = {};
    HRESULT CreateMetaCommand(GUID, unsigned mask, const void *data, size_t n, ID3D12MetaCommand **out) {
        assert(mask == 1 && n == sizeof(command.create));
        std::memcpy(&command.create, data, n);
        *out = &command;
        return S_OK;
    }
};
struct ID3D12GraphicsCommandList4 {
    SUNXI_QCONV_EXECUTE exec = {};
    ID3D12MetaCommand *init = nullptr;
    unsigned recorded = 0;
    void InitializeMetaCommand(ID3D12MetaCommand *cmd, void *data, size_t n) {
        assert(cmd && !data && !n);
        init = cmd;
    }
    void ExecuteMetaCommand(ID3D12MetaCommand *cmd, const void *data, size_t n) {
        assert(init && init == cmd && n == sizeof(exec));
        ++recorded;
        std::memcpy(&exec, data, n);
    }
};
struct DML_BUFFER_TENSOR_DESC {
    DML_TENSOR_DATA_TYPE DataType;
    UINT DimensionCount;
    const UINT *Sizes, *Strides;
    uint64_t TotalTensorSizeInBytes;
};
struct DML_TENSOR_DESC { int Type; const void *Desc; };
struct DML_BUFFER_BINDING { ID3D12Resource *Buffer; uint64_t Offset, SizeInBytes; };
struct DML_BINDING_DESC { int Type; const void *Desc; };
struct DML_OPERATOR_DESC { int Type; const void *Desc; };
enum DML_MATRIX_TRANSFORM { DML_MATRIX_TRANSFORM_NONE, DML_MATRIX_TRANSFORM_TRANSPOSE };
struct DML_GEMM_OPERATOR_DESC {
    const DML_TENSOR_DESC *ATensor, *BTensor, *CTensor, *OutputTensor;
    DML_MATRIX_TRANSFORM TransA, TransB;
    float Alpha, Beta;
    const DML_OPERATOR_DESC *FusedActivation;
};
struct DML_ACTIVATION_RELU_OPERATOR_DESC {
    const DML_TENSOR_DESC *InputTensor, *OutputTensor;
};
struct DML_QUANTIZED_LINEAR_MATRIX_MULTIPLY_OPERATOR_DESC {
    const DML_TENSOR_DESC *ATensor, *AScaleTensor, *AZeroPointTensor;
    const DML_TENSOR_DESC *BTensor, *BScaleTensor, *BZeroPointTensor;
    const DML_TENSOR_DESC *OutputScaleTensor, *OutputZeroPointTensor, *OutputTensor;
};
enum DML_CONVOLUTION_MODE { DML_CONVOLUTION_MODE_CONVOLUTION, DML_CONVOLUTION_MODE_CROSS_CORRELATION };
enum DML_CONVOLUTION_DIRECTION { DML_CONVOLUTION_DIRECTION_FORWARD, DML_CONVOLUTION_DIRECTION_BACKWARD };
struct DML_CONVOLUTION_OPERATOR_DESC {
    const DML_TENSOR_DESC *InputTensor, *FilterTensor, *BiasTensor, *OutputTensor;
    DML_CONVOLUTION_MODE Mode;
    DML_CONVOLUTION_DIRECTION Direction;
    UINT DimensionCount;
    const UINT *Strides, *Dilations, *StartPadding, *EndPadding, *OutputPadding;
    UINT GroupCount;
    const DML_OPERATOR_DESC *FusedActivation;
};
struct DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC {
    const DML_TENSOR_DESC *InputTensor, *InputScaleTensor, *InputZeroPointTensor, *FilterTensor;
    const DML_TENSOR_DESC *FilterScaleTensor, *FilterZeroPointTensor, *BiasTensor, *OutputScaleTensor;
    const DML_TENSOR_DESC *OutputZeroPointTensor, *OutputTensor;
    UINT DimensionCount;
    const UINT *Strides, *Dilations, *StartPadding, *EndPadding;
    UINT GroupCount;
};

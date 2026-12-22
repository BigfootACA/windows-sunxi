/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "sunxi_directml.h"
#include <cstring>

// One public DML_GEMM_OPERATOR_DESC and the same independent answer for
// both the descriptor bridge and the full Windows DirectML runtime probe.
struct DmlGemmSample {
    static constexpr unsigned A = 0, B = 256, Y = 512, Total = 528;
    static constexpr unsigned BytesA = 24, BytesB = 24, BytesY = 16;
    UINT sizes[3][4] = {{1,1,2,3},{1,1,3,2},{1,1,2,2}};
    DML_BUFFER_TENSOR_DESC buffers[3] = {};
    DML_TENSOR_DESC tensors[3] = {};
    DML_GEMM_OPERATOR_DESC gemm = {};
    DML_OPERATOR_DESC op = {};
    DmlGemmSample() {
        for (unsigned i = 0; i < 3; ++i) {
            buffers[i].DataType = DML_TENSOR_DATA_TYPE_FLOAT32;
            buffers[i].DimensionCount = 4;
            buffers[i].Sizes = sizes[i];
            buffers[i].TotalTensorSizeInBytes = i == 2 ? BytesY : BytesA;
            tensors[i] = {DML_TENSOR_TYPE_BUFFER, &buffers[i]};
        }
        gemm.ATensor = &tensors[0];
        gemm.BTensor = &tensors[1];
        gemm.OutputTensor = &tensors[2];
        gemm.TransA = gemm.TransB = DML_MATRIX_TRANSFORM_NONE;
        gemm.Alpha = 1.f;
        op = {DML_OPERATOR_GEMM,&gemm};
    }
    void fill(void *ptr) const {
        auto *data = static_cast<uint8_t *>(ptr);
        const float a[] = {1,2,-1,3,0,2}, b[] = {2,-1,1,3,-2,4};
        std::memset(data, 0xcd, Total);
        std::memcpy(data+A,a,sizeof(a));
        std::memcpy(data+B,b,sizeof(b));
    }
    bool check(const void *result) const {
        const float answer[] = {6,1,2,5};
        return !std::memcmp(result,answer,sizeof(answer));
    }
    HRESULT mapped(SUNXI_NPU_EP_HANDLE handle, ID3D12Resource *buffer, uint32_t *sequence) const {
        DML_BUFFER_BINDING a = {buffer,A,BytesA}, b = {buffer,B,BytesB}, y = {buffer,Y,BytesY};
        const DML_BINDING_DESC inputs[] = {
            {DML_BINDING_TYPE_BUFFER,&a},{DML_BINDING_TYPE_BUFFER,&b},{DML_BINDING_TYPE_NONE,nullptr}
        };
        const DML_BINDING_DESC result = {DML_BINDING_TYPE_BUFFER,&y};
        return SunxiNpuRunDirectML(handle,&op,3,inputs,&result,sequence);
    }
};

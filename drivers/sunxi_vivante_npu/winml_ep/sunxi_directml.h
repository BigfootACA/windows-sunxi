/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "sunxi_npu_ep.h"
#include <windows.h>
#ifndef DML_TARGET_VERSION
#define DML_TARGET_VERSION 0x2100
#endif
#include <DirectML.h>

// Pass descriptor fields in order, including NONE for absent optional
// tensors. Bind nine inputs for quantized convolution, eight for quantized
// matrix multiplication or three for floating GEMM. Inputs must be CPU
// readable and writes complete. The output must be CPU writable.
// Synchronous VIP execution. The last verified sequence is published only
// after all output bytes are committed to the resource.
extern "C" SUNXI_EP_API HRESULT SunxiNpuRunDirectML(
    SUNXI_NPU_EP_HANDLE device, const DML_OPERATOR_DESC *op,
    UINT count, const DML_BINDING_DESC *inputs, const DML_BINDING_DESC *output,
    uint32_t *sequence);

// Record a VIP9000 metacommand on its D3D12 compute queue. Scale and zero
// point bindings are CPU-readable constants. Keep the returned command and
// tensor buffers alive in UAV state until the command list completes.
// Valid 3x3, stride one, scalar scales. A single recorded command may
// generate several ordered GPUVA packets. Output must not overlap an input.
// Discard the whole output if any packet or the queue fence fails.
extern "C" SUNXI_EP_API HRESULT SunxiNpuRecordDirectML(ID3D12Device5 *device,
    ID3D12GraphicsCommandList4 *list, const DML_OPERATOR_DESC *op, UINT count,
    const DML_BINDING_DESC *inputs, const DML_BINDING_DESC *output, ID3D12MetaCommand **retained);

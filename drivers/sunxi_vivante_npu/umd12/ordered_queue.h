/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../sunxi_npu_gpuva.h"

// The monitored fence belongs to one queue. Its CPU mapping is read-only.
// Never recycle a page while even one submission on it can still be read.
constexpr uint32_t GpuPageBytes = 4096;
constexpr uint32_t PacketStride = 256;
static_assert(sizeof(SUNXI_NPU_CMD_PACKET) <= PacketStride, "GPUVA packet alignment");
template<class Buffer>
struct PacketPage {
    Buffer memory;
    PacketPage *next;
    uint32_t used;
    uint64_t last;
};

template<class Buffer, class Allocate>
static HRESULT AcquirePacket(PacketPage<Buffer> *head, uint64_t submitted, uint64_t completed,
                             Allocate allocate, void **cpu, uint64_t *va)
{
    if (completed > submitted || submitted >= UINT64_MAX - 1) return DXGI_ERROR_DEVICE_REMOVED;
    auto *p = head;
    while (p->used == GpuPageBytes) {
        if (p->last <= completed) {
            p->used = 0;
            break;
        }
        if (!p->next) {
            const HRESULT hr = allocate(&p->next);
            if (FAILED(hr)) return hr;
        }
        p = p->next;
    }
    *cpu = static_cast<uint8_t *>(p->memory.CpuBase) + p->used;
    *va = p->memory.GpuVa + p->used;
    p->used += PacketStride;
    p->last = submitted + 1;
    return S_OK;
}

// Upload and readback execute in the same scheduler context as convolution.
// A queue wait must order copies too, including the first upload.
template<class Submit>
static HRESULT RunGpuCopy(uint64_t dst, uint64_t src, uint64_t bytes, Submit submit)
{
    if (bytes > SUNXI_GPU_MAX_BYTES || !SunxiGpuCopyRange(dst, src, bytes)) return E_INVALIDARG;
    SUNXI_NPU_CMD_PACKET cmd = {};
    cmd.Magic = SUNXI_NPU_CMD_MAGIC;
    cmd.Op = SunxiNpuCmdCopyBuffer;
    while (bytes) {
        cmd.InputGpuVa = src;
        cmd.OutputGpuVa = dst;
        cmd.DimW = bytes > SUNXI_GPU_COPY_BYTES ? SUNXI_GPU_COPY_BYTES : static_cast<uint32_t>(bytes);
        const HRESULT hr = submit(cmd);
        if (FAILED(hr)) return hr;
        src += cmd.DimW;
        dst += cmd.DimW;
        bytes -= cmd.DimW;
    }
    return S_OK;
}

// Keep a whole number of elements in each command, including 12-byte RGB.
template<class Submit>
static HRESULT RunGpuFill(uint64_t dst, uint64_t bytes, uint32_t period,
                           const uint32_t *pattern, Submit submit)
{
    if (!pattern || !SunxiGpuRange(dst,bytes) || bytes > SUNXI_GPU_MAX_BYTES ||
        !SunxiGpuFillPeriod(period) || bytes % period) return E_INVALIDARG;
    SUNXI_NPU_CMD_PACKET cmd = {};
    cmd.Magic = SUNXI_NPU_CMD_MAGIC;
    cmd.Op = SunxiNpuCmdFillBuffer;
    cmd.Param1 = period;
    cmd.DimN = pattern[0];
    cmd.DimC = pattern[1];
    cmd.DimH = pattern[2];
    cmd.Param0 = pattern[3];
    const uint32_t limit = SUNXI_GPU_COPY_BYTES / period * period;
    while (bytes) {
        cmd.OutputGpuVa = dst;
        cmd.DimW = bytes > limit ? limit : static_cast<uint32_t>(bytes);
        if (!SunxiGpuValidFill(&cmd)) return E_INVALIDARG;
        const HRESULT hr = submit(cmd);
        if (FAILED(hr)) return hr;
        dst += cmd.DimW;
        bytes -= cmd.DimW;
    }
    return S_OK;
}

#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <TraceLoggingProvider.h>
#include "gpu_fw_boot.hxx"
#include "gpu_backend.hxx"
#include "gpu_power_client.hxx"
#include "../dod/adapter.hxx"
extern "C" {
#include "../../../lib/sunxi_common/sunxi_log.h"
#include "pvr_regs.h"
#include "pvr_fwif_submit.h"
}

namespace sunxi_gpu_fw_boot {

constexpr ULONG kBootTimeoutMs = 2000u;

inline bool IsRevoked(volatile LONG *revokedFlag)
{
    return revokedFlag && (InterlockedCompareExchange(revokedFlag, 0, 0) != 0);
}

inline ULONG Rd32Safe(PUCHAR base, ULONG len, ULONG off, volatile LONG *revoked, bool *ok)
{
    if (!base || IsRevoked(revoked) || !PvrRegOffsetFits(off, 4u, len)) {
        if (ok) *ok = false;
        return 0u;
    }
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32Safe(PUCHAR base, ULONG len, ULONG off, ULONG val, volatile LONG *revoked, bool *ok)
{
    if (!base || IsRevoked(revoked) || !PvrRegOffsetFits(off, 4u, len)) {
        if (ok) *ok = false;
        return;
    }
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

inline ULONGLONG Rd64Safe(PUCHAR base, ULONG len, ULONG off, volatile LONG *revoked, bool *ok)
{
    if (!base || IsRevoked(revoked) || !PvrRegOffsetFits(off, 8u, len)) {
        if (ok) *ok = false;
        return 0ULL;
    }
    const ULONG lo = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
    const ULONG hi = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off + 4u));
    return static_cast<ULONGLONG>(lo) | (static_cast<ULONGLONG>(hi) << 32);
}

inline VOID Wr64Safe(PUCHAR base, ULONG len, ULONG off, ULONGLONG val, volatile LONG *revoked, bool *ok)
{
    if (!base || IsRevoked(revoked) || !PvrRegOffsetFits(off, 8u, len)) {
        if (ok) *ok = false;
        return;
    }
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), static_cast<ULONG>(val & 0xFFFFFFFFULL));
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off + 4u), static_cast<ULONG>(val >> 32));
}

inline ULONG Align4k(ULONG v)
{
    return (v + PVR_MIPS_PAGE_SIZE - 1u) & ~(PVR_MIPS_PAGE_SIZE - 1u);
}

inline VOID DelayMs(ULONG ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL * static_cast<LONGLONG>(ms);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

NTSTATUS AllocFwMem(ULONG sizeBytes, SUNXI_GPU_FW_MEM *out);
VOID FreeFwMem(SUNXI_GPU_FW_MEM *m);

NTSTATUS AllocAndMapFixed(
    SUNXI_GPU_FW_RUNTIME *rt,
    ULONG fwOffset,
    ULONG sizeBytes,
    ULONG physBusWidth,
    bool uncached,
    SUNXI_GPU_FW_MEM *out);

NTSTATUS AllocAndMapDyn(
    SUNXI_GPU_FW_RUNTIME *rt,
    ULONG sizeBytes,
    ULONG physBusWidth,
    bool uncached,
    SUNXI_GPU_FW_MEM *out);

VOID FreeAllFwMem(SUNXI_GPU_FW_RUNTIME *rt);

} // namespace sunxi_gpu_fw_boot

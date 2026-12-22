#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dp_pipeline.hxx"
#include "pipeline.hxx"
extern "C" {
#include "sun60i_hw_calc.h"
}

namespace sunxi_dp_pipeline {

constexpr ULONG kTrVideoStreamEn = 0x800u;

inline ULONG Rd32(PUCHAR base, ULONG off)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32(PUCHAR base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

inline USHORT Rd16(PUCHAR base, ULONG off)
{
    return READ_REGISTER_USHORT(reinterpret_cast<volatile USHORT *>(base + off));
}

inline VOID Wr16(PUCHAR base, ULONG off, USHORT val)
{
    WRITE_REGISTER_USHORT(reinterpret_cast<volatile USHORT *>(base + off), val);
}

inline VOID PmaWr(PUCHAR pma, ULONG wordAddr, USHORT val)
{
    Wr16(pma, wordAddr << 1, val);
}

inline USHORT PmaRd(PUCHAR pma, ULONG wordAddr)
{
    return Rd16(pma, wordAddr << 1);
}

inline VOID SetBits32(PUCHAR base, ULONG off, ULONG shift, ULONG width, ULONG val)
{
    const ULONG mask = (width >= 32u) ? 0xFFFFFFFFu : (((1u << width) - 1u) << shift);
    ULONG r = Rd32(base, off);
    r = (r & ~mask) | ((val << shift) & mask);
    Wr32(base, off, r);
}

inline VOID DelayUs(ULONG us)
{
    if (us < 50u) {
        KeStallExecutionProcessor(us);
        return;
    }
    LARGE_INTEGER interval;
    interval.QuadPart = -10LL * static_cast<LONGLONG>(us);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

VOID AuxPhyPowerOn(SUNXI_DP_HW *dp);
VOID Combo0ApplyLaneRemapAndInvert(SUNXI_DP_HW *dp);
NTSTATUS Combo0ConfigureRateAndLanes(SUNXI_DP_HW *dp, ULONG rateMbps, ULONG lanes);
VOID Combo0SetSwingPre(SUNXI_DP_HW *dp, ULONG lanes, const UCHAR sw[4], const UCHAR pre[4]);

} // namespace sunxi_dp_pipeline

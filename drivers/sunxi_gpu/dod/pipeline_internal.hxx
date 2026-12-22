#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pipeline.hxx"
extern "C" {
#include "sun60i_hw_calc.h"
}

namespace sunxi_pipeline {

inline ULONG Rd32(PUCHAR base, ULONG off)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32(PUCHAR base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

inline UCHAR Rd8(PUCHAR base, ULONG off)
{
    return READ_REGISTER_UCHAR(reinterpret_cast<volatile UCHAR *>(base + off));
}

inline VOID Wr8(PUCHAR base, ULONG off, UCHAR val)
{
    WRITE_REGISTER_UCHAR(reinterpret_cast<volatile UCHAR *>(base + off), val);
}

inline VOID Mod8(PUCHAR base, ULONG off, UCHAR clearBits, UCHAR setBits)
{
    Wr8(base, off, static_cast<UCHAR>((Rd8(base, off) & ~clearBits) | setBits));
}

inline VOID Wr16Pair(PUCHAR base, ULONG lowOff, USHORT val)
{
    Wr8(base, lowOff, static_cast<UCHAR>(val & 0xFFu));
    Wr8(base, lowOff + 1, static_cast<UCHAR>(val >> 8));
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

} // namespace sunxi_pipeline

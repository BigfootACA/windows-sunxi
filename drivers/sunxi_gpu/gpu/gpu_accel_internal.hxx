#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_accel_clients.hxx"

namespace sunxi_gpu_accel {

/*
 * A733 User Manual V0.91, 14.5: the mixer takes layers up to 7680x7680 and
 * writes up to 2048x2048; the rotator takes and writes up to 4096x4096.
 * What the provider reports can only lower these.
 */
const ULONG kMixerMaxIn = 7680u;
const ULONG kMixerMaxOut = 2048u;
const ULONG kRotateMax = 4096u;
const ULONG kMaxPitch = 0x00100000u;    /* 1 MiB a row: far above any real one, keeps the 64-bit sums small */

inline ULONG MinNonZero(ULONG limit, ULONG reported)
{
    return (reported != 0u && reported < limit) ? reported : limit;
}

} // namespace sunxi_gpu_accel

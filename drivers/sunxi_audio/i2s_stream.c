/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_stream.h"
#include <string.h>

int SunxiI2sPlanClock(const SUNXI_I2S_PROFILE *p, SUNXI_I2S_CLOCK_PLAN *plan)
{
    uint64_t bclk;
    if (!p || !plan || p->SampleRateHz != SUNXI_I2S_TARGET_RATE_HZ ||
        p->Channels != SUNXI_I2S_TARGET_CHANNELS ||
        p->Slots != SUNXI_I2S_TARGET_SLOTS ||
        p->SlotBits != SUNXI_I2S_TARGET_SLOT_BITS || !p->InputClockHz)
        return 0;
    bclk = (uint64_t)p->SampleRateHz * p->Slots * p->SlotBits;
    if (!bclk || bclk > UINT32_MAX || p->InputClockHz % bclk)
        return 0;
    uint64_t ratio = p->InputClockHz / bclk;
    if (!ratio || ratio > UINT32_MAX)
        return 0;
    plan->BitClockHz = (uint32_t)bclk;
    plan->IntegerInputToBclkRatio = (uint32_t)ratio;
    return 1;
}

int SunxiI2sCanStart(const SUNXI_I2S_PROFILE *p,
    const SUNXI_I2S_STREAM_OWNERSHIP *o)
{
    SUNXI_I2S_CLOCK_PLAN plan;
    if (!o || !SunxiI2sPlanClock(p, &plan))
        return 0;
    return o->ClockReserved == 1 && o->CodecReady == 1 &&
        o->DmaBound == 1 && o->DmaBufferOwned == 1 &&
        o->FormatValid == 1;
}

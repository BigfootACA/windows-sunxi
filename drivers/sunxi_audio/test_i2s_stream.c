/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_stream.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    SUNXI_I2S_PROFILE p = {48000,2,2,32,24576000};
    SUNXI_I2S_CLOCK_PLAN plan = {0};
    SUNXI_I2S_STREAM_OWNERSHIP o = {1,1,1,1,1};
    assert(SUNXI_I2S_TARGET_BCLK_HZ == 3072000u);
    assert(SunxiI2sPlanClock(&p,&plan) && plan.BitClockHz==3072000u && plan.IntegerInputToBclkRatio==8u);
    assert(SunxiI2sCanStart(&p,&o));
    o.DmaBound=0; assert(!SunxiI2sCanStart(&p,&o)); o.DmaBound=1;
    o.ClockReserved=0; assert(!SunxiI2sCanStart(&p,&o)); o.ClockReserved=1;
    o.CodecReady=0; assert(!SunxiI2sCanStart(&p,&o)); o.CodecReady=1;
    o.DmaBufferOwned=0; assert(!SunxiI2sCanStart(&p,&o)); o.DmaBufferOwned=1;
    o.FormatValid=0; assert(!SunxiI2sCanStart(&p,&o)); o.FormatValid=1;
    p.InputClockHz=24000000; assert(!SunxiI2sPlanClock(&p,&plan));
    p.InputClockHz=24576000; p.SlotBits=24; assert(!SunxiI2sPlanClock(&p,&plan));
    p.SlotBits=32; p.SampleRateHz=44100; assert(!SunxiI2sPlanClock(&p,&plan));
    p.SampleRateHz=48000; p.InputClockHz=3072000u*256u; assert(SunxiI2sPlanClock(&p,&plan) && plan.IntegerInputToBclkRatio==256u);
    puts("I2S3 exact BCLK/divider and fail-closed ownership vectors: PASS");
}

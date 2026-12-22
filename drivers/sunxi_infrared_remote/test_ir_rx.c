/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ir_rx.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const SUNXI_IR_RX_PROFILE profile={24000000,256,64,256,10,2000};
int main(void)
{
    SUNXI_IR_RX_STATE s; SunxiIrRxReset(&s);
    SUNXI_IR_RX_FIFO_SNAPSHOT empty={0};
    assert(SunxiIrRxPush(&profile,&s,&empty)==SunxiIrRxEmpty);
    const uint8_t a[]={0x83};
    SUNXI_IR_RX_FIFO_SNAPSHOT first={a,1,0,0};
    assert(SunxiIrRxPush(&profile,&s,&first)==SunxiIrRxPartial);
    const uint8_t b[]={0x82,0x05};
    SUNXI_IR_RX_FIFO_SNAPSHOT end={b,2,1,0};
    assert(SunxiIrRxPush(&profile,&s,&end)==SunxiIrRxFrameReady);
    assert(s.Count==2 && s.Runs[0].Level==1 && s.Runs[0].Ticks==5 &&
        s.Runs[1].Level==0 && s.Runs[1].Ticks==5 && s.FrameReady);
    assert(SunxiIrRxPush(&profile,&s,&empty)==SunxiIrRxInvalid);
    SunxiIrRxReset(&s);
    SUNXI_IR_RX_PROFILE bad=profile; bad.SampleClockHz=0;
    assert(SunxiIrRxPush(&bad,&s,&first)==SunxiIrRxInvalid);
    const uint8_t zero[]={0x80};
    SUNXI_IR_RX_FIFO_SNAPSHOT invalid={zero,1,0,0};
    assert(SunxiIrRxPush(&profile,&s,&invalid)==SunxiIrRxInvalid && s.NeedsResync);
    assert(SunxiIrRxPush(&profile,&s,&first)==SunxiIrRxInvalid);
    SunxiIrRxReset(&s);
    SUNXI_IR_RX_FIFO_SNAPSHOT overflow={a,1,0,1};
    assert(SunxiIrRxPush(&profile,&s,&overflow)==SunxiIrRxOverrun && s.NeedsResync);
    assert(SunxiIrRxPush(&profile,&s,&first)==SunxiIrRxInvalid);
    SunxiIrRxReset(&s);
    uint8_t tooMany[65]={0};
    SUNXI_IR_RX_FIFO_SNAPSHOT oversized={tooMany,65,0,0};
    assert(SunxiIrRxPush(&profile,&s,&oversized)==SunxiIrRxInvalid);
    SUNXI_IR_RX_PROFILE tiny=profile; tiny.CaptureLimitBytes=1;
    SUNXI_IR_RX_FIFO_SNAPSHOT large={a,2,0,0};
    assert(SunxiIrRxPush(&tiny,&s,&large)==SunxiIrRxOverrun && s.NeedsResync);
    SunxiIrRxReset(&s);
    const uint8_t longRun[]={0xff};
    SUNXI_IR_RX_FIFO_SNAPSHOT badTiming={longRun,1,1,0};
    SUNXI_IR_RX_PROFILE narrow=profile; narrow.MaximumRunMicroseconds=100;
    assert(SunxiIrRxPush(&narrow,&s,&badTiming)==SunxiIrRxInvalid);
    puts("IR RX caller-profile, FIFO, pulse merge, overrun and resync vectors: PASS");
}

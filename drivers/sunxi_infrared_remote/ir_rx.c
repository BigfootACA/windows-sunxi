/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ir_rx.h"
#include <limits.h>
#include <string.h>

SUNXI_IR_RX_RESULT SunxiIrRxValidateProfile(const SUNXI_IR_RX_PROFILE *p)
{
    if (!p || !p->SampleClockHz || !p->SampleDivider ||
        !p->FifoCapacityBytes || p->FifoCapacityBytes>SUNXI_IR_RX_FIFO_MAX ||
        !p->CaptureLimitBytes || p->CaptureLimitBytes>SUNXI_IR_RX_CAPTURE_MAX ||
        !p->MinimumRunMicroseconds ||
        p->MaximumRunMicroseconds<p->MinimumRunMicroseconds)
        return SunxiIrRxInvalid;
    return SunxiIrRxPartial;
}

void SunxiIrRxReset(SUNXI_IR_RX_STATE *s)
{
    if (s) memset(s,0,sizeof(*s));
}

static int RunWithinProfile(const SUNXI_IR_RX_PROFILE *p,uint64_t ticks)
{
    if (ticks>UINT64_MAX/p->SampleDivider) return 0;
    uint64_t clocks=ticks*p->SampleDivider;
    if (clocks>UINT64_MAX/1000000u) return 0;
    uint64_t microseconds=clocks*1000000u/p->SampleClockHz;
    return microseconds>=p->MinimumRunMicroseconds &&
        microseconds<=p->MaximumRunMicroseconds;
}

SUNXI_IR_RX_RESULT SunxiIrRxPush(const SUNXI_IR_RX_PROFILE *p,
    SUNXI_IR_RX_STATE *s,const SUNXI_IR_RX_FIFO_SNAPSHOT *snap)
{
    if (SunxiIrRxValidateProfile(p)!=SunxiIrRxPartial || !s || !snap ||
        snap->PacketEnd>1 || snap->Overflow>1 || snap->Count>p->FifoCapacityBytes ||
        (snap->Count && !snap->Data))
        return SunxiIrRxInvalid;
    if (s->NeedsResync || s->FrameReady) return SunxiIrRxInvalid;
    if (snap->Overflow) {
        s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
        return SunxiIrRxOverrun;
    }
    if (!snap->Count) {
        if (snap->PacketEnd) {
            s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
            return SunxiIrRxInvalid;
        }
        return SunxiIrRxEmpty;
    }
    if (snap->Count>p->CaptureLimitBytes-s->CapturedBytes) {
        s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
        return SunxiIrRxOverrun;
    }
    for (uint32_t i=0;i<snap->Count;i++) {
        uint32_t level=(snap->Data[i]&0x80u)!=0;
        uint32_t ticks=snap->Data[i]&0x7fu;
        if (!ticks) {
            s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
            return SunxiIrRxInvalid;
        }
        if (s->Count && s->Runs[s->Count-1].Level==level) {
            if (s->Runs[s->Count-1].Ticks>UINT64_MAX-ticks) {
                s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
                return SunxiIrRxInvalid;
            }
            s->Runs[s->Count-1].Ticks+=ticks;
        } else {
            if (s->Count>=SUNXI_IR_RX_RUN_MAX) {
                s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
                return SunxiIrRxOverrun;
            }
            s->Runs[s->Count].Level=level;
            s->Runs[s->Count].Ticks=ticks;
            ++s->Count;
        }
    }
    s->CapturedBytes+=snap->Count;
    if (!snap->PacketEnd) return SunxiIrRxPartial;
    if (!s->Count) {
        s->NeedsResync=1;
        return SunxiIrRxInvalid;
    }
    for (uint32_t i=0;i<s->Count;i++) {
        if (!RunWithinProfile(p,s->Runs[i].Ticks)) {
            s->Count=0; s->CapturedBytes=0; s->NeedsResync=1;
            return SunxiIrRxInvalid;
        }
    }
    s->FrameReady=1;
    return SunxiIrRxFrameReady;
}

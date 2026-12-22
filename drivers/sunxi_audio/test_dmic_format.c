/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dmic_format.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    SUNXI_DMIC_FORMAT_REQUEST r={0};
    SUNXI_DMIC_FORMAT f;
    SUNXI_DMIC_BUFFER_PLAN p;
    r.SampleRate=48000; r.ValidBits=24; r.ChannelCount=8;
    r.ConnectedMask=255; r.ClockHz=24576000;
    for (uint32_t i=0;i<8;i++) r.Channels[i]=i;
    assert(SunxiDmicValidateFormat(&r,&f)==SunxiDmicValid);
    assert(f.RateField==0 && f.HighOversample && f.ChannelField==7 &&
        f.ChannelMap==0x76543210 && f.BlockAlign==32 && f.BytesPerSecond==1536000);
    assert(SunxiDmicValidateBuffer(&f,1024,4096,&p)==SunxiDmicValid);
    assert(p.PeriodFrames==32 && p.BufferPeriods==4);
    r.SampleRate=22050; r.ValidBits=16; r.ChannelCount=2;
    r.ConnectedMask=10; r.ClockHz=22579200; r.Channels[0]=3; r.Channels[1]=1;
    assert(SunxiDmicValidateFormat(&r,&f)==SunxiDmicValid);
    assert(f.RateField==2 && !f.HighOversample && f.ChannelMap==0x13 &&
        f.EnabledMask==10 && f.BlockAlign==4);
    assert(SunxiDmicValidateBuffer(&f,128,512,&p)==SunxiDmicValid);
    assert(SunxiDmicValidateBuffer(&f,126,512,&p)==SunxiDmicMisalignedPeriod);
    assert(SunxiDmicValidateBuffer(&f,128,513,&p)==SunxiDmicMisalignedPeriod);
    r.SampleRate=96000; assert(SunxiDmicValidateFormat(&r,&f)==SunxiDmicUnsupportedFormat);
    r.SampleRate=32000; r.ClockHz=22579200; assert(SunxiDmicValidateFormat(&r,&f)==SunxiDmicClockMismatch);
    r.SampleRate=48000; r.ClockHz=24576000; r.Channels[1]=3;
    assert(SunxiDmicValidateFormat(&r,&f)==SunxiDmicInvalidMapping);

    SUNXI_DMIC_BUFFER_OWNER owner=SunxiDmicOwnerCpu,next;
    assert(SunxiDmicTransitionBuffer(owner,SunxiDmicSubmit,1,1,0,0,&next)==SunxiDmicValid && next==SunxiDmicOwnerDevice);
    owner=next;
    assert(SunxiDmicTransitionBuffer(owner,SunxiDmicOverrun,1,0,0,0,&next)==SunxiDmicValid && next==SunxiDmicOwnerQuarantine);
    owner=next;
    assert(SunxiDmicTransitionBuffer(owner,SunxiDmicStop,1,0,1,0,&next)==SunxiDmicInvalidOwnership && next==owner);
    assert(SunxiDmicTransitionBuffer(owner,SunxiDmicStop,1,0,1,1,&next)==SunxiDmicValid && next==SunxiDmicOwnerCpu);
    puts("DMIC formats, periods, ownership and overrun vectors: PASS");
}

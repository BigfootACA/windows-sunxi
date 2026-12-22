/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dmic_format.h"
#include <limits.h>
#include <string.h>

typedef struct { uint32_t Rate, Field; } RATE_ENTRY;
static const RATE_ENTRY Rates[] = {
    {8000,5}, {11025,4}, {12000,4}, {16000,3}, {22050,2},
    {24000,2}, {32000,1}, {44100,0}, {48000,0}
};

SUNXI_DMIC_RESULT SunxiDmicValidateFormat(
    const SUNXI_DMIC_FORMAT_REQUEST *r, SUNXI_DMIC_FORMAT *out)
{
    uint32_t rateField = UINT32_MAX;
    if (!r || !out) return SunxiDmicInvalidArgument;
    memset(out,0,sizeof(*out));
    for (uint32_t i=0;i<sizeof(Rates)/sizeof(Rates[0]);++i)
        if (Rates[i].Rate==r->SampleRate) { rateField=Rates[i].Field; break; }
    if (rateField==UINT32_MAX || (r->ValidBits!=16 && r->ValidBits!=24))
        return SunxiDmicUnsupportedFormat;
    uint32_t requiredClock = r->SampleRate%11025u==0 ? 22579200u : 24576000u;
    if (r->ClockHz!=requiredClock) return SunxiDmicClockMismatch;
    if (!r->ChannelCount || r->ChannelCount>8 || !r->ConnectedMask ||
        r->ConnectedMask>255u) return SunxiDmicInvalidArgument;
    uint32_t enabled=0, map=0;
    for (uint32_t slot=0;slot<r->ChannelCount;++slot) {
        uint32_t channel=r->Channels[slot];
        if (channel>7) return SunxiDmicInvalidMapping;
        uint32_t bit=1u<<channel;
        if (!(r->ConnectedMask&bit) || (enabled&bit)) return SunxiDmicInvalidMapping;
        enabled|=bit;
        map|=channel<<(4u*slot);
    }
    uint32_t container=r->ValidBits==16?2u:4u;
    uint64_t align=(uint64_t)r->ChannelCount*container;
    uint64_t bps=align*r->SampleRate;
    if (align>UINT32_MAX || bps>UINT32_MAX) return SunxiDmicOverflow;
    out->RateField=rateField;
    out->HighOversample=r->SampleRate>=24000u;
    out->ChannelField=r->ChannelCount-1u;
    out->ChannelMap=map;
    out->EnabledMask=enabled;
    out->ContainerBytes=container;
    out->BlockAlign=(uint32_t)align;
    out->BytesPerSecond=(uint32_t)bps;
    return SunxiDmicValid;
}

SUNXI_DMIC_RESULT SunxiDmicValidateBuffer(
    const SUNXI_DMIC_FORMAT *f, uint32_t periodBytes,
    uint32_t bufferBytes, SUNXI_DMIC_BUFFER_PLAN *plan)
{
    if (!f || !plan || !f->BlockAlign || !f->BytesPerSecond ||
        !periodBytes || !bufferBytes) return SunxiDmicInvalidArgument;
    memset(plan,0,sizeof(*plan));
    if (periodBytes%f->BlockAlign || periodBytes%4u ||
        bufferBytes%periodBytes || bufferBytes<periodBytes)
        return SunxiDmicMisalignedPeriod;
    plan->PeriodBytes=periodBytes;
    plan->BufferBytes=bufferBytes;
    plan->PeriodFrames=periodBytes/f->BlockAlign;
    plan->BufferPeriods=bufferBytes/periodBytes;
    return SunxiDmicValid;
}

SUNXI_DMIC_RESULT SunxiDmicTransitionBuffer(
    SUNXI_DMIC_BUFFER_OWNER owner, SUNXI_DMIC_BUFFER_EVENT event,
    uint32_t mapped, uint32_t deviceSync, uint32_t cpuSync,
    uint32_t quiesced, SUNXI_DMIC_BUFFER_OWNER *next)
{
    if (!next || mapped>1 || deviceSync>1 || cpuSync>1 || quiesced>1)
        return SunxiDmicInvalidArgument;
    *next=owner;
    if (owner==SunxiDmicOwnerCpu && event==SunxiDmicSubmit &&
        mapped && deviceSync) { *next=SunxiDmicOwnerDevice; return SunxiDmicValid; }
    if (owner==SunxiDmicOwnerDevice && event==SunxiDmicComplete &&
        mapped && cpuSync) { *next=SunxiDmicOwnerCpu; return SunxiDmicValid; }
    if (owner==SunxiDmicOwnerDevice && event==SunxiDmicOverrun) {
        *next=SunxiDmicOwnerQuarantine; return SunxiDmicValid;
    }
    if ((owner==SunxiDmicOwnerDevice || owner==SunxiDmicOwnerQuarantine) &&
        event==SunxiDmicStop && mapped && cpuSync && quiesced) {
        *next=SunxiDmicOwnerCpu; return SunxiDmicValid;
    }
    return SunxiDmicInvalidOwnership;
}

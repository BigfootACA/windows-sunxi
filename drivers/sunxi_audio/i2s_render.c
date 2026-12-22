/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_render.h"
#include <string.h>

int SunxiI2sValidRenderPcm(const SUNXI_I2S_PCM *pcm)
{
    return pcm && pcm->IsPcm == 1 && pcm->SampleRateHz == SUNXI_I2S_TARGET_RATE_HZ &&
        pcm->Channels == SUNXI_I2S_TARGET_CHANNELS && pcm->ChannelMask == SUNXI_I2S_PCM_STEREO_MASK &&
        pcm->ContainerBits == SUNXI_I2S_PCM_CONTAINER_BITS && pcm->ValidBits == SUNXI_I2S_PCM_VALID_BITS &&
        pcm->FrameBytes == SUNXI_I2S_PCM_FRAME_BYTES &&
        pcm->AverageBytesPerSecond == SUNXI_I2S_PCM_AVERAGE_BYTES;
}

static int ValidPackets(const SUNXI_I2S_PACKETS *packets, uint64_t ownerEpoch)
{
    if (!packets || !packets->BackingId || packets->OwnerEpoch != ownerEpoch ||
        !packets->PacketCount || packets->PacketCount > 2 ||
        !packets->BytesPerPacket || packets->BytesPerPacket % SUNXI_I2S_PCM_FRAME_BYTES ||
        packets->ByteOffset % SUNXI_I2S_PCM_FRAME_BYTES || packets->ByteOffset > packets->CapacityBytes)
        return 0;
    uint64_t length = (uint64_t)packets->PacketCount * packets->BytesPerPacket;
    return length <= SUNXI_I2S_MAX_RING_BYTES && length <= packets->CapacityBytes - packets->ByteOffset;
}

SUNXI_I2S_RESULT SunxiI2sRenderPrepare(SUNXI_I2S_RENDER *render, uint64_t ownerEpoch,
    const SUNXI_I2S_PROFILE *profile, const SUNXI_I2S_PCM *pcm,
    const SUNXI_I2S_PACKETS *packets, const SUNXI_I2S_RENDER_PROVIDER *provider)
{
    SUNXI_I2S_CLOCK_PLAN clock;
    SUNXI_I2S_RENDER_LEASE grant = {0};
    if (render->State != SunxiI2sIdle)
        return SunxiI2sBusy;
    if (!ownerEpoch || (render->OwnerEpoch && render->OwnerEpoch != ownerEpoch) ||
        !SunxiI2sValidRenderPcm(pcm) || !SunxiI2sPlanClock(profile, &clock) ||
        !ValidPackets(packets, ownerEpoch))
        return SunxiI2sInvalid;
    if (!provider || provider->Version != SUNXI_I2S_RENDER_PROVIDER_VERSION ||
        !provider->Reserve || !provider->Start || !provider->Drain || !provider->Release)
        return SunxiI2sUnavailable;

    int reserved = provider->Reserve(provider->Context, profile, pcm, &clock, packets, &grant);
    if (!grant.LeaseId)
        return SunxiI2sProviderFailure;
    render->OwnerEpoch = ownerEpoch;
    render->Provider = *provider;
    render->Grant = grant;
    render->Packets = *packets;
    if (!reserved || grant.OwnerEpoch != ownerEpoch || grant.BackingId != packets->BackingId ||
        grant.ActualBclkHz != clock.BitClockHz || !SunxiI2sCanStart(profile, &grant.Ownership)) {
        render->State = SunxiI2sQuarantined;
        (void)SunxiI2sRenderRelease(render);
        return SunxiI2sProviderFailure;
    }
    render->State = SunxiI2sPrepared;
    return SunxiI2sOk;
}

static SUNXI_I2S_RUN CurrentRun(const SUNXI_I2S_RENDER *render)
{
    return (SUNXI_I2S_RUN){render->OwnerEpoch, render->Grant.LeaseId, render->LastRun};
}

SUNXI_I2S_RESULT SunxiI2sRenderRun(SUNXI_I2S_RENDER *render, SUNXI_I2S_RUN *active)
{
    *active = (SUNXI_I2S_RUN){0};
    if (render->State != SunxiI2sPrepared)
        return SunxiI2sBusy;
    if (render->LastRun == UINT64_MAX)
        return SunxiI2sEpochExhausted;
    ++render->LastRun;
    SUNXI_I2S_RUN run = CurrentRun(render);
    render->State = SunxiI2sDraining;
    if (!render->Provider.Start(render->Provider.Context, run)) {
        (void)SunxiI2sRenderPause(render);
        return SunxiI2sProviderFailure;
    }
    render->State = SunxiI2sRunning;
    *active = run;
    return SunxiI2sOk;
}

SUNXI_I2S_RESULT SunxiI2sRenderPause(SUNXI_I2S_RENDER *render)
{
    if (render->State == SunxiI2sPrepared)
        return SunxiI2sOk;
    if (render->State != SunxiI2sRunning && render->State != SunxiI2sDraining)
        return SunxiI2sBusy;
    render->State = SunxiI2sDraining;
    if (!render->Provider.Drain(render->Provider.Context, CurrentRun(render)))
        return SunxiI2sProviderFailure;
    render->State = SunxiI2sPrepared;
    return SunxiI2sOk;
}

SUNXI_I2S_RESULT SunxiI2sRenderRelease(SUNXI_I2S_RENDER *render)
{
    if (render->State == SunxiI2sIdle)
        return SunxiI2sOk;
    if (render->State == SunxiI2sRunning || render->State == SunxiI2sDraining) {
        SUNXI_I2S_RESULT result = SunxiI2sRenderPause(render);
        if (result != SunxiI2sOk)
            return result;
    }
    if (!render->Provider.Release(render->Provider.Context, &render->Grant)) {
        render->State = SunxiI2sQuarantined;
        return SunxiI2sProviderFailure;
    }
    memset(&render->Provider, 0, sizeof(render->Provider));
    memset(&render->Grant, 0, sizeof(render->Grant));
    memset(&render->Packets, 0, sizeof(render->Packets));
    render->State = SunxiI2sIdle;
    return SunxiI2sOk;
}

int SunxiI2sRenderCurrent(const SUNXI_I2S_RENDER *render, SUNXI_I2S_RUN run)
{
    return render->State == SunxiI2sRunning &&
        run.OwnerEpoch == render->OwnerEpoch && run.LeaseId == render->Grant.LeaseId &&
        run.Run && run.Run == render->LastRun;
}

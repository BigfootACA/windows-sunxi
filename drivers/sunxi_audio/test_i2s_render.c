/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_render.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    uint32_t Reserves, Starts, Drains, Releases;
    int Owned, Live, BadGrant, FailReserve, FailStart, FailDrain, FailRelease;
    SUNXI_I2S_RUN Run;
} MOCK_I2S;

static const SUNXI_I2S_PROFILE Link = {48000, 2, 2, 32, 24576000};
static const SUNXI_I2S_PCM Pcm = {1, 48000, 2, 3, 32, 24, 8, 384000};
static const SUNXI_I2S_PACKETS Packets = {7, 21, 4096, 256, 2, 1920};

static int Reserve(void *context, const SUNXI_I2S_PROFILE *profile,
    const SUNXI_I2S_PCM *pcm, const SUNXI_I2S_CLOCK_PLAN *clock,
    const SUNXI_I2S_PACKETS *packets, SUNXI_I2S_RENDER_LEASE *grant)
{
    MOCK_I2S *mock = context;
    assert(!mock->Owned && !mock->Live);
    assert(profile->Slots == 2 && profile->SlotBits == 32 && pcm->ValidBits == 24);
    assert(clock->BitClockHz == 3072000 && clock->IntegerInputToBclkRatio == 8);
    assert(packets->BackingId == 21 && packets->OwnerEpoch == 7);
    ++mock->Reserves;
    mock->Owned = 1;
    *grant = (SUNXI_I2S_RENDER_LEASE){packets->OwnerEpoch, 72, packets->BackingId,
        clock->BitClockHz, {1, 1, 1, 1, 1}};
    if (mock->BadGrant)
        grant->Ownership.DmaBound = 0;
    return !mock->FailReserve;
}

static int Start(void *context, SUNXI_I2S_RUN run)
{
    MOCK_I2S *mock = context;
    assert(mock->Owned && !mock->Live && run.LeaseId == 72 && run.OwnerEpoch == 7);
    assert(run.Run > mock->Run.Run);
    mock->Run = run;
    ++mock->Starts;
    mock->Live = 1;  // A failed Start can still have started DMA.
    return !mock->FailStart;
}

static int Drain(void *context, SUNXI_I2S_RUN run)
{
    MOCK_I2S *mock = context;
    assert(mock->Owned && mock->Live && run.Run == mock->Run.Run);
    ++mock->Drains;
    if (mock->FailDrain)
        return 0;
    mock->Live = 0;
    return 1;
}

static int Release(void *context, const SUNXI_I2S_RENDER_LEASE *grant)
{
    MOCK_I2S *mock = context;
    assert(mock->Owned && !mock->Live && grant->LeaseId == 72);
    ++mock->Releases;
    if (mock->FailRelease)
        return 0;
    mock->Owned = 0;
    return 1;
}

static SUNXI_I2S_RENDER_PROVIDER Provider(MOCK_I2S *mock)
{
    return (SUNXI_I2S_RENDER_PROVIDER){SUNXI_I2S_RENDER_PROVIDER_VERSION,
        mock, Reserve, Start, Drain, Release};
}

static void TestAdmission(void)
{
    MOCK_I2S mock = {0};
    SUNXI_I2S_RENDER render = {0};
    SUNXI_I2S_RENDER_PROVIDER provider = Provider(&mock);

    assert(SunxiI2sValidRenderPcm(&Pcm));
    SUNXI_I2S_PCM pcm = Pcm;
    pcm.ValidBits = 16;
    assert(!SunxiI2sValidRenderPcm(&pcm));
    pcm = Pcm;
    pcm.IsPcm = 0;
    assert(!SunxiI2sValidRenderPcm(&pcm));
    pcm = Pcm;
    pcm.AverageBytesPerSecond = 192000;
    assert(!SunxiI2sValidRenderPcm(&pcm));
    pcm = Pcm;
    pcm.ChannelMask = 0;
    assert(!SunxiI2sValidRenderPcm(&pcm));
    SUNXI_I2S_PROFILE link = Link;
    link.InputClockHz = 24000000;
    assert(SunxiI2sRenderPrepare(&render, 7, &link, &Pcm, &Packets, &provider) == SunxiI2sInvalid);
    SUNXI_I2S_PACKETS packets = Packets;
    packets.CapacityBytes--;
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &packets, &provider) == SunxiI2sInvalid);
    packets = Packets;
    packets.OwnerEpoch = 8;
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &packets, &provider) == SunxiI2sInvalid);
    packets = Packets;
    packets.CapacityBytes = UINT64_MAX;
    packets.ByteOffset = UINT64_MAX - 7;
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &packets, &provider) == SunxiI2sInvalid);
    packets = Packets;
    packets.PacketCount = 3;
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &packets, &provider) == SunxiI2sInvalid);
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &Packets, NULL) == SunxiI2sUnavailable);
    assert(!mock.Reserves);

    mock.BadGrant = mock.FailRelease = 1;
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &Packets, &provider) == SunxiI2sProviderFailure);
    assert(render.State == SunxiI2sQuarantined && mock.Owned && mock.Releases == 1 && !mock.Starts);
    SUNXI_I2S_RUN run;
    assert(SunxiI2sRenderRun(&render, &run) == SunxiI2sBusy);
    mock.FailRelease = mock.BadGrant = 0;
    assert(SunxiI2sRenderRelease(&render) == SunxiI2sOk && !mock.Owned && mock.Releases == 2);

    mock.FailReserve = 1;
    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &Packets, &provider) == SunxiI2sProviderFailure);
    assert(render.State == SunxiI2sIdle && !mock.Owned && mock.Releases == 3);
}

static void TestLifetime(void)
{
    MOCK_I2S mock = {0};
    SUNXI_I2S_RENDER render = {0};
    SUNXI_I2S_RENDER_PROVIDER provider = Provider(&mock);
    SUNXI_I2S_RUN run, previous;

    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &Packets, &provider) == SunxiI2sOk);
    assert(SunxiI2sRenderRun(&render, &run) == SunxiI2sOk);
    assert(SunxiI2sRenderCurrent(&render, run));
    assert(SunxiI2sRenderPause(&render) == SunxiI2sOk && !mock.Live && mock.Owned);
    assert(!SunxiI2sRenderCurrent(&render, run));
    assert(SunxiI2sRenderPause(&render) == SunxiI2sOk && mock.Drains == 1);
    previous = run;
    assert(SunxiI2sRenderRun(&render, &run) == SunxiI2sOk && run.Run > previous.Run);
    assert(!SunxiI2sRenderCurrent(&render, previous));
    mock.FailDrain = 1;
    assert(SunxiI2sRenderRelease(&render) == SunxiI2sProviderFailure);
    assert(render.State == SunxiI2sDraining && mock.Live && mock.Owned && !mock.Releases);
    assert(render.Packets.BackingId == Packets.BackingId);
    assert(!SunxiI2sRenderCurrent(&render, run));
    assert(SunxiI2sRenderRun(&render, &run) == SunxiI2sBusy);
    mock.FailDrain = 0;
    assert(SunxiI2sRenderRelease(&render) == SunxiI2sOk && !mock.Live && !mock.Owned);
    assert(SunxiI2sRenderRelease(&render) == SunxiI2sOk && mock.Releases == 1);

    assert(SunxiI2sRenderPrepare(&render, 7, &Link, &Pcm, &Packets, &provider) == SunxiI2sOk);
    mock.FailStart = mock.FailDrain = 1;
    assert(SunxiI2sRenderRun(&render, &run) == SunxiI2sProviderFailure && !run.Run);
    assert(render.State == SunxiI2sDraining && mock.Live && mock.Owned);
    mock.FailDrain = 0;
    assert(SunxiI2sRenderRelease(&render) == SunxiI2sOk && mock.Releases == 2 && !mock.Owned);
}

int main(void)
{
    TestAdmission();
    TestLifetime();
    puts("PASS: I2S exact PCM/packet geometry, provider attestation, run epochs and fenced release");
}

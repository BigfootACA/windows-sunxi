/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "i2s_stream.h"

#define SUNXI_I2S_PCM_CONTAINER_BITS 32u
#define SUNXI_I2S_PCM_VALID_BITS 24u
#define SUNXI_I2S_PCM_STEREO_MASK 3u
#define SUNXI_I2S_PCM_FRAME_BYTES 8u
#define SUNXI_I2S_PCM_AVERAGE_BYTES (SUNXI_I2S_TARGET_RATE_HZ * SUNXI_I2S_PCM_FRAME_BYTES)
#define SUNXI_I2S_MAX_RING_BYTES (SUNXI_I2S_PCM_AVERAGE_BYTES)
#define SUNXI_I2S_RENDER_PROVIDER_VERSION 1u

typedef enum {
    SunxiI2sOk, SunxiI2sInvalid, SunxiI2sUnavailable, SunxiI2sBusy,
    SunxiI2sProviderFailure, SunxiI2sEpochExhausted
} SUNXI_I2S_RESULT;
typedef enum {
    SunxiI2sIdle, SunxiI2sPrepared, SunxiI2sRunning,
    SunxiI2sDraining, SunxiI2sQuarantined
} SUNXI_I2S_RENDER_STATE;

typedef struct {
    uint32_t IsPcm;
    uint32_t SampleRateHz, Channels, ChannelMask, ContainerBits, ValidBits;
    uint32_t FrameBytes, AverageBytesPerSecond;
} SUNXI_I2S_PCM;

typedef struct {
    uint64_t OwnerEpoch, BackingId, CapacityBytes, ByteOffset;
    uint32_t PacketCount, BytesPerPacket;
} SUNXI_I2S_PACKETS;

typedef struct {
    uint64_t OwnerEpoch, LeaseId, BackingId;
    uint32_t ActualBclkHz;
    SUNXI_I2S_STREAM_OWNERSHIP Ownership;
} SUNXI_I2S_RENDER_LEASE;

typedef struct {
    uint64_t OwnerEpoch, LeaseId, Run;
} SUNXI_I2S_RUN;

typedef struct {
    uint32_t Version;
    void *Context;
    // Reserve authenticates the confirmed DAI, codec, clock, PCM mode and
    // isolated packet binding. It never starts DMA. Any granted references
    // are reported in LeaseId even if later setup fails.
    int (*Reserve)(void *Context, const SUNXI_I2S_PROFILE *Profile, const SUNXI_I2S_PCM *Pcm,
        const SUNXI_I2S_CLOCK_PLAN *Clock, const SUNXI_I2S_PACKETS *Packets,
        SUNXI_I2S_RENDER_LEASE *Grant);
    int (*Start)(void *Context, SUNXI_I2S_RUN Run);
    // A successful Drain certifies no DMA or provider callbacks from Run can
    // reach the buffer or stream. A failed Start still requires Drain.
    int (*Drain)(void *Context, SUNXI_I2S_RUN Run);
    int (*Release)(void *Context, const SUNXI_I2S_RENDER_LEASE *Grant);
} SUNXI_I2S_RENDER_PROVIDER;

typedef struct {
    uint64_t OwnerEpoch, LastRun;
    SUNXI_I2S_RENDER_STATE State;
    SUNXI_I2S_RENDER_PROVIDER Provider;
    SUNXI_I2S_RENDER_LEASE Grant;
    SUNXI_I2S_PACKETS Packets;
} SUNXI_I2S_RENDER;

// A trusted PASSIVE_LEVEL transport serializes these calls and holds the
// exact provider reference. The buffer token conveys no physical address.
// Keep buffers/stream/provider alive until Release succeeds. State starts at zero.
int SunxiI2sValidRenderPcm(const SUNXI_I2S_PCM *pcm);
SUNXI_I2S_RESULT SunxiI2sRenderPrepare(SUNXI_I2S_RENDER *render, uint64_t ownerEpoch,
    const SUNXI_I2S_PROFILE *profile, const SUNXI_I2S_PCM *pcm,
    const SUNXI_I2S_PACKETS *packets, const SUNXI_I2S_RENDER_PROVIDER *provider);
SUNXI_I2S_RESULT SunxiI2sRenderRun(SUNXI_I2S_RENDER *render, SUNXI_I2S_RUN *active);
SUNXI_I2S_RESULT SunxiI2sRenderPause(SUNXI_I2S_RENDER *render);
SUNXI_I2S_RESULT SunxiI2sRenderRelease(SUNXI_I2S_RENDER *render);
int SunxiI2sRenderCurrent(const SUNXI_I2S_RENDER *render, SUNXI_I2S_RUN run);

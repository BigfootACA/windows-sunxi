/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_I2S_STREAM_H
#define SUNXI_I2S_STREAM_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#define UINT32_MAX ((uint32_t)~(uint32_t)0)
#define UINT64_MAX ((uint64_t)~(uint64_t)0)
#else
#include <stdint.h>
#endif

#define SUNXI_I2S_TARGET_RATE_HZ 48000u
#define SUNXI_I2S_TARGET_CHANNELS 2u
#define SUNXI_I2S_TARGET_SLOTS 2u
#define SUNXI_I2S_TARGET_SLOT_BITS 32u
#define SUNXI_I2S_TARGET_BCLK_HZ (SUNXI_I2S_TARGET_RATE_HZ * SUNXI_I2S_TARGET_SLOTS * SUNXI_I2S_TARGET_SLOT_BITS)

typedef struct {
    uint32_t SampleRateHz;
    uint32_t Channels;
    uint32_t Slots;
    uint32_t SlotBits;
    uint32_t InputClockHz;
} SUNXI_I2S_PROFILE;

/* Pure arithmetic ratio; not an I2S register encoding or capability claim. */
typedef struct {
    uint32_t IntegerInputToBclkRatio;
    uint32_t BitClockHz;
} SUNXI_I2S_CLOCK_PLAN;

typedef struct {
    uint32_t ClockReserved;
    uint32_t CodecReady;
    uint32_t DmaBound;
    uint32_t DmaBufferOwned;
    uint32_t FormatValid;
} SUNXI_I2S_STREAM_OWNERSHIP;

int SunxiI2sPlanClock(const SUNXI_I2S_PROFILE *profile, SUNXI_I2S_CLOCK_PLAN *plan);
int SunxiI2sCanStart(const SUNXI_I2S_PROFILE *profile,
    const SUNXI_I2S_STREAM_OWNERSHIP *ownership);

#endif

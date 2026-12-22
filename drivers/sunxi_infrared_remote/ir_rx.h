/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_IR_RX_H
#define SUNXI_IR_RX_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef UINT32_MAX
#define UINT32_MAX 0xFFFFFFFFu
#endif
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
#else
#include <stdint.h>
#endif
#define SUNXI_IR_RX_FIFO_MAX 64u
#define SUNXI_IR_RX_CAPTURE_MAX 256u
#define SUNXI_IR_RX_RUN_MAX SUNXI_IR_RX_CAPTURE_MAX

typedef enum {
    SunxiIrRxPartial = 0,
    SunxiIrRxFrameReady,
    SunxiIrRxEmpty,
    SunxiIrRxOverrun,
    SunxiIrRxInvalid
} SUNXI_IR_RX_RESULT;

typedef struct {
    uint32_t SampleClockHz;
    uint32_t SampleDivider;
    uint32_t FifoCapacityBytes;
    uint32_t CaptureLimitBytes;
    uint32_t MinimumRunMicroseconds;
    uint32_t MaximumRunMicroseconds;
} SUNXI_IR_RX_PROFILE;

typedef struct {
    uint32_t Level;
    uint64_t Ticks;
} SUNXI_IR_RX_RUN;

typedef struct {
    uint32_t Count;
    uint32_t FrameReady;
    uint32_t NeedsResync;
    uint32_t CapturedBytes;
    SUNXI_IR_RX_RUN Runs[SUNXI_IR_RX_RUN_MAX];
} SUNXI_IR_RX_STATE;

typedef struct {
    const uint8_t *Data;
    uint32_t Count;
    uint32_t PacketEnd;
    uint32_t Overflow;
} SUNXI_IR_RX_FIFO_SNAPSHOT;

SUNXI_IR_RX_RESULT SunxiIrRxValidateProfile(const SUNXI_IR_RX_PROFILE *profile);
void SunxiIrRxReset(SUNXI_IR_RX_STATE *state);
SUNXI_IR_RX_RESULT SunxiIrRxPush(
    const SUNXI_IR_RX_PROFILE *profile,
    SUNXI_IR_RX_STATE *state,
    const SUNXI_IR_RX_FIFO_SNAPSHOT *snapshot);

#endif

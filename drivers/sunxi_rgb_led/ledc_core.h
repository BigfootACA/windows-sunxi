/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef SIZE_T size_t;
#ifndef UINT32_MAX
#define UINT32_MAX 0xFFFFFFFFu
#endif
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
#ifndef UINT64_C
#define UINT64_C(x) (x##ULL)
#endif
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define LEDC_MAX_PIXELS 1024u
#define LEDC_FIFO_WORDS 32u

typedef enum {
    LedcOk, LedcInvalid, LedcNoTiming, LedcOverflow,
    LedcBusy, LedcClosed, LedcNotFound, LedcPending
} LEDC_RESULT;
typedef enum { LedcRgb, LedcRbg, LedcGrb, LedcGbr, LedcBrg, LedcBgr } LEDC_ORDER;
typedef struct { uint8_t Red, Green, Blue; } LEDC_PIXEL;
typedef struct { uint32_t Minimum, Nominal, Maximum; } LEDC_RANGE;

typedef struct {
    uint32_t PixelCount;
    LEDC_ORDER Order;
    LEDC_RANGE ClockHz;
    LEDC_RANGE ZeroHighNs, ZeroLowNs, OneHighNs, OneLowNs;
    LEDC_RANGE ZeroCellNs, OneCellNs, ResetNs;
    uint64_t HostGuardNs;
} LEDC_PROFILE;

typedef struct {
    uint32_t PixelCount;
    LEDC_ORDER Order;
    uint32_t ZeroHighTicks, ZeroLowTicks, OneHighTicks, OneLowTicks, ResetTicks;
    uint32_t StorageBytes;
    uint64_t WireNs, DeadlineNs;
} LEDC_FRAME_PLAN;

typedef enum { LedcCpuFrame, LedcDmaRetainedFrame } LEDC_STORAGE;
typedef struct {
    uint64_t OwnerEpoch;
    uint64_t BackingId;
    uint64_t CapacityBytes;
    uint64_t OffsetBytes;
    LEDC_STORAGE Storage;
} LEDC_BUFFER_VIEW;

typedef struct { uint64_t Epoch, Ticket; } LEDC_COOKIE;
typedef struct {
    LEDC_COOKIE Cookie;
    LEDC_FRAME_PLAN Plan;
    LEDC_BUFFER_VIEW Buffer;
} LEDC_WORK;

typedef enum { LedcIdle, LedcQueued, LedcSubmitted, LedcCancelling } LEDC_QUEUE_STATE;
// Drained means the engine and DMA can no longer touch the frame, and the
// output has stayed idle through its required latch interval. Latched also
// requires verified successful frame transmission.
typedef enum { LedcNoProof, LedcTransportDrained, LedcFrameLatched } LEDC_PROOF;
typedef enum { LedcFinished, LedcCancelled, LedcFailed } LEDC_TERMINATION;
typedef struct {
    LEDC_COOKIE Cookie;
    uint64_t BackingId;
    LEDC_TERMINATION Termination;
} LEDC_COMPLETE;

typedef struct {
    uint64_t Epoch, LastTicket;
    int Closed;
    LEDC_QUEUE_STATE State;
    LEDC_FRAME_PLAN Plan;
    LEDC_BUFFER_VIEW Buffer;
} LEDC_QUEUE;

// Firmware/board validation is external. The owner supplies the approved
// profile and serialized calls, with no user authority over clocks or DMA.
LEDC_RESULT LedcBuildPlan(const LEDC_PROFILE *profile, LEDC_FRAME_PLAN *plan);
LEDC_RESULT LedcPreviewWire(LEDC_PIXEL pixel, LEDC_ORDER order, uint8_t bytes[3]);
LEDC_RESULT LedcEncodeFrame(const LEDC_FRAME_PLAN *plan, const LEDC_PIXEL *pixels,
    size_t count, uint32_t *words, size_t wordCapacity);
LEDC_RESULT LedcValidateView(const LEDC_FRAME_PLAN *plan, uint64_t epoch,
    const LEDC_BUFFER_VIEW *buffer);

// Initialize zeroed storage once or a fully drained, closed prior queue.
// Use a new never-reused owner epoch. The transport retains each immutable
// buffer until its terminal result.
// LedcDmaRetainedFrame is only for an already verified, isolated mapping held
// by that owner. An opaque backing ID never represents a device address.
LEDC_RESULT LedcInitQueue(LEDC_QUEUE *queue, uint64_t epoch, const LEDC_PROFILE *profile);
LEDC_RESULT LedcEnqueue(LEDC_QUEUE *queue, const LEDC_BUFFER_VIEW *buffer, LEDC_COOKIE *cookie);
LEDC_RESULT LedcBegin(LEDC_QUEUE *queue, LEDC_COOKIE cookie, LEDC_WORK *work);
LEDC_RESULT LedcCancel(LEDC_QUEUE *queue, LEDC_COOKIE cookie, LEDC_COMPLETE *complete);
LEDC_RESULT LedcClose(LEDC_QUEUE *queue, LEDC_COMPLETE *complete);
LEDC_RESULT LedcRetire(LEDC_QUEUE *queue, LEDC_COOKIE cookie, LEDC_PROOF proof,
    LEDC_COMPLETE *complete);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_DMIC_FORMAT_H
#define SUNXI_DMIC_FORMAT_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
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

typedef enum {
    SunxiDmicValid = 0,
    SunxiDmicInvalidArgument,
    SunxiDmicUnsupportedFormat,
    SunxiDmicClockMismatch,
    SunxiDmicInvalidMapping,
    SunxiDmicMisalignedPeriod,
    SunxiDmicOverflow,
    SunxiDmicInvalidOwnership
} SUNXI_DMIC_RESULT;

typedef struct {
    uint32_t SampleRate;
    uint32_t ValidBits;
    uint32_t ChannelCount;
    uint32_t ConnectedMask;
    uint32_t ClockHz;
    uint32_t Channels[8];
} SUNXI_DMIC_FORMAT_REQUEST;

typedef struct {
    uint32_t RateField;
    uint32_t HighOversample;
    uint32_t ChannelField;
    uint32_t ChannelMap;
    uint32_t EnabledMask;
    uint32_t ContainerBytes;
    uint32_t BlockAlign;
    uint32_t BytesPerSecond;
} SUNXI_DMIC_FORMAT;

typedef struct {
    uint32_t PeriodBytes;
    uint32_t BufferBytes;
    uint32_t PeriodFrames;
    uint32_t BufferPeriods;
} SUNXI_DMIC_BUFFER_PLAN;

typedef enum {
    SunxiDmicOwnerCpu = 0,
    SunxiDmicOwnerDevice,
    SunxiDmicOwnerQuarantine
} SUNXI_DMIC_BUFFER_OWNER;

typedef enum {
    SunxiDmicSubmit = 0,
    SunxiDmicComplete,
    SunxiDmicOverrun,
    SunxiDmicStop
} SUNXI_DMIC_BUFFER_EVENT;

SUNXI_DMIC_RESULT SunxiDmicValidateFormat(
    const SUNXI_DMIC_FORMAT_REQUEST *request, SUNXI_DMIC_FORMAT *format);
SUNXI_DMIC_RESULT SunxiDmicValidateBuffer(
    const SUNXI_DMIC_FORMAT *format, uint32_t periodBytes,
    uint32_t bufferBytes, SUNXI_DMIC_BUFFER_PLAN *plan);
SUNXI_DMIC_RESULT SunxiDmicTransitionBuffer(
    SUNXI_DMIC_BUFFER_OWNER owner, SUNXI_DMIC_BUFFER_EVENT event,
    uint32_t mapped, uint32_t deviceSynchronized,
    uint32_t cpuSynchronized, uint32_t engineQuiesced,
    SUNXI_DMIC_BUFFER_OWNER *nextOwner);

#endif

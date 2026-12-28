/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_AXP_BATTERY_STATE_H
#define SUNXI_AXP_BATTERY_STATE_H
#include "telemetry.h"

/* Must match Windows batclass.h BATTERY_* power-state flags (checked in driver.c). */
#define SUNXI_BATTERY_WIN_POWER_ON_LINE 0x00000001u
#define SUNXI_BATTERY_WIN_DISCHARGING   0x00000002u
#define SUNXI_BATTERY_WIN_CHARGING      0x00000004u
#define SUNXI_BATTERY_WIN_CRITICAL      0x00000008u

typedef enum {
    SunxiBatteryStatusOk = 0,
    SunxiBatteryStatusUnknown,
    SunxiBatteryStatusNotReady,
    SunxiBatteryStatusNoSuchDevice,
    SunxiBatteryStatusProtocolError,
    SunxiBatteryStatusOverflow,
    SunxiBatteryStatusProviderError
} SUNXI_BATTERY_STATUS;

typedef struct {
    uint64_t LastSample;
    uint64_t Generation;
    uint32_t Tag;
    uint32_t LastTag;
    uint8_t PoweredOn;
} SUNXI_BATTERY_STATE;

typedef struct {
    uint32_t PowerState;
    uint32_t Capacity;
    uint32_t Voltage;
    int32_t Rate;
} SUNXI_BATTERY_QUERY_STATUS_OUT;

/* Returns >= 0 on success (NTSTATUS convention), < 0 on provider/transport failure. */
typedef int32_t (*SUNXI_BATTERY_READ_FN)(
    void *context,
    SUNXI_BATTERY_TELEMETRY *sample);

void SunxiBatteryStateInit(SUNXI_BATTERY_STATE *state);
void SunxiBatteryStateReset(SUNXI_BATTERY_STATE *state);
void SunxiBatteryStateSetPower(SUNXI_BATTERY_STATE *state, uint8_t poweredOn);

SUNXI_BATTERY_STATUS SunxiBatteryStateProcessSample(
    SUNXI_BATTERY_STATE *state,
    const SUNXI_BATTERY_TELEMETRY *sample,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_REPORT *report,
    uint8_t *onLine);

SUNXI_BATTERY_STATUS SunxiBatteryStateQueryTag(
    SUNXI_BATTERY_STATE *state,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    uint32_t *tag,
    int32_t *providerStatus);

SUNXI_BATTERY_STATUS SunxiBatteryStateQueryStatus(
    SUNXI_BATTERY_STATE *state,
    uint32_t tag,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_QUERY_STATUS_OUT *out,
    int32_t *providerStatus);

SUNXI_BATTERY_STATUS SunxiBatteryStateQuerySampleForTag(
    SUNXI_BATTERY_STATE *state,
    uint32_t tag,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_REPORT *report,
    int32_t *providerStatus);

SUNXI_BATTERY_STATUS SunxiBatteryStateValidateTag(
    const SUNXI_BATTERY_STATE *state,
    uint32_t tag);

SUNXI_BATTERY_STATUS SunxiBatteryStateMergePackInfo(
    uint32_t rawCapabilities,
    uint32_t allowedCapabilities,
    uint32_t relativeCapabilityBit,
    uint32_t reportFullMwh,
    uint32_t *capabilities,
    uint32_t *fullChargedCapacity);

#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "battery_state.h"
#include <stddef.h>
#include <string.h>

void SunxiBatteryStateInit(SUNXI_BATTERY_STATE *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));
    state->PoweredOn = 1u;
}

void SunxiBatteryStateReset(SUNXI_BATTERY_STATE *state)
{
    if (!state) return;
    /* Preserve LastTag so battery tags stay strictly monotonic across restarts. */
    state->LastSample = 0;
    state->Generation = 0;
    state->Tag = 0;
}

void SunxiBatteryStateSetPower(SUNXI_BATTERY_STATE *state, uint8_t poweredOn)
{
    if (!state) return;
    state->PoweredOn = poweredOn ? 1u : 0u;
}

SUNXI_BATTERY_STATUS SunxiBatteryStateProcessSample(
    SUNXI_BATTERY_STATE *state,
    const SUNXI_BATTERY_TELEMETRY *sample,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_REPORT *report,
    uint8_t *onLine)
{
    SUNXI_BATTERY_SAMPLE_RESULT result;
    uint64_t generation;

    if (!state || !sample || !report || !onLine)
        return SunxiBatteryStatusProtocolError;
    *onLine = 0;

    generation = sample->PackGeneration;
    result = SunxiBatteryValidateAndConvert(
        sample, generation, now100ns, maxAge100ns, report);
    switch (result) {
    case SunxiBatterySampleInvalid:
        return SunxiBatteryStatusProtocolError;
    case SunxiBatterySampleUnknown:
        return SunxiBatteryStatusUnknown;
    case SunxiBatterySampleStale:
        return SunxiBatteryStatusNotReady;
    case SunxiBatterySampleAbsent:
        if (!sample->SampleTime100ns || sample->SampleTime100ns > now100ns ||
            sample->SampleTime100ns < state->LastSample ||
            now100ns - sample->SampleTime100ns > maxAge100ns)
            return SunxiBatteryStatusNotReady;
        state->LastSample = sample->SampleTime100ns;
        state->Tag = 0;
        return SunxiBatteryStatusNoSuchDevice;
    case SunxiBatterySampleOk:
        break;
    default:
        return SunxiBatteryStatusProtocolError;
    }

    if (sample->SampleTime100ns < state->LastSample)
        return SunxiBatteryStatusNotReady;
    if (generation < state->Generation ||
        (!state->Tag && generation == state->Generation))
        return SunxiBatteryStatusNotReady;
    if (generation != state->Generation) {
        if (state->LastTag == UINT32_MAX) {
            state->Tag = 0;
            return SunxiBatteryStatusOverflow;
        }
        state->Generation = generation;
        state->Tag = ++state->LastTag;
    }
    state->LastSample = sample->SampleTime100ns;
    *onLine = (uint8_t)(((sample->Valid & SUNXI_BATTERY_VALID_INPUT) != 0 &&
        sample->InputPresent == 1u) ? 1u : 0u);
    return SunxiBatteryStatusOk;
}

static SUNXI_BATTERY_STATUS ReadAndProcess(
    SUNXI_BATTERY_STATE *state,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_REPORT *report,
    uint8_t *onLine,
    int32_t *providerStatus)
{
    SUNXI_BATTERY_TELEMETRY sample;
    int32_t status;

    if (providerStatus)
        *providerStatus = 0;
    if (!state || !readFn || !report || !onLine)
        return SunxiBatteryStatusProtocolError;
    if (!state->PoweredOn)
        return SunxiBatteryStatusNotReady;

    memset(&sample, 0, sizeof(sample));
    status = readFn(readContext, &sample);
    if (status < 0) {
        if (providerStatus)
            *providerStatus = status;
        return SunxiBatteryStatusProviderError;
    }
    return SunxiBatteryStateProcessSample(
        state, &sample, now100ns, maxAge100ns, report, onLine);
}

SUNXI_BATTERY_STATUS SunxiBatteryStateQueryTag(
    SUNXI_BATTERY_STATE *state,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    uint32_t *tag,
    int32_t *providerStatus)
{
    SUNXI_BATTERY_REPORT report;
    uint8_t onLine = 0;
    SUNXI_BATTERY_STATUS result;

    if (!tag)
        return SunxiBatteryStatusProtocolError;
    *tag = 0;
    result = ReadAndProcess(state, readFn, readContext, now100ns, maxAge100ns,
        &report, &onLine, providerStatus);
    if (result == SunxiBatteryStatusOk) {
        *tag = state->Tag;
        return SunxiBatteryStatusOk;
    }
    /* Per BCLASS_QUERY_TAG contract, unknown presence without an active pack
       reports no-such-device so battc can wait for insertion. */
    if (result == SunxiBatteryStatusUnknown && !state->Tag)
        return SunxiBatteryStatusNoSuchDevice;
    return result;
}

SUNXI_BATTERY_STATUS SunxiBatteryStateQueryStatus(
    SUNXI_BATTERY_STATE *state,
    uint32_t tag,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_QUERY_STATUS_OUT *out,
    int32_t *providerStatus)
{
    SUNXI_BATTERY_REPORT report;
    uint8_t onLine = 0;
    SUNXI_BATTERY_STATUS result;
    uint32_t powerState;

    if (providerStatus)
        *providerStatus = 0;
    if (!out)
        return SunxiBatteryStatusProtocolError;
    if (!tag)
        return SunxiBatteryStatusNoSuchDevice;
    result = ReadAndProcess(state, readFn, readContext, now100ns, maxAge100ns,
        &report, &onLine, providerStatus);
    if (result != SunxiBatteryStatusOk)
        return result;
    if (tag != state->Tag)
        return SunxiBatteryStatusNoSuchDevice;

    powerState = onLine ? SUNXI_BATTERY_WIN_POWER_ON_LINE : 0u;
    if (report.PowerState & SUNXI_BATTERY_POWER_CHARGING)
        powerState |= SUNXI_BATTERY_WIN_CHARGING;
    if (report.PowerState & SUNXI_BATTERY_POWER_DISCHARGING)
        powerState |= SUNXI_BATTERY_WIN_DISCHARGING;
    if (report.PowerState & SUNXI_BATTERY_POWER_CRITICAL)
        powerState |= SUNXI_BATTERY_WIN_CRITICAL;

    out->PowerState = powerState;
    out->Capacity = report.RemainingMilliwattHours;
    out->Voltage = report.VoltageMillivolts;
    out->Rate = report.RateMilliwatts;
    return SunxiBatteryStatusOk;
}

SUNXI_BATTERY_STATUS SunxiBatteryStateQuerySampleForTag(
    SUNXI_BATTERY_STATE *state,
    uint32_t tag,
    SUNXI_BATTERY_READ_FN readFn,
    void *readContext,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_REPORT *report,
    int32_t *providerStatus)
{
    uint8_t onLine = 0;
    SUNXI_BATTERY_STATUS result;

    if (providerStatus)
        *providerStatus = 0;
    if (!tag)
        return SunxiBatteryStatusNoSuchDevice;
    result = ReadAndProcess(state, readFn, readContext, now100ns, maxAge100ns,
        report, &onLine, providerStatus);
    if (result != SunxiBatteryStatusOk)
        return result;
    if (tag != state->Tag)
        return SunxiBatteryStatusNoSuchDevice;
    return SunxiBatteryStatusOk;
}

SUNXI_BATTERY_STATUS SunxiBatteryStateValidateTag(
    const SUNXI_BATTERY_STATE *state,
    uint32_t tag)
{
    if (!state)
        return SunxiBatteryStatusProtocolError;
    if (!tag)
        return SunxiBatteryStatusNoSuchDevice;
    if (!state->PoweredOn)
        return SunxiBatteryStatusNotReady;
    if (tag != state->Tag)
        return SunxiBatteryStatusNoSuchDevice;
    return SunxiBatteryStatusOk;
}

SUNXI_BATTERY_STATUS SunxiBatteryStateMergePackInfo(
    uint32_t rawCapabilities,
    uint32_t allowedCapabilities,
    uint32_t relativeCapabilityBit,
    uint32_t reportFullMwh,
    uint32_t *capabilities,
    uint32_t *fullChargedCapacity)
{
    if (!capabilities || !fullChargedCapacity)
        return SunxiBatteryStatusProtocolError;
    if ((rawCapabilities & relativeCapabilityBit) != 0u)
        return SunxiBatteryStatusProtocolError;
    *capabilities = rawCapabilities & allowedCapabilities;
    if (reportFullMwh != SUNXI_BATTERY_UNKNOWN_U32)
        *fullChargedCapacity = reportFullMwh;
    return SunxiBatteryStatusOk;
}

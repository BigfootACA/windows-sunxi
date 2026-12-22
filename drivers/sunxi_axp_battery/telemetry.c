/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "telemetry.h"
#include <stddef.h>
#include <string.h>

static void UnknownReport(SUNXI_BATTERY_REPORT *report)
{
    memset(report, 0, sizeof(*report));
    report->VoltageMillivolts = SUNXI_BATTERY_UNKNOWN_U32;
    report->RemainingMilliwattHours = SUNXI_BATTERY_UNKNOWN_U32;
    report->FullChargedMilliwattHours = SUNXI_BATTERY_UNKNOWN_U32;
    report->RateMilliwatts = SUNXI_BATTERY_UNKNOWN_I32;
}

uint64_t SunxiBatteryObservePresence(SUNXI_BATTERY_PACK_TRACKER *tracker,
    SUNXI_BATTERY_PRESENCE presence)
{
    if (!tracker) return 0;
    if (presence == SunxiBatteryPresenceUnknown) return tracker->Generation;
    if (presence != SunxiBatteryPresenceAbsent &&
        presence != SunxiBatteryPresencePresent) return tracker->Generation;
    if (presence == SunxiBatteryPresenceAbsent) {
        tracker->LastPresence = SunxiBatteryPresenceAbsent;
        return tracker->Generation;
    }
    if (!tracker->HasGeneration ||
        tracker->LastPresence == SunxiBatteryPresenceAbsent) {
        if (tracker->Generation == UINT64_MAX) return 0;
        ++tracker->Generation;
        tracker->HasGeneration = 1;
    }
    tracker->LastPresence = SunxiBatteryPresencePresent;
    return tracker->Generation;
}

SUNXI_BATTERY_SAMPLE_RESULT SunxiBatteryValidateAndConvert(
    const SUNXI_BATTERY_TELEMETRY *s, uint64_t expectedGeneration,
    uint64_t now100ns, uint64_t maxAge100ns, SUNXI_BATTERY_REPORT *r)
{
    const uint32_t known = SUNXI_BATTERY_VALID_VOLTAGE_UV |
        SUNXI_BATTERY_VALID_REMAINING_UWH | SUNXI_BATTERY_VALID_FULL_UWH |
        SUNXI_BATTERY_VALID_RATE_UW | SUNXI_BATTERY_VALID_INPUT |
        SUNXI_BATTERY_VALID_SOC_PERMILLE;
    if (!r) return SunxiBatterySampleInvalid;
    UnknownReport(r);
    if (!s || s->Version != SUNXI_BATTERY_TELEMETRY_VERSION ||
        s->Size < sizeof(*s) || (s->Valid & ~known) ||
        s->Presence > SunxiBatteryPresencePresent)
        return SunxiBatterySampleInvalid;
    if (s->Presence == SunxiBatteryPresenceUnknown)
        return SunxiBatterySampleUnknown;
    if (s->Presence == SunxiBatteryPresenceAbsent)
        return SunxiBatterySampleAbsent;
    if (!s->PackGeneration || !expectedGeneration ||
        s->PackGeneration != expectedGeneration)
        return SunxiBatterySampleStale;
    if (!s->SampleTime100ns || now100ns < s->SampleTime100ns ||
        now100ns - s->SampleTime100ns > maxAge100ns)
        return SunxiBatterySampleStale;
    if ((s->Valid & SUNXI_BATTERY_VALID_VOLTAGE_UV) &&
        (!s->VoltageMicrovolts ||
         s->VoltageMicrovolts > UINT32_MAX - 500u))
        return SunxiBatterySampleInvalid;
    if ((s->Valid & SUNXI_BATTERY_VALID_FULL_UWH) &&
        s->FullChargedMicrowattHours > UINT32_MAX - 500u)
        return SunxiBatterySampleInvalid;
    if ((s->Valid & SUNXI_BATTERY_VALID_REMAINING_UWH) &&
        s->RemainingMicrowattHours > UINT32_MAX - 500u)
        return SunxiBatterySampleInvalid;
    if ((s->Valid & SUNXI_BATTERY_VALID_SOC_PERMILLE) &&
        s->StateOfChargePermille > 1000u)
        return SunxiBatterySampleInvalid;
    if ((s->Valid & SUNXI_BATTERY_VALID_INPUT) && s->InputPresent > 1u)
        return SunxiBatterySampleInvalid;
    if ((s->Valid & SUNXI_BATTERY_VALID_VOLTAGE_UV) &&
        (s->Valid & SUNXI_BATTERY_VALID_RATE_UW)) {
        if (s->RateMicrowatts > (int64_t)INT32_MAX * 1000 ||
            s->RateMicrowatts < (int64_t)(INT32_MIN + 1) * 1000)
            return SunxiBatterySampleInvalid;
    }
    r->PackGeneration = s->PackGeneration;
    if (s->Valid & SUNXI_BATTERY_VALID_VOLTAGE_UV)
        r->VoltageMillivolts = (s->VoltageMicrovolts + 500u) / 1000u;
    if (s->Valid & SUNXI_BATTERY_VALID_REMAINING_UWH)
        r->RemainingMilliwattHours = (s->RemainingMicrowattHours + 500u) / 1000u;
    if (s->Valid & SUNXI_BATTERY_VALID_FULL_UWH)
        r->FullChargedMilliwattHours = (s->FullChargedMicrowattHours + 500u) / 1000u;
    if (s->Valid & SUNXI_BATTERY_VALID_RATE_UW) {
        int64_t mw = s->RateMicrowatts / 1000;
        if (mw > INT32_MAX || mw < INT32_MIN + 1)
            return SunxiBatterySampleInvalid;
        r->RateMilliwatts = (int32_t)mw;
        if (mw > 0) r->PowerState |= SUNXI_BATTERY_POWER_CHARGING;
        if (mw < 0) r->PowerState |= SUNXI_BATTERY_POWER_DISCHARGING;
    }
    if ((s->Valid & SUNXI_BATTERY_VALID_INPUT) && !s->InputPresent)
        r->PowerState |= SUNXI_BATTERY_POWER_ON_BATTERY;
    return SunxiBatterySampleOk;
}

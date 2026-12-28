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
    report->StateOfChargePermille = SUNXI_BATTERY_UNKNOWN_U32;
    report->TemperatureDeciKelvin = SUNXI_BATTERY_UNKNOWN_U32;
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
        SUNXI_BATTERY_VALID_SOC_PERMILLE | SUNXI_BATTERY_VALID_TEMPERATURE_DK |
        SUNXI_BATTERY_VALID_CRITICAL;
    if (!r) return SunxiBatterySampleInvalid;
    UnknownReport(r);
    if (!s || s->Version != SUNXI_BATTERY_TELEMETRY_VERSION ||
        s->Size < sizeof(*s) || (s->Valid & ~known))
        return SunxiBatterySampleInvalid;
    if (s->Presence != SunxiBatteryPresenceUnknown &&
        s->Presence != SunxiBatteryPresenceAbsent &&
        s->Presence != SunxiBatteryPresencePresent)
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
        (s->VoltageMicrovolts < 500u ||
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
    if ((s->Valid & SUNXI_BATTERY_VALID_TEMPERATURE_DK) &&
        (s->TemperatureDeciKelvin < SUNXI_BATTERY_TEMP_MIN_DK ||
         s->TemperatureDeciKelvin > SUNXI_BATTERY_TEMP_MAX_DK))
        return SunxiBatterySampleInvalid;
    if ((s->Valid & SUNXI_BATTERY_VALID_CRITICAL) && s->Critical > 1u)
        return SunxiBatterySampleInvalid;
    if (s->Valid & SUNXI_BATTERY_VALID_RATE_UW) {
        if (s->RateMicrowatts > (int64_t)INT32_MAX * 1000 ||
            s->RateMicrowatts < (int64_t)(INT32_MIN + 1) * 1000)
            return SunxiBatterySampleInvalid;
    }

    r->PackGeneration = s->PackGeneration;
    if (s->Valid & SUNXI_BATTERY_VALID_VOLTAGE_UV)
        r->VoltageMillivolts = (s->VoltageMicrovolts + 500u) / 1000u;
    if (s->Valid & SUNXI_BATTERY_VALID_FULL_UWH)
        r->FullChargedMilliwattHours = (s->FullChargedMicrowattHours + 500u) / 1000u;
    if (s->Valid & SUNXI_BATTERY_VALID_SOC_PERMILLE)
        r->StateOfChargePermille = s->StateOfChargePermille;
    if (s->Valid & SUNXI_BATTERY_VALID_REMAINING_UWH) {
        r->RemainingMilliwattHours = (s->RemainingMicrowattHours + 500u) / 1000u;
    } else if ((s->Valid & SUNXI_BATTERY_VALID_FULL_UWH) &&
               (s->Valid & SUNXI_BATTERY_VALID_SOC_PERMILLE)) {
        uint64_t uwh = (uint64_t)s->FullChargedMicrowattHours * s->StateOfChargePermille;
        r->RemainingMilliwattHours = (uint32_t)((uwh + 500000ull) / 1000000ull);
    }
    if (s->Valid & SUNXI_BATTERY_VALID_RATE_UW) {
        int64_t mw = s->RateMicrowatts > 0
            ? (s->RateMicrowatts + 500) / 1000
            : (s->RateMicrowatts < 0 ? (s->RateMicrowatts - 500) / 1000 : 0);
        r->RateMilliwatts = (int32_t)mw;
        if (mw > 0) r->PowerState |= SUNXI_BATTERY_POWER_CHARGING;
        if (mw < 0) r->PowerState |= SUNXI_BATTERY_POWER_DISCHARGING;
    }
    if ((s->Valid & SUNXI_BATTERY_VALID_INPUT) && !s->InputPresent)
        r->PowerState |= SUNXI_BATTERY_POWER_ON_BATTERY;
    if (s->Valid & SUNXI_BATTERY_VALID_TEMPERATURE_DK)
        r->TemperatureDeciKelvin = s->TemperatureDeciKelvin;
    if ((s->Valid & SUNXI_BATTERY_VALID_CRITICAL) && s->Critical == 1u)
        r->PowerState |= SUNXI_BATTERY_POWER_CRITICAL;
    return SunxiBatterySampleOk;
}

uint32_t SunxiBatteryEstimateTimeSeconds(
    const SUNXI_BATTERY_REPORT *report,
    int32_t atRateMilliwatts)
{
    uint64_t dischargeMw;
    uint64_t seconds;

    if (!report || report->RemainingMilliwattHours == SUNXI_BATTERY_UNKNOWN_U32)
        return SUNXI_BATTERY_UNKNOWN_U32;
    if (atRateMilliwatts > 0 || atRateMilliwatts == SUNXI_BATTERY_UNKNOWN_I32)
        return SUNXI_BATTERY_UNKNOWN_U32;
    if (atRateMilliwatts < 0) {
        dischargeMw = (uint64_t)(-(int64_t)atRateMilliwatts);
    } else {
        if (report->RateMilliwatts == SUNXI_BATTERY_UNKNOWN_I32 ||
            report->RateMilliwatts >= 0)
            return SUNXI_BATTERY_UNKNOWN_U32;
        dischargeMw = (uint64_t)(-(int64_t)report->RateMilliwatts);
    }
    seconds = ((uint64_t)report->RemainingMilliwattHours * 3600ull) / dischargeMw;
    if (seconds >= SUNXI_BATTERY_UNKNOWN_U32)
        return SUNXI_BATTERY_UNKNOWN_U32 - 1u;
    return (uint32_t)seconds;
}

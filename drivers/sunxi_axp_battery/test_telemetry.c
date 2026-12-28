/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "telemetry.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static SUNXI_BATTERY_TELEMETRY ValidSample(void)
{
    SUNXI_BATTERY_TELEMETRY s = {0};
    s.Version = SUNXI_BATTERY_TELEMETRY_VERSION;
    s.Size = sizeof(s);
    s.PackGeneration = 1;
    s.SampleTime100ns = 100;
    s.Valid = SUNXI_BATTERY_VALID_VOLTAGE_UV |
        SUNXI_BATTERY_VALID_REMAINING_UWH | SUNXI_BATTERY_VALID_FULL_UWH |
        SUNXI_BATTERY_VALID_RATE_UW | SUNXI_BATTERY_VALID_INPUT;
    s.Presence = SunxiBatteryPresencePresent;
    s.VoltageMicrovolts = 3600000;
    s.RemainingMicrowattHours = 5000000;
    s.FullChargedMicrowattHours = 10000000;
    s.RateMicrowatts = 540000;
    s.InputPresent = 1;
    return s;
}

static void AssertUnknownReport(const SUNXI_BATTERY_REPORT *r)
{
    assert(r->PackGeneration == 0);
    assert(r->VoltageMillivolts == SUNXI_BATTERY_UNKNOWN_U32);
    assert(r->RemainingMilliwattHours == SUNXI_BATTERY_UNKNOWN_U32);
    assert(r->FullChargedMilliwattHours == SUNXI_BATTERY_UNKNOWN_U32);
    assert(r->RateMilliwatts == SUNXI_BATTERY_UNKNOWN_I32);
    assert(r->PowerState == 0);
    assert(r->StateOfChargePermille == SUNXI_BATTERY_UNKNOWN_U32);
    assert(r->TemperatureDeciKelvin == SUNXI_BATTERY_UNKNOWN_U32);
}

static void TestCoreScalingAndFlags(void)
{
    SUNXI_BATTERY_REPORT r;
    SUNXI_BATTERY_TELEMETRY s = ValidSample();

    /* Basic charging sample */
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.VoltageMillivolts == 3600 && r.RemainingMilliwattHours == 5000 &&
        r.FullChargedMilliwattHours == 10000 && r.RateMilliwatts == 540 &&
        (r.PowerState & SUNXI_BATTERY_POWER_CHARGING) &&
        !(r.PowerState & SUNXI_BATTERY_POWER_DISCHARGING) &&
        !(r.PowerState & SUNXI_BATTERY_POWER_ON_BATTERY) &&
        !(r.PowerState & SUNXI_BATTERY_POWER_CRITICAL));

    /* Discharging on battery with critical flag and temperature */
    s.RateMicrowatts = -540000;
    s.InputPresent = 0;
    s.Valid |= SUNXI_BATTERY_VALID_TEMPERATURE_DK | SUNXI_BATTERY_VALID_CRITICAL;
    s.TemperatureDeciKelvin = 2982; /* 25.05 C */
    s.Critical = 1;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == -540 &&
        !(r.PowerState & SUNXI_BATTERY_POWER_CHARGING) &&
        (r.PowerState & SUNXI_BATTERY_POWER_DISCHARGING) &&
        (r.PowerState & SUNXI_BATTERY_POWER_ON_BATTERY) &&
        (r.PowerState & SUNXI_BATTERY_POWER_CRITICAL) &&
        r.TemperatureDeciKelvin == 2982);

    /* Symmetric round-half-away-from-zero for voltage, capacity, and rate */
    s = ValidSample();
    s.VoltageMicrovolts = 3850500;
    s.RemainingMicrowattHours = 1234500;
    s.FullChargedMicrowattHours = 5678499;
    s.RateMicrowatts = 540500;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.VoltageMillivolts == 3851);
    assert(r.RemainingMilliwattHours == 1235);
    assert(r.FullChargedMilliwattHours == 5678);
    assert(r.RateMilliwatts == 541);
    assert(r.PowerState & SUNXI_BATTERY_POWER_CHARGING);

    s.RateMicrowatts = -540500;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == -541);
    assert(r.PowerState & SUNXI_BATTERY_POWER_DISCHARGING);

    /* Sub-0.5 mW rounds to 0 and sets neither charging nor discharging */
    s.RateMicrowatts = 499;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == 0);
    assert(!(r.PowerState & (SUNXI_BATTERY_POWER_CHARGING | SUNXI_BATTERY_POWER_DISCHARGING)));

    s.RateMicrowatts = -499;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == 0);
    assert(!(r.PowerState & (SUNXI_BATTERY_POWER_CHARGING | SUNXI_BATTERY_POWER_DISCHARGING)));

    /* Remaining derived from FullCharged + SoC permille when REMAINING_UWH absent */
    s = ValidSample();
    s.Valid = SUNXI_BATTERY_VALID_FULL_UWH | SUNXI_BATTERY_VALID_SOC_PERMILLE;
    s.FullChargedMicrowattHours = 40000000; /* 40000 mWh */
    s.StateOfChargePermille = 375;          /* 37.5% */
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.FullChargedMilliwattHours == 40000);
    assert(r.StateOfChargePermille == 375);
    assert(r.RemainingMilliwattHours == 15000);

    /* Explicit REMAINING_UWH takes precedence over SoC derivation */
    s.Valid |= SUNXI_BATTERY_VALID_REMAINING_UWH;
    s.RemainingMicrowattHours = 14800000;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RemainingMilliwattHours == 14800);
    assert(r.StateOfChargePermille == 375);

    /* Empty valid mask keeps all fields unknown */
    s = ValidSample();
    s.Valid = 0;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.PackGeneration == 1);
    assert(r.VoltageMillivolts == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.RemainingMilliwattHours == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.FullChargedMilliwattHours == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.RateMilliwatts == SUNXI_BATTERY_UNKNOWN_I32 &&
        r.StateOfChargePermille == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.TemperatureDeciKelvin == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.PowerState == 0);
}

static void TestValidationBoundaries(void)
{
    SUNXI_BATTERY_REPORT r;
    SUNXI_BATTERY_TELEMETRY s;

    /* NULL checks */
    assert(SunxiBatteryValidateAndConvert(NULL, 1, 120, 50, NULL) == SunxiBatterySampleInvalid);
    assert(SunxiBatteryValidateAndConvert(NULL, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    AssertUnknownReport(&r);

    /* Version / Size / unknown valid bits */
    s = ValidSample(); s.Version = 2;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    AssertUnknownReport(&r);

    s = ValidSample(); s.Size = sizeof(s) - 1;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    s = ValidSample(); s.Valid |= 0x80000000u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    /* Negative and out-of-range Presence enum values must be rejected */
    s = ValidSample(); s.Presence = (SUNXI_BATTERY_PRESENCE)-1;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    AssertUnknownReport(&r);
    s = ValidSample(); s.Presence = (SUNXI_BATTERY_PRESENCE)3;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    /* Unknown / Absent presence */
    s = ValidSample(); s.Presence = SunxiBatteryPresenceUnknown;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleUnknown);
    AssertUnknownReport(&r);
    s.Presence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleAbsent);
    AssertUnknownReport(&r);

    /* Freshness boundaries: exact maxAge allowed, maxAge + 1 stale, future stale */
    s = ValidSample(); s.SampleTime100ns = 70;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    s = ValidSample(); s.SampleTime100ns = 69;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleStale);
    s = ValidSample(); s.SampleTime100ns = 121;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleStale);
    s = ValidSample(); s.SampleTime100ns = 0;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleStale);

    /* Generation checks including 64-bit values */
    s = ValidSample(); s.PackGeneration = 2;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleStale);
    const uint64_t wideGeneration = (uint64_t)UINT32_MAX + 17u;
    s = ValidSample(); s.PackGeneration = wideGeneration;
    assert(SunxiBatteryValidateAndConvert(&s, wideGeneration, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.PackGeneration == wideGeneration);
    assert(SunxiBatteryValidateAndConvert(&s, wideGeneration - 1u, 120, 50, &r) == SunxiBatterySampleStale);
    s.PackGeneration = wideGeneration - 1u;
    assert(SunxiBatteryValidateAndConvert(&s, wideGeneration, 120, 50, &r) == SunxiBatterySampleStale);

    /* Voltage, capacity, SoC, input, temperature, critical edge checks */
    s = ValidSample(); s.VoltageMicrovolts = 499;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s = ValidSample(); s.VoltageMicrovolts = 500;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.VoltageMillivolts == 1);
    s = ValidSample(); s.VoltageMicrovolts = UINT32_MAX - 500u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    s = ValidSample(); s.VoltageMicrovolts = UINT32_MAX - 499u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    s = ValidSample(); s.FullChargedMicrowattHours = UINT32_MAX - 499u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s = ValidSample(); s.RemainingMicrowattHours = UINT32_MAX - 499u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    s = ValidSample(); s.Valid |= SUNXI_BATTERY_VALID_SOC_PERMILLE; s.StateOfChargePermille = 1001;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s = ValidSample(); s.InputPresent = 2;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    s = ValidSample(); s.Valid |= SUNXI_BATTERY_VALID_TEMPERATURE_DK;
    s.TemperatureDeciKelvin = SUNXI_BATTERY_TEMP_MIN_DK - 1u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s.TemperatureDeciKelvin = SUNXI_BATTERY_TEMP_MAX_DK + 1u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s.TemperatureDeciKelvin = SUNXI_BATTERY_TEMP_MIN_DK;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    s.TemperatureDeciKelvin = SUNXI_BATTERY_TEMP_MAX_DK;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);

    s = ValidSample(); s.Valid |= SUNXI_BATTERY_VALID_CRITICAL; s.Critical = 2;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);

    /* Rate validation MUST run even when VOLTAGE_UV is NOT set, and MUST leave report clean */
    s = ValidSample();
    s.Valid = SUNXI_BATTERY_VALID_REMAINING_UWH | SUNXI_BATTERY_VALID_RATE_UW;
    s.RateMicrowatts = INT64_MAX;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    AssertUnknownReport(&r);

    s.RateMicrowatts = (int64_t)INT32_MIN * 1000; /* collides with BATTERY_UNKNOWN_RATE */
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    AssertUnknownReport(&r);

    s.RateMicrowatts = (int64_t)INT32_MAX * 1000 + 1;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    AssertUnknownReport(&r);

    s.RateMicrowatts = (int64_t)INT32_MAX * 1000;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == INT32_MAX);

    s.RateMicrowatts = (int64_t)(INT32_MIN + 1) * 1000;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == INT32_MIN + 1);
}

static void TestEstimateTimeAndPresence(void)
{
    SUNXI_BATTERY_REPORT r = {0};
    SUNXI_BATTERY_PACK_TRACKER t = {0};

    assert(SunxiBatteryEstimateTimeSeconds(NULL, 0) == SUNXI_BATTERY_UNKNOWN_U32);
    r.RemainingMilliwattHours = SUNXI_BATTERY_UNKNOWN_U32;
    r.RateMilliwatts = -1000;
    assert(SunxiBatteryEstimateTimeSeconds(&r, 0) == SUNXI_BATTERY_UNKNOWN_U32);

    /* 5000 mWh at -2500 mW => 7200 seconds */
    r.RemainingMilliwattHours = 5000;
    r.RateMilliwatts = -2500;
    assert(SunxiBatteryEstimateTimeSeconds(&r, 0) == 7200);
    /* Explicit AtRate overrides current rate */
    assert(SunxiBatteryEstimateTimeSeconds(&r, -5000) == 3600);
    /* Positive AtRate (charging) or INT32_MIN => unknown */
    assert(SunxiBatteryEstimateTimeSeconds(&r, 500) == SUNXI_BATTERY_UNKNOWN_U32);
    assert(SunxiBatteryEstimateTimeSeconds(&r, SUNXI_BATTERY_UNKNOWN_I32) == SUNXI_BATTERY_UNKNOWN_U32);

    /* Charging or idle with AtRate == 0 => unknown */
    r.RateMilliwatts = 1000;
    assert(SunxiBatteryEstimateTimeSeconds(&r, 0) == SUNXI_BATTERY_UNKNOWN_U32);
    r.RateMilliwatts = 0;
    assert(SunxiBatteryEstimateTimeSeconds(&r, 0) == SUNXI_BATTERY_UNKNOWN_U32);
    r.RateMilliwatts = SUNXI_BATTERY_UNKNOWN_I32;
    assert(SunxiBatteryEstimateTimeSeconds(&r, 0) == SUNXI_BATTERY_UNKNOWN_U32);

    /* Overflow clamp: must never collide with SUNXI_BATTERY_UNKNOWN_U32 */
    r.RemainingMilliwattHours = UINT32_MAX - 1u;
    r.RateMilliwatts = -1;
    assert(SunxiBatteryEstimateTimeSeconds(&r, 0) == SUNXI_BATTERY_UNKNOWN_U32 - 1u);

    /* Pack presence tracker */
    assert(SunxiBatteryObservePresence(NULL, SunxiBatteryPresencePresent) == 0);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresenceUnknown) == 0);
    assert(SunxiBatteryObservePresence(&t, (SUNXI_BATTERY_PRESENCE)-1) == 0);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresenceUnknown) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresenceAbsent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 2);
    t.Generation = (uint64_t)UINT32_MAX + 9u;
    t.LastPresence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == (uint64_t)UINT32_MAX + 10u);
    t.Generation = UINT64_MAX;
    t.LastPresence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 0);
}

int main(void)
{
    TestCoreScalingAndFlags();
    TestValidationBoundaries();
    TestEstimateTimeAndPresence();
    puts("telemetry validity, units, freshness, generation, overflow, temperature, critical and runtime vectors: PASS");
    return 0;
}

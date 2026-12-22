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

int main(void)
{
    SUNXI_BATTERY_REPORT r;
    SUNXI_BATTERY_TELEMETRY s = ValidSample();
    SUNXI_BATTERY_PACK_TRACKER t = {0};
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.VoltageMillivolts == 3600 && r.RemainingMilliwattHours == 5000 &&
        r.FullChargedMilliwattHours == 10000 && r.RateMilliwatts == 540 &&
        (r.PowerState & SUNXI_BATTERY_POWER_CHARGING));
    s.RateMicrowatts = -540000; s.InputPresent = 0;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.RateMilliwatts == -540 &&
        (r.PowerState & SUNXI_BATTERY_POWER_DISCHARGING) &&
        (r.PowerState & SUNXI_BATTERY_POWER_ON_BATTERY));
    s.Valid = 0;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.VoltageMillivolts == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.RemainingMilliwattHours == SUNXI_BATTERY_UNKNOWN_U32 &&
        r.RateMilliwatts == SUNXI_BATTERY_UNKNOWN_I32);
    s = ValidSample(); s.Presence = SunxiBatteryPresenceUnknown;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleUnknown);
    s.Presence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleAbsent);
    s = ValidSample(); s.SampleTime100ns = 50;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleStale);
    s = ValidSample(); s.PackGeneration = 2;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleStale);
    const uint64_t wideGeneration = (uint64_t)UINT32_MAX + 17u;
    s = ValidSample(); s.PackGeneration = wideGeneration;
    assert(SunxiBatteryValidateAndConvert(&s, wideGeneration, 120, 50, &r) == SunxiBatterySampleOk);
    assert(r.PackGeneration == wideGeneration);
    assert(SunxiBatteryValidateAndConvert(&s, wideGeneration - 1u, 120, 50, &r) == SunxiBatterySampleStale);
    s.PackGeneration = wideGeneration - 1u;
    assert(SunxiBatteryValidateAndConvert(&s, wideGeneration, 120, 50, &r) == SunxiBatterySampleStale);
    s = ValidSample(); s.VoltageMicrovolts = UINT32_MAX;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s = ValidSample(); s.RateMicrowatts = INT64_MAX;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    s = ValidSample(); s.Valid |= 0x80000000u;
    assert(SunxiBatteryValidateAndConvert(&s, 1, 120, 50, &r) == SunxiBatterySampleInvalid);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresenceUnknown) == 0);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresenceAbsent) == 1);
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 2);
    t.Generation = (uint64_t)UINT32_MAX + 9u; t.LastPresence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == (uint64_t)UINT32_MAX + 10u);
    t.Generation = UINT64_MAX; t.LastPresence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryObservePresence(&t, SunxiBatteryPresencePresent) == 0);
    puts("telemetry validity, units, freshness, generation, overflow and charging vectors: PASS");
}

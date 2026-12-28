/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "battery_state.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Sample NTSTATUS error values returned by a provider's Read callback */
#define PROVIDER_STATUS_SUCCESS                 ((int32_t)0x00000000L)
#define PROVIDER_STATUS_DATA_ERROR              ((int32_t)0xC000003EL)
#define PROVIDER_STATUS_INSUFFICIENT_RESOURCES  ((int32_t)0xC000009AL)
#define PROVIDER_STATUS_DEVICE_NOT_READY        ((int32_t)0xC00000A3L)
#define PROVIDER_STATUS_IO_TIMEOUT              ((int32_t)0xC00000B5L)
#define PROVIDER_STATUS_IO_DEVICE_ERROR         ((int32_t)0xC0000185L)

#define CAP_SYSTEM_BATTERY   0x80000000u
#define CAP_RELATIVE         0x40000000u
#define CAP_SHORT_TERM       0x20000000u
#define CAP_SET_CHARGE       0x00000001u

typedef struct {
    int32_t Status;
    SUNXI_BATTERY_TELEMETRY Sample;
    uint32_t ReadCalls;
} FAKE_PROVIDER;

static int32_t FakeProviderRead(void *context, SUNXI_BATTERY_TELEMETRY *sample)
{
    FAKE_PROVIDER *p = context;
    p->ReadCalls++;
    if (p->Status < 0)
        return p->Status;
    *sample = p->Sample;
    return p->Status;
}

static SUNXI_BATTERY_TELEMETRY MakeSample(uint64_t gen, uint64_t ts)
{
    SUNXI_BATTERY_TELEMETRY s = {0};
    s.Version = SUNXI_BATTERY_TELEMETRY_VERSION;
    s.Size = sizeof(s);
    s.PackGeneration = gen;
    s.SampleTime100ns = ts;
    s.Valid = SUNXI_BATTERY_VALID_VOLTAGE_UV |
        SUNXI_BATTERY_VALID_REMAINING_UWH | SUNXI_BATTERY_VALID_FULL_UWH |
        SUNXI_BATTERY_VALID_RATE_UW | SUNXI_BATTERY_VALID_INPUT |
        SUNXI_BATTERY_VALID_TEMPERATURE_DK | SUNXI_BATTERY_VALID_CRITICAL;
    s.Presence = SunxiBatteryPresencePresent;
    s.VoltageMicrovolts = 3850000;
    s.RemainingMicrowattHours = 12000000;
    s.FullChargedMicrowattHours = 20000000;
    s.RateMicrowatts = -2000000;
    s.InputPresent = 0;
    s.TemperatureDeciKelvin = 3012;
    s.Critical = 0;
    return s;
}

static void TestPackTransitionsAndMonotonicTags(void)
{
    SUNXI_BATTERY_STATE st;
    SUNXI_BATTERY_REPORT r;
    SUNXI_BATTERY_TELEMETRY s;
    uint8_t onLine = 0;

    SunxiBatteryStateInit(&st);
    assert(st.PoweredOn == 1u);

    /* NULL arguments rejected safely */
    assert(SunxiBatteryStateProcessSample(NULL, NULL, 100, 50, NULL, NULL) ==
        SunxiBatteryStatusProtocolError);

    /* Protocol error (bad version) detected BEFORE timestamp checks */
    s = MakeSample(1, 0);
    s.Version = 99;
    assert(SunxiBatteryStateProcessSample(&st, &s, 100, 50, &r, &onLine) ==
        SunxiBatteryStatusProtocolError);

    /* Initial unknown presence */
    s = MakeSample(0, 100);
    s.Presence = SunxiBatteryPresenceUnknown;
    assert(SunxiBatteryStateProcessSample(&st, &s, 120, 50, &r, &onLine) ==
        SunxiBatteryStatusUnknown);
    assert(st.Tag == 0 && st.Generation == 0);

    /* Initial absent with stale timestamp rejected */
    s = MakeSample(0, 50);
    s.Presence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryStateProcessSample(&st, &s, 120, 50, &r, &onLine) ==
        SunxiBatteryStatusNotReady);

    /* Initial absent with fresh timestamp accepted */
    s = MakeSample(0, 100);
    s.Presence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryStateProcessSample(&st, &s, 120, 50, &r, &onLine) ==
        SunxiBatteryStatusNoSuchDevice);
    assert(st.Tag == 0 && st.LastSample == 100);

    /* First insertion: gen 1 -> tag 1 */
    s = MakeSample(1, 110);
    assert(SunxiBatteryStateProcessSample(&st, &s, 120, 50, &r, &onLine) ==
        SunxiBatteryStatusOk);
    assert(st.Tag == 1 && st.Generation == 1 && st.LastSample == 110 && onLine == 0);

    /* Backward timestamp rejected without mutating state */
    s = MakeSample(1, 109);
    assert(SunxiBatteryStateProcessSample(&st, &s, 120, 50, &r, &onLine) ==
        SunxiBatteryStatusNotReady);
    assert(st.Tag == 1 && st.LastSample == 110);

    /* Same timestamp & same generation allowed (cached snapshot still fresh) */
    s = MakeSample(1, 110);
    s.InputPresent = 1;
    assert(SunxiBatteryStateProcessSample(&st, &s, 130, 50, &r, &onLine) ==
        SunxiBatteryStatusOk);
    assert(st.Tag == 1 && onLine == 1);

    /* Removal: fresh absent clears tag */
    s = MakeSample(1, 140);
    s.Presence = SunxiBatteryPresenceAbsent;
    assert(SunxiBatteryStateProcessSample(&st, &s, 150, 50, &r, &onLine) ==
        SunxiBatteryStatusNoSuchDevice);
    assert(st.Tag == 0 && st.Generation == 1 && st.LastSample == 140);

    /* Re-seeing OLD generation 1 after removal must be rejected */
    s = MakeSample(1, 160);
    assert(SunxiBatteryStateProcessSample(&st, &s, 170, 50, &r, &onLine) ==
        SunxiBatteryStatusNotReady);
    assert(st.Tag == 0);

    /* New insertion advances generation -> tag 2 */
    s = MakeSample(2, 165);
    assert(SunxiBatteryStateProcessSample(&st, &s, 170, 50, &r, &onLine) ==
        SunxiBatteryStatusOk);
    assert(st.Tag == 2 && st.Generation == 2 && st.LastSample == 165);

    /* Direct pack swap without intermediate absent (gen 2 -> gen 3) -> tag 3 */
    s = MakeSample(3, 180);
    assert(SunxiBatteryStateProcessSample(&st, &s, 190, 50, &r, &onLine) ==
        SunxiBatteryStatusOk);
    assert(st.Tag == 3 && st.Generation == 3);

    /* Generation regression rejected */
    s = MakeSample(2, 195);
    assert(SunxiBatteryStateProcessSample(&st, &s, 200, 50, &r, &onLine) ==
        SunxiBatteryStatusNotReady);
    assert(st.Tag == 3 && st.Generation == 3);

    /* Tag overflow at UINT32_MAX */
    st.LastTag = UINT32_MAX;
    s = MakeSample(4, 210);
    assert(SunxiBatteryStateProcessSample(&st, &s, 220, 50, &r, &onLine) ==
        SunxiBatteryStatusOverflow);
    assert(st.Tag == 0);

    /* Reset preserves LastTag for monotonic tags across STOP_DEVICE -> START_DEVICE */
    st.LastTag = 42;
    SunxiBatteryStateReset(&st);
    assert(st.LastTag == 42 && st.Tag == 0 && st.Generation == 0 && st.LastSample == 0);
    s = MakeSample(1, 50);
    assert(SunxiBatteryStateProcessSample(&st, &s, 60, 50, &r, &onLine) ==
        SunxiBatteryStatusOk);
    assert(st.Tag == 43);
}

static void TestProductionQueryAndErrorPaths(void)
{
    SUNXI_BATTERY_STATE st;
    FAKE_PROVIDER prov = {0};
    SUNXI_BATTERY_QUERY_STATUS_OUT out = {0};
    SUNXI_BATTERY_REPORT report = {0};
    uint32_t tag = 0;
    int32_t providerStatus = 0;
    const int32_t providerErrors[] = {
        PROVIDER_STATUS_IO_TIMEOUT,
        PROVIDER_STATUS_DATA_ERROR,
        PROVIDER_STATUS_IO_DEVICE_ERROR,
        PROVIDER_STATUS_DEVICE_NOT_READY,
        PROVIDER_STATUS_INSUFFICIENT_RESOURCES
    };

    SunxiBatteryStateInit(&st);
    prov.Status = PROVIDER_STATUS_SUCCESS;

    /* Unknown presence before any pack -> QueryTag maps to NoSuchDevice */
    prov.Sample = MakeSample(0, 450);
    prov.Sample.Presence = SunxiBatteryPresenceUnknown;
    assert(SunxiBatteryStateQueryTag(&st, FakeProviderRead, &prov,
        500, 1000, &tag, &providerStatus) == SunxiBatteryStatusNoSuchDevice);
    assert(tag == 0 && providerStatus == 0);

    /* Establish pack gen 1 -> tag 1 */
    prov.Sample = MakeSample(1, 460);
    assert(SunxiBatteryStateQueryTag(&st, FakeProviderRead, &prov,
        500, 1000, &tag, &providerStatus) == SunxiBatteryStatusOk);
    assert(tag == 1 && providerStatus == 0);

    /* Transient Unknown AFTER pack established -> NotReady (no false removal) */
    prov.Sample.Presence = SunxiBatteryPresenceUnknown;
    assert(SunxiBatteryStateQueryTag(&st, FakeProviderRead, &prov,
        520, 1000, &tag, &providerStatus) == SunxiBatteryStatusUnknown);
    assert(tag == 0 && st.Tag == 1);
    assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
        520, 1000, &out, &providerStatus) == SunxiBatteryStatusUnknown);
    assert(st.Tag == 1);

    /* QueryStatus with valid pack: discharging, 12000 mWh, 3850 mV, -2000 mW */
    prov.Sample = MakeSample(1, 530);
    assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
        550, 1000, &out, &providerStatus) == SunxiBatteryStatusOk);
    assert(out.PowerState == SUNXI_BATTERY_WIN_DISCHARGING);
    assert(out.Capacity == 12000 && out.Voltage == 3850 && out.Rate == -2000);

    /* Zero or mismatched tag rejected by QueryStatus / QuerySampleForTag / ValidateTag */
    assert(SunxiBatteryStateQueryStatus(&st, 0, FakeProviderRead, &prov,
        550, 1000, &out, &providerStatus) == SunxiBatteryStatusNoSuchDevice);
    assert(SunxiBatteryStateQueryStatus(&st, 99, FakeProviderRead, &prov,
        550, 1000, &out, &providerStatus) == SunxiBatteryStatusNoSuchDevice);
    assert(SunxiBatteryStateQuerySampleForTag(&st, 0, FakeProviderRead, &prov,
        550, 1000, &report, &providerStatus) == SunxiBatteryStatusNoSuchDevice);
    assert(SunxiBatteryStateQuerySampleForTag(&st, 99, FakeProviderRead, &prov,
        550, 1000, &report, &providerStatus) == SunxiBatteryStatusNoSuchDevice);
    assert(SunxiBatteryStateValidateTag(&st, 0) == SunxiBatteryStatusNoSuchDevice);
    assert(SunxiBatteryStateValidateTag(&st, 99) == SunxiBatteryStatusNoSuchDevice);
    assert(SunxiBatteryStateValidateTag(&st, 1) == SunxiBatteryStatusOk);

    /* Provider Read errors propagate exact error code without corrupting state */
    for (size_t i = 0; i < sizeof(providerErrors) / sizeof(providerErrors[0]); i++) {
        prov.Status = providerErrors[i];
        providerStatus = 0;
        assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
            560, 1000, &out, &providerStatus) == SunxiBatteryStatusProviderError);
        assert(providerStatus == providerErrors[i]);

        providerStatus = 0;
        assert(SunxiBatteryStateQueryTag(&st, FakeProviderRead, &prov,
            560, 1000, &tag, &providerStatus) == SunxiBatteryStatusProviderError);
        assert(tag == 0 && providerStatus == providerErrors[i]);

        providerStatus = 0;
        assert(SunxiBatteryStateQuerySampleForTag(&st, 1, FakeProviderRead, &prov,
            560, 1000, &report, &providerStatus) == SunxiBatteryStatusProviderError);
        assert(providerStatus == providerErrors[i]);

        assert(st.Tag == 1 && st.Generation == 1 && st.LastSample == 530);
    }

    /* Recovery after provider errors: online + charging + critical flags */
    prov.Status = PROVIDER_STATUS_SUCCESS;
    prov.Sample = MakeSample(1, 650);
    prov.Sample.InputPresent = 1;
    prov.Sample.RateMicrowatts = 1500000;
    prov.Sample.Critical = 1;
    assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
        700, 1000, &out, &providerStatus) == SunxiBatteryStatusOk);
    assert(out.PowerState == (SUNXI_BATTERY_WIN_POWER_ON_LINE |
        SUNXI_BATTERY_WIN_CHARGING | SUNXI_BATTERY_WIN_CRITICAL));
    assert(out.Rate == 1500);

    /* QuerySampleForTag succeeds for active tag and exposes temperature */
    assert(SunxiBatteryStateQuerySampleForTag(&st, 1, FakeProviderRead, &prov,
        700, 1000, &report, &providerStatus) == SunxiBatteryStatusOk);
    assert(report.TemperatureDeciKelvin == 3012);

    /* Power-off gate blocks provider Read completely */
    uint32_t callsBeforeOff = prov.ReadCalls;
    SunxiBatteryStateSetPower(&st, 0);
    assert(SunxiBatteryStateQueryTag(&st, FakeProviderRead, &prov,
        750, 1000, &tag, &providerStatus) == SunxiBatteryStatusNotReady);
    assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
        750, 1000, &out, &providerStatus) == SunxiBatteryStatusNotReady);
    assert(SunxiBatteryStateQuerySampleForTag(&st, 1, FakeProviderRead, &prov,
        750, 1000, &report, &providerStatus) == SunxiBatteryStatusNotReady);
    assert(SunxiBatteryStateValidateTag(&st, 1) == SunxiBatteryStatusNotReady);
    assert(prov.ReadCalls == callsBeforeOff);

    /* Power-on resumes queries cleanly */
    SunxiBatteryStateSetPower(&st, 1);
    prov.Sample = MakeSample(1, 880);
    assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
        900, 1000, &out, &providerStatus) == SunxiBatteryStatusOk);
    assert(prov.ReadCalls == callsBeforeOff + 1);

    /* Pack swap invalidates old tag on QueryStatus */
    prov.Sample = MakeSample(2, 950);
    assert(SunxiBatteryStateQueryStatus(&st, 1, FakeProviderRead, &prov,
        1000, 1000, &out, &providerStatus) == SunxiBatteryStatusNoSuchDevice);
    assert(st.Tag == 2);
    assert(SunxiBatteryStateQueryStatus(&st, 2, FakeProviderRead, &prov,
        1000, 1000, &out, &providerStatus) == SunxiBatteryStatusOk);

    /* Reset preserves LastTag -> next pack gets tag 3 */
    SunxiBatteryStateReset(&st);
    assert(st.Tag == 0 && st.Generation == 0 && st.LastTag == 2);
    prov.Sample = MakeSample(1, 1180);
    assert(SunxiBatteryStateQueryTag(&st, FakeProviderRead, &prov,
        1200, 1000, &tag, &providerStatus) == SunxiBatteryStatusOk);
    assert(tag == 3);
}

static void TestMergePackInfo(void)
{
    uint32_t caps = 0;
    uint32_t full = 45000;
    const uint32_t allowed = CAP_SYSTEM_BATTERY | CAP_SHORT_TERM;

    /* Relative capacity rejected as protocol error */
    assert(SunxiBatteryStateMergePackInfo(
        CAP_SYSTEM_BATTERY | CAP_RELATIVE, allowed, CAP_RELATIVE,
        40000, &caps, &full) == SunxiBatteryStatusProtocolError);

    /* Unknown telemetry full capacity preserves DescribePack value */
    full = 45000;
    assert(SunxiBatteryStateMergePackInfo(
        CAP_SYSTEM_BATTERY | CAP_SET_CHARGE, allowed, CAP_RELATIVE,
        SUNXI_BATTERY_UNKNOWN_U32, &caps, &full) == SunxiBatteryStatusOk);
    assert(caps == CAP_SYSTEM_BATTERY && full == 45000);

    /* Valid telemetry full capacity overrides DescribePack value and masks caps */
    assert(SunxiBatteryStateMergePackInfo(
        CAP_SYSTEM_BATTERY | CAP_SHORT_TERM | CAP_SET_CHARGE, allowed, CAP_RELATIVE,
        41200, &caps, &full) == SunxiBatteryStatusOk);
    assert(caps == (CAP_SYSTEM_BATTERY | CAP_SHORT_TERM) && full == 41200);
}

int main(void)
{
    TestPackTransitionsAndMonotonicTags();
    TestProductionQueryAndErrorPaths();
    TestMergePackInfo();
    puts("battery state transitions, tag/status/pack-info mapping, provider Read error propagation and power gate: PASS");
    return 0;
}

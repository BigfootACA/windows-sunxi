/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../bt_power.h"
#include "../policy.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    WLAN_POLICY Policy;
    unsigned References;
    BOOLEAN Drained;
    BOOLEAN FailDrain;
    BOOLEAN FailRelease;
} FIXTURE;

static unsigned Irql;

unsigned KeGetCurrentIrql(void) { return Irql; }

static NTSTATUS Status(WLAN_RESULT result)
{
    switch (result) {
    case WlanOk: return STATUS_SUCCESS;
    case WlanInvalid: return STATUS_INVALID_PARAMETER;
    case WlanBusy: return STATUS_DEVICE_BUSY;
    default: return STATUS_UNSUCCESSFUL;
    }
}

static void Reference(PVOID context)
{
    FIXTURE *fixture = context;
    ++fixture->References;
}

static void Dereference(PVOID context)
{
    FIXTURE *fixture = context;
    assert(fixture->References);
    --fixture->References;
}

static NTSTATUS Enroll(PVOID context, SUNXI_WLAN_FUNCTION function, ULONGLONG *registration)
{
    FIXTURE *fixture = context;
    assert(function == SunxiWlanBluetooth && fixture->References == 2);
    return Status(WlanEnroll(&fixture->Policy, WlanBluetooth, registration));
}

static NTSTATUS Withdraw(PVOID context, ULONGLONG registration)
{
    FIXTURE *fixture = context;
    assert(fixture->Drained);
    return Status(WlanWithdraw(&fixture->Policy, registration));
}

static NTSTATUS Acquire(PVOID context, ULONGLONG registration, ULONGLONG *vote)
{
    FIXTURE *fixture = context;
    return Status(WlanAcquire(&fixture->Policy, registration, vote));
}

static NTSTATUS Release(PVOID context, ULONGLONG registration, ULONGLONG vote)
{
    FIXTURE *fixture = context;
    assert(fixture->Drained);
    if (fixture->FailRelease)
        return STATUS_UNSUCCESSFUL;
    return Status(WlanRelease(&fixture->Policy, registration, vote));
}

static NTSTATUS Quiesce(PVOID context, ULONGLONG registration, BOOLEAN quiesced)
{
    FIXTURE *fixture = context;
    assert(!quiesced || fixture->Drained);
    return Status(WlanSetQuiesced(&fixture->Policy, registration, quiesced != 0));
}

static NTSTATUS UnexpectedRfkill(PVOID context, ULONGLONG registration, BOOLEAN blocked)
{
    (void)context;
    (void)registration;
    (void)blocked;
    assert(!"Bluetooth must not set WLAN rfkill");
    return STATUS_UNSUCCESSFUL;
}

static NTSTATUS UnexpectedCycle(PVOID context, ULONGLONG registration)
{
    (void)context;
    (void)registration;
    assert(!"Bluetooth must not power-cycle the shared module");
    return STATUS_UNSUCCESSFUL;
}

static NTSTATUS Drain(PVOID context)
{
    FIXTURE *fixture = context;
    if (fixture->FailDrain)
        return STATUS_DEVICE_BUSY;
    fixture->Drained = TRUE;
    return STATUS_SUCCESS;
}

int main(void)
{
    FIXTURE fixture = { .References = 1 };
    SUNXI_BT_POWER power = {0};
    SUNXI_WLAN_POWER_INTERFACE_V2 provider = {
        .Header = { sizeof(provider), 1, &fixture, Reference, Dereference },
        .Enroll = Enroll, .Withdraw = Withdraw, .Acquire = Acquire, .Release = Release,
        .SetQuiesced = Quiesce, .SetRfkill = UnexpectedRfkill, .PowerCycle = UnexpectedCycle
    };
    ULONGLONG wifi = 0, wifiVote = 0;

    assert(SunxiBtPowerAttach(&power, &provider) == STATUS_INVALID_PARAMETER);
    assert(fixture.References == 1 && !power.Registration && !fixture.Policy.UsedV2);
    provider.Header.Version = 2;
    Irql = DISPATCH_LEVEL;
    assert(SunxiBtPowerAttach(&power, &provider) == STATUS_INVALID_DEVICE_STATE);
    Irql = PASSIVE_LEVEL;
    assert(SunxiBtPowerAttach(&power, &provider) == STATUS_SUCCESS);
    assert(SunxiBtPowerAttach(&power, &provider) == STATUS_INVALID_DEVICE_STATE);
    assert(fixture.References == 2 && power.Registration && !power.Vote);
    assert(WlanMayCycle(&fixture.Policy, 1, 0) == WlanBusy);
    assert(WlanMayCycle(&fixture.Policy, 0, power.Registration) == WlanBusy);
    assert(WlanEnroll(&fixture.Policy, WlanWifi, &wifi) == WlanOk);
    assert(WlanAcquire(&fixture.Policy, wifi, &wifiVote) == WlanOk);

    assert(SunxiBtPowerStart(&power) == STATUS_SUCCESS && power.Vote);
    assert(SunxiBtPowerStart(&power) == STATUS_INVALID_DEVICE_STATE);
    fixture.FailDrain = TRUE;
    assert(SunxiBtPowerPark(&power, Drain, &fixture) == STATUS_DEVICE_BUSY && power.Vote);
    assert(!fixture.Policy.Functions[WlanBluetooth].Quiesced);
    fixture.FailDrain = FALSE;
    fixture.FailRelease = TRUE;
    assert(SunxiBtPowerPark(&power, Drain, &fixture) == STATUS_UNSUCCESSFUL && power.Vote);
    assert(!fixture.Policy.Functions[WlanBluetooth].Quiesced);
    fixture.FailRelease = FALSE;
    assert(SunxiBtPowerPark(&power, Drain, &fixture) == STATUS_SUCCESS && !power.Vote);
    assert(WlanMayCycle(&fixture.Policy, 0, power.Registration) == WlanBusy);
    assert(WlanRelease(&fixture.Policy, wifi, wifiVote) == WlanOk);
    assert(WlanSetQuiesced(&fixture.Policy, wifi, 1) == WlanOk);
    assert(WlanMayCycle(&fixture.Policy, 0, power.Registration) == WlanOk);

    ULONGLONG registration = power.Registration;
    assert(SunxiBtPowerStart(&power) == STATUS_SUCCESS && power.Vote);
    assert(WlanMayCycle(&fixture.Policy, 0, registration) == WlanBusy);
    fixture.Drained = FALSE;
    assert(SunxiBtPowerDetach(&power, Drain, &fixture) == STATUS_SUCCESS);
    assert(fixture.References == 1 && !power.Registration && !power.Vote);
    assert(WlanFind(&fixture.Policy, registration) == NULL);

    assert(SunxiBtPowerAttach(&power, &provider) == STATUS_SUCCESS);
    assert(power.Registration != registration);
    assert(SunxiBtPowerStart(&power) == STATUS_SUCCESS);
    WlanInvalidate(&fixture.Policy);
    assert(SunxiBtPowerPark(&power, Drain, &fixture) == STATUS_INVALID_PARAMETER);
    assert(power.Vote && fixture.References == 2);
    fixture.FailDrain = TRUE;
    assert(SunxiBtPowerProviderLost(&power, Drain, &fixture) == STATUS_DEVICE_BUSY);
    assert(power.Vote && fixture.References == 2);
    fixture.FailDrain = FALSE;
    assert(SunxiBtPowerProviderLost(&power, Drain, &fixture) == STATUS_SUCCESS);
    assert(fixture.References == 1 && !power.Registration && !power.Vote);
    assert(SunxiBtPowerStart(&power) == STATUS_INVALID_DEVICE_STATE);
    puts("PASS: BT V2 references, active vote, failed drain/release, WLAN peer gate, detach and stale supplier");
}

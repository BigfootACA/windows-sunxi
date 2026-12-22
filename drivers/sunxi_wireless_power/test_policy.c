/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "policy.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    unsigned Writes[4];
    unsigned Count;
    unsigned CancelAfter;
    unsigned Failures;
} GPIO_MOCK;

static WLAN_IO_STATUS Write(void *context, unsigned line, WLAN_BOOL asserted)
{
    GPIO_MOCK *gpio = context;
    unsigned index = gpio->Count++;
    assert(index < 4);
    gpio->Writes[index] = 2 * line + asserted;
    return (gpio->Failures & (1u << index)) ? -(WLAN_IO_STATUS)(index + 1) : 0;
}

static WLAN_BOOL Cancel(void *context)
{
    GPIO_MOCK *gpio = context;
    return gpio->CancelAfter == gpio->Count;
}

static void TestVotes(void)
{
    WLAN_POLICY policy = {0};
    WLAN_ID wifi, bt, vote, btVote, oldWifi, rejected;
    assert(WlanMayCycle(&policy, true, 0) == WlanOk);
    assert(WlanMayCycle(&policy, false, 0) == WlanInvalid);
    assert(WlanEnroll(&policy, WlanFunctionCount, &rejected) == WlanInvalid);
    assert(WlanEnroll(&policy, WlanWifi, &wifi) == WlanOk);
    assert(WlanEnroll(&policy, WlanWifi, &rejected) == WlanBusy && rejected == 0);
    assert(WlanMayCycle(&policy, true, 0) == WlanBusy);
    assert(WlanAcquire(&policy, wifi, &vote) == WlanOk);
    assert(WlanWithdraw(&policy, wifi) == WlanBusy);
    assert(WlanSetQuiesced(&policy, wifi, true) == WlanBusy);
    assert(WlanSetRfkill(&policy, wifi, true) == WlanOk);
    assert(WlanAcquire(&policy, wifi, &rejected) == WlanBlocked && rejected == 0);
    assert(WlanEnroll(&policy, WlanBluetooth, &bt) == WlanOk);
    assert(WlanSetRfkill(&policy, bt, false) == WlanInvalid);
    assert(WlanAcquire(&policy, bt, &btVote) == WlanOk);
    assert(WlanRelease(&policy, bt, vote) == WlanInvalid);
    assert(WlanRelease(&policy, wifi, vote) == WlanOk);
    assert(WlanSetQuiesced(&policy, wifi, true) == WlanOk);
    assert(WlanMayCycle(&policy, false, wifi) == WlanBusy);
    assert(WlanRelease(&policy, bt, btVote) == WlanOk);
    assert(WlanMayCycle(&policy, false, wifi) == WlanBusy);
    assert(WlanSetQuiesced(&policy, bt, true) == WlanOk);
    assert(WlanAcquire(&policy, bt, &rejected) == WlanBusy);
    assert(WlanMayCycle(&policy, false, wifi) == WlanOk);
    assert(WlanSetQuiesced(&policy, bt, false) == WlanOk);
    assert(WlanMayCycle(&policy, false, wifi) == WlanBusy);
    assert(WlanSetQuiesced(&policy, bt, true) == WlanOk);
    oldWifi = wifi;
    WlanInvalidate(&policy);
    assert(WlanRelease(&policy, oldWifi, vote) == WlanInvalid);
    assert(WlanMayCycle(&policy, false, bt) == WlanInvalid);
    assert(WlanMayCycle(&policy, true, 0) == WlanBusy);
    assert(WlanEnroll(&policy, WlanWifi, &wifi) == WlanOk && wifi != oldWifi);
    assert(WlanAcquire(&policy, wifi, &rejected) == WlanBlocked);
    assert(WlanSetRfkill(&policy, wifi, false) == WlanOk);
    assert(WlanAcquire(&policy, wifi, &vote) == WlanOk);
    assert(WlanRelease(&policy, wifi, vote) == WlanOk);
    assert(WlanAcquire(&policy, wifi, &btVote) == WlanOk);
    assert(WlanRelease(&policy, wifi, vote) == WlanInvalid);
    assert(WlanRelease(&policy, wifi, btVote) == WlanOk);
    assert(WlanWithdraw(&policy, wifi) == WlanOk);
    policy.LastId = WLAN_MAX_ID;
    assert(WlanEnroll(&policy, WlanWifi, &wifi) == WlanExhausted);
}

static void TestGpio(void)
{
    WLAN_IO_STATUS restore;
    GPIO_MOCK normal = { .CancelAfter = 99 };
    GPIO_MOCK chipOffFail = { .CancelAfter = 99, .Failures = 1 };
    GPIO_MOCK railOffFail = { .CancelAfter = 99, .Failures = 2 };
    GPIO_MOCK railOnFail = { .CancelAfter = 99, .Failures = 4 };
    GPIO_MOCK chipOnFail = { .CancelAfter = 99, .Failures = 8 };
    GPIO_MOCK rollbackFail = { .CancelAfter = 99, .Failures = 3 };
    GPIO_MOCK cancelled = { .CancelAfter = 0 };
    GPIO_MOCK interrupted = { .CancelAfter = 1 };
    GPIO_MOCK removed = { .CancelAfter = 4 };
    assert(WlanCyclePower(&normal, Write, Cancel, -100, &restore) == 0 && restore == 0);
    assert(normal.Count == 4 && normal.Writes[0] == 2 && normal.Writes[1] == 0 &&
           normal.Writes[2] == 1 && normal.Writes[3] == 3);
    assert(WlanCyclePower(&chipOffFail, Write, Cancel, -100, &restore) == -1 && restore == 0);
    assert(chipOffFail.Count == 3 && chipOffFail.Writes[1] == 1 && chipOffFail.Writes[2] == 3);
    assert(WlanCyclePower(&railOffFail, Write, Cancel, -100, &restore) == -2 && restore == 0);
    assert(railOffFail.Count == 4);
    assert(WlanCyclePower(&railOnFail, Write, Cancel, -100, &restore) == -3 && restore == -3);
    assert(railOnFail.Count == 3);
    assert(WlanCyclePower(&chipOnFail, Write, Cancel, -100, &restore) == -4 && restore == -4);
    assert(WlanCyclePower(&rollbackFail, Write, Cancel, -100, &restore) == -1 && restore == -2);
    assert(WlanCyclePower(&cancelled, Write, Cancel, -100, &restore) == -100 && cancelled.Count == 0);
    assert(WlanCyclePower(&interrupted, Write, Cancel, -100, &restore) == -100 && restore == 0);
    assert(interrupted.Count == 3 && interrupted.Writes[1] == 1 && interrupted.Writes[2] == 3);
    assert(WlanCyclePower(&removed, Write, Cancel, -100, &restore) == -100 && restore == 0);
}

int main(void)
{
    TestVotes();
    TestGpio();
    puts("RADXA410 policy votes, rfkill, stale IDs, GPIO order, cancellation and rollback: PASS");
    return 0;
}

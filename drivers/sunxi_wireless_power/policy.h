/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#ifdef SUNXI_WLAN_KERNEL
typedef ULONGLONG WLAN_ID;
typedef NTSTATUS WLAN_IO_STATUS;
typedef BOOLEAN WLAN_BOOL;
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t WLAN_ID;
typedef int32_t WLAN_IO_STATUS;
typedef bool WLAN_BOOL;
#endif

#define WLAN_MAX_ID ((WLAN_ID)~(WLAN_ID)0)

enum { WlanWifi, WlanBluetooth, WlanFunctionCount };
enum { WlanRail, WlanChip, WlanLineCount };

typedef enum {
    WlanOk, WlanInvalid, WlanBusy, WlanBlocked, WlanExhausted
} WLAN_RESULT;

typedef struct {
    WLAN_ID Registration;
    WLAN_ID Vote;
    WLAN_BOOL Quiesced;
} WLAN_FUNCTION_STATE;

typedef struct {
    WLAN_FUNCTION_STATE Functions[WlanFunctionCount];
    WLAN_ID LastId;
    WLAN_BOOL UsedV2;
    WLAN_BOOL WifiBlocked;
} WLAN_POLICY;

// All policy entry points run under the supplier's transition lock.
static inline void WlanInvalidate(WLAN_POLICY *policy)
{
    for (unsigned i = 0; i < WlanFunctionCount; ++i) {
        policy->Functions[i].Registration = 0;
        policy->Functions[i].Vote = 0;
        policy->Functions[i].Quiesced = 0;
    }
}

static inline WLAN_FUNCTION_STATE *WlanFind(WLAN_POLICY *policy, WLAN_ID registration)
{
    if (registration) {
        for (unsigned i = 0; i < WlanFunctionCount; ++i) {
            if (policy->Functions[i].Registration == registration)
                return &policy->Functions[i];
        }
    }
    return 0;
}

static inline WLAN_RESULT WlanEnroll(WLAN_POLICY *policy, unsigned function, WLAN_ID *registration)
{
    WLAN_FUNCTION_STATE *state;
    *registration = 0;
    if (function >= WlanFunctionCount) return WlanInvalid;
    state = &policy->Functions[function];
    if (state->Registration) return WlanBusy;
    if (policy->LastId == WLAN_MAX_ID) return WlanExhausted;
    state->Registration = ++policy->LastId;
    policy->UsedV2 = 1;
    *registration = state->Registration;
    return WlanOk;
}

static inline WLAN_RESULT WlanWithdraw(WLAN_POLICY *policy, WLAN_ID registration)
{
    WLAN_FUNCTION_STATE *state = WlanFind(policy, registration);
    if (!state) return WlanInvalid;
    if (state->Vote) return WlanBusy;
    state->Quiesced = 0;
    state->Registration = 0;
    return WlanOk;
}

static inline WLAN_RESULT WlanAcquire(WLAN_POLICY *policy, WLAN_ID registration, WLAN_ID *vote)
{
    WLAN_FUNCTION_STATE *state = WlanFind(policy, registration);
    *vote = 0;
    if (!state) return WlanInvalid;
    if (state == &policy->Functions[WlanWifi] && policy->WifiBlocked) return WlanBlocked;
    if (state->Vote || state->Quiesced) return WlanBusy;
    if (policy->LastId == WLAN_MAX_ID) return WlanExhausted;
    *vote = state->Vote = ++policy->LastId;
    return WlanOk;
}

static inline WLAN_RESULT WlanRelease(WLAN_POLICY *policy, WLAN_ID registration, WLAN_ID vote)
{
    WLAN_FUNCTION_STATE *state = WlanFind(policy, registration);
    if (!state || !vote || state->Vote != vote) return WlanInvalid;
    state->Vote = 0;
    return WlanOk;
}

static inline WLAN_RESULT WlanSetQuiesced(WLAN_POLICY *policy, WLAN_ID registration, WLAN_BOOL quiesced)
{
    WLAN_FUNCTION_STATE *state = WlanFind(policy, registration);
    if (!state) return WlanInvalid;
    if (quiesced && state->Vote) return WlanBusy;
    state->Quiesced = quiesced;
    return WlanOk;
}

static inline WLAN_RESULT WlanSetRfkill(WLAN_POLICY *policy, WLAN_ID registration, WLAN_BOOL blocked)
{
    if (!registration || policy->Functions[WlanWifi].Registration != registration)
        return WlanInvalid;
    policy->WifiBlocked = blocked;
    return WlanOk;
}

static inline WLAN_RESULT WlanMayCycle(WLAN_POLICY *policy, WLAN_BOOL legacy, WLAN_ID registration)
{
    // V1's trusted coordinator supplied its own two-function rundown. Once
    // a V2 consumer enrolls, require both peers to use the same policy.
    if (legacy) return policy->UsedV2 ? WlanBusy : WlanOk;
    if (!WlanFind(policy, registration)) return WlanInvalid;
    for (unsigned i = 0; i < WlanFunctionCount; ++i) {
        const WLAN_FUNCTION_STATE *state = &policy->Functions[i];
        if (!state->Registration || !state->Quiesced || state->Vote)
            return WlanBusy;
    }
    return WlanOk;
}

typedef WLAN_IO_STATUS (*WLAN_WRITE_LINE)(void *context, unsigned line, WLAN_BOOL asserted);
typedef WLAN_BOOL (*WLAN_CANCELLED)(void *context);

static inline WLAN_IO_STATUS WlanAssertPower(void *context, WLAN_WRITE_LINE write)
{
    WLAN_IO_STATUS status = write(context, WlanRail, 1);
    if (status >= 0) status = write(context, WlanChip, 1);
    return status;
}

// Report restoration separately. Never try to pull the rail low when the
// CHIP_EN write failed, and never assert CHIP_EN if rail restore failed.
static inline WLAN_IO_STATUS WlanCyclePower(
    void *context, WLAN_WRITE_LINE write, WLAN_CANCELLED cancelled, WLAN_IO_STATUS cancelStatus,
    WLAN_IO_STATUS *restoreStatus)
{
    WLAN_IO_STATUS status;
    *restoreStatus = 0;
    if (cancelled(context)) return cancelStatus;
    status = write(context, WlanChip, 0);
    if (status >= 0) {
        status = cancelled(context) ? cancelStatus : write(context, WlanRail, 0);
    }
    *restoreStatus = WlanAssertPower(context, write);
    if (status >= 0 && cancelled(context)) status = cancelStatus;
    return status >= 0 ? *restoreStatus : status;
}

#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host-only mock. Extract and exercise the production vote reconciliation routine.
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -f "$work/test.c" "$work/test"; rmdir "$work"' EXIT
cat > "$work/test.c" <<'C'
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#define TRUE true
#define FALSE false
#define PO_FX_FLAG_BLOCKING 1u
typedef bool BOOLEAN;
typedef void VOID;
typedef int NTSTATUS;
typedef void *POHANDLE;
typedef struct { POHANDLE PoHandle; bool InD0, Fault, Enrolled, F1Allowed; bool WdfHold, ComponentHold; unsigned per; } PWM_DEVICE;
typedef PWM_DEVICE *WDFDEVICE;
#define PwmDevice(wdf) (wdf)
#define NT_SUCCESS(s) ((s) >= 0)
static unsigned component,device;
static void PoFxIdleComponent(POHANDLE h,unsigned i,unsigned flags) { assert(h && !i && !flags && component); --component; }
static void PoFxActivateComponent(POHANDLE h,unsigned i,unsigned flags) { assert(h && !i && flags); ++component; }
static NTSTATUS WdfDeviceStopIdle(WDFDEVICE d,BOOLEAN wait) { (void)wait; assert(d); ++device; return 0; }
static void WdfDeviceResumeIdle(WDFDEVICE d) { assert(d && device); --device; }
static bool PwmAllOff(PWM_DEVICE *d) { return d->per==0; }
static void PwmClockFault(WDFDEVICE d) { d->Fault=true; }
static void PwmReleaseActiveHold(WDFDEVICE d, POHANDLE h, unsigned reason) {
    (void)reason;
    if (d->ComponentHold) { PoFxIdleComponent(h,0,0); d->ComponentHold=false; }
    if (d->WdfHold) { WdfDeviceResumeIdle(d); d->WdfHold=false; }
}
C
sed -n '/^static VOID ReconcileVote(/,/^}/p' driver.c >> "$work/test.c"
cat >> "$work/test.c" <<'C'
static void transaction(PWM_DEVICE *d,unsigned per) {
    // Simulate the caller's temporary WDF and PoFx references.
    ++component; ++device;
    d->per=per;
    ReconcileVote(d);
    PoFxIdleComponent(d->PoHandle,0,0); WdfDeviceResumeIdle(d);
    assert(component==(unsigned)d->ComponentHold && device==(unsigned)d->WdfHold);
}
int main(void) {
    PWM_DEVICE d={.PoHandle=(POHANDLE)1,.InD0=true};
    transaction(&d,0); assert(d.WdfHold && d.ComponentHold); // absent/declined PEP keeps F0
    d.Enrolled=true; d.F1Allowed=true; transaction(&d,0); assert(!d.WdfHold && !d.ComponentHold);
    transaction(&d,1); transaction(&d,3); assert(d.WdfHold && d.ComponentHold); // concurrent running outputs
    transaction(&d,2); assert(d.WdfHold && d.ComponentHold); // one output stopped, one active
    transaction(&d,1u<<15); assert(d.WdfHold && d.ComponentHold); // unmanaged output counts
    transaction(&d,0); assert(!d.WdfHold && !d.ComponentHold);
    transaction(&d,1); d.Fault=true; transaction(&d,0); assert(d.WdfHold && d.ComponentHold);
    d.Fault=false; d.Enrolled=false; d.F1Allowed=false;
    // Successful D0-exit DISARM confirms F0 before balancing the pair.
    PwmReleaseActiveHold(&d, d.PoHandle, 7);
    assert(!d.WdfHold && !d.ComponentHold);
    d.InD0=false; transaction(&d,0); assert(!d.WdfHold && !d.ComponentHold);
    puts("PWM component and WDF hold vote fixture: PASS");
}
C
cc -std=c11 -Wall -Wextra -Werror -Wconversion -pedantic "$work/test.c" -o "$work/test"
"$work/test"

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include <pwm.h>
#include "../../lib/sunxi_common/sunxi_common.h"

#define PWM_MAX_CHANNELS 16
#define PWM_MAX_CYCLES 65535u
#define PWM_MAX_PRESCALER 256u
#define PWM_PS_PER_SECOND 1000000000000ULL
#define PWM_CONTROLLER_FILE MAXULONG

typedef struct {
    ULONG PairBase;
    ULONG ClockGate;
    ULONG Enable;
    ULONG ChannelBase;
    ULONG ChannelStride;
    ULONG ClockCount;
} PWM_LAYOUT;

typedef struct {
    ULONG Prescaler;
    ULONG Cycles;
} PWM_TIMING;


typedef struct {
    WDFIOTARGET Mux;
    ULONG ClockHz;
    ULONG Divider;
    PWM_TIMING Timing;
    ULONG FirmwareDuty;
    ULONG RetainedControl;
    PWM_PERCENTAGE Duty;
    PWM_POLARITY Polarity;
    BOOLEAN Writer;
    BOOLEAN Started;
    BOOLEAN RestoreDuty;
} PWM_CHANNEL;

typedef struct {
    WDFWAITLOCK Lock;
    WDFWORKITEM FaultWork;
    WDFTIMER RetryTimer;
    POHANDLE PoHandle;
    POHANDLE CallbackHandle;
    volatile LONG Fault;
    // Component 0 is confirmed in F0 (registration or IdleState(0)); the AcquireHold
    // activation is asynchronous, so MMIO reads on the enrollment path wait for it.
    volatile LONG InF0;
    volatile LONG F0EnrollPending;
    ULONGLONG DisableMask;
    ULONG RetryCount;
    NTSTATUS DisableMaskStatus;
    BOOLEAN FxConfigured, FxDecided, Candidate, Enrolled, F1Allowed, EnrollmentMayHaveSucceeded;
    BOOLEAN WdfHold, ComponentHold;
    ULONGLONG Generation;
    SUNXI_MMIO Mmio;
    const PWM_LAYOUT *Layout;
    PWM_CHANNEL Channel[PWM_MAX_CHANNELS];
    ULONG ChannelCount;
    ULONG ChannelMask;
    ULONG RetainMask;
    ULONG MuxMask;
    ULONG ClockHz[2];
    PWM_PERIOD Period;
    PWM_PERIOD MinimumPeriod;
    PWM_PERIOD MaximumPeriod;
    BOOLEAN ControllerWriter;
    BOOLEAN InD0;
} PWM_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PWM_DEVICE, PwmDevice);

NTSTATUS PwmLoadHardware(WDFDEVICE Device, WDFCMRESLIST Resources);
VOID PwmReleaseHardware(PWM_DEVICE *Device);
NTSTATUS PwmEnterHardware(PWM_DEVICE *Device);
VOID PwmLeaveHardware(PWM_DEVICE *Device);
NTSTATUS PwmSetPeriod(PWM_DEVICE *Device, PWM_PERIOD Desired, PWM_PERIOD *Actual);
NTSTATUS PwmSetDuty(PWM_DEVICE *Device, ULONG Index, PWM_PERCENTAGE Duty);
NTSTATUS PwmSetPolarity(PWM_DEVICE *Device, ULONG Index, PWM_POLARITY Polarity);
NTSTATUS PwmSetRunning(PWM_DEVICE *Device, ULONG Index, BOOLEAN Started);
VOID PwmReleaseChannel(PWM_DEVICE *Device, ULONG Index);

PWM_PERIOD PwmMinimum(const PWM_CHANNEL *Channel);
PWM_PERIOD PwmMaximum(const PWM_CHANNEL *Channel);
PWM_PERIOD PwmActual(const PWM_CHANNEL *Channel);
PWM_PERIOD PwmChooseTiming(const PWM_CHANNEL *Channel, PWM_PERIOD Desired, PWM_TIMING *Timing);
ULONG PwmDutyCounts(PWM_PERCENTAGE Duty, ULONG Cycles);
PWM_PERCENTAGE PwmDutyFraction(ULONG Count, ULONG Cycles);
BOOLEAN PwmCandidate(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Resources);
NTSTATUS PwmConfigureFx(WDFDEVICE Device);
NTSTATUS PwmTryEnroll(WDFDEVICE Device);
NTSTATUS PwmEnterPoFxD0(WDFDEVICE Device);
VOID PwmRetryEnrollmentNow(WDFDEVICE Device);
VOID PwmReleaseActiveHold(WDFDEVICE Device, POHANDLE Handle, ULONG Reason);
VOID PwmReleaseIdleHold(WDFDEVICE Device);
BOOLEAN PwmDisarm(WDFDEVICE Device);
VOID PwmClockFault(WDFDEVICE Device);
BOOLEAN PwmAllOff(PWM_DEVICE *Device);

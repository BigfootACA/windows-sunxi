/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pwm_hw.h"
#include "../sunxi_pep/pep_pwm2_contract.h"
#include "../../lib/sunxi_common/sunxi_pep_features.h"
#include "pwm_power_policy.h"

static const GUID ComponentId = SUNXI_PEP_PWM2_COMPONENT_GUID;
static const GUID Query = SUNXI_PEP_PWM2_QUERY_GUID;
static const GUID Enroll = SUNXI_PEP_PWM2_ENROLL_GUID;
static const GUID Disarm = SUNXI_PEP_PWM2_DISARM_GUID;
static const GUID FaultCode = SUNXI_PEP_PWM2_CLOCK_FAULT_GUID;
static EVT_WDF_WORKITEM FaultWorker;
static EVT_WDFDEVICE_WDM_POST_PO_FX_REGISTER_DEVICE PostRegister;
static EVT_WDFDEVICE_WDM_PRE_PO_FX_UNREGISTER_DEVICE PreUnregister;
static PO_FX_COMPONENT_IDLE_STATE_CALLBACK IdleState;
static PO_FX_POWER_CONTROL_CALLBACK PowerControl;
static EVT_WDF_TIMER RetryTimerCallback;

static VOID FaultWorker(WDFWORKITEM item)
{
    WDFDEVICE wdf = (WDFDEVICE)WdfWorkItemGetParentObject(item);
    TraceLoggingWrite(SunxiTrace, "PwmClockFault",
        TraceLoggingNTStatus(STATUS_DEVICE_HARDWARE_ERROR, "Status"));
    WdfDeviceSetFailed(wdf, WdfDeviceFailedNoRestart);
}

VOID PwmClockFault(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    if (!InterlockedExchange(&d->Fault, 1)) WdfWorkItemEnqueue(d->FaultWork);
}

_Use_decl_annotations_
static NTSTATUS PowerControl(PVOID context, LPCGUID code, PVOID in, SIZE_T inSize,
    PVOID out, SIZE_T outSize, PSIZE_T returned)
{
    if (returned) *returned = 0;
    if (!IsEqualGUID(code, &FaultCode)) return STATUS_NOT_SUPPORTED;
    if (in || out || inSize || outSize) return STATUS_INVALID_PARAMETER;
    PwmClockFault((WDFDEVICE)context);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID IdleState(PVOID context, ULONG component, ULONG state)
{
    WDFDEVICE wdf = (WDFDEVICE)context;
    PWM_DEVICE *d = PwmDevice(wdf);
    // Blocking references cover register transactions and running output.
    // F0 is valid during teardown and policy veto; only unexpected F1 is a fault.
    if (component || state > 1 || (state == 1 && (!d->F1Allowed || !d->Enrolled))) {
        if (!d->Fault) PwmClockFault(wdf);
    }
    if (!component) {
        InterlockedExchange(&d->InF0, state == 0);
        // Enrollment found the component still in F1 after the asynchronous
        // AcquireHold; re-run it at passive level now that F0 is reached.
        if (state == 0 && InterlockedExchange(&d->F0EnrollPending, 0) && d->RetryTimer)
            WdfTimerStart(d->RetryTimer, WDF_REL_TIMEOUT_IN_MS(1));
    }
    PoFxCompleteIdleState(d->CallbackHandle, component);
}

// TRUE when component 0 is in F0. Otherwise arms F0EnrollPending so IdleState(0)
// restarts enrollment; the second read closes the race with that callback.
static BOOLEAN ComponentInF0(PWM_DEVICE *d)
{
    if (InterlockedCompareExchange(&d->InF0, 0, 0)) return TRUE;
    InterlockedExchange(&d->F0EnrollPending, 1);
    if (!InterlockedCompareExchange(&d->InF0, 0, 0)) return FALSE;
    InterlockedExchange(&d->F0EnrollPending, 0);
    return TRUE;
}

static NTSTATUS AcquireHold(WDFDEVICE wdf, POHANDLE handle)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    if (!d->WdfHold) {
        NTSTATUS s = WdfDeviceStopIdle(wdf, FALSE);
        if (!NT_SUCCESS(s)) return s;
        d->WdfHold = TRUE;
    }
    if (!d->ComponentHold) {
        // Only D0Entry and PostRegister call this, both on the KMDF power state
        // machine. A blocking activation there deadlocks when the component sits
        // in F1: PoFx delivers the F0 ComponentIdleStateCallback through the same
        // KMDF state machine (bugcheck 0x9F param1=3). Take the reference
        // asynchronously; the I/O paths that need F0 still activate blocking.
        PoFxActivateComponent(handle, 0, 0);
        d->ComponentHold = TRUE;
    }
    TraceLoggingWrite(SunxiTrace, "PwmPowerHold",
        TraceLoggingBoolean(TRUE, "WdfHold"),
        TraceLoggingBoolean(d->ComponentHold, "ComponentHold"),
        TraceLoggingUInt32(1, "Reason"));
    return STATUS_SUCCESS;
}

static VOID ReleaseHold(WDFDEVICE wdf, POHANDLE handle, ULONG reason)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    if (d->ComponentHold) {
        if (!handle) return;
        PoFxIdleComponent(handle, 0, 0);
        d->ComponentHold = FALSE;
    }
    if (d->WdfHold) {
        WdfDeviceResumeIdle(wdf);
        d->WdfHold = FALSE;
    }
    TraceLoggingWrite(SunxiTrace, "PwmPowerHold",
        TraceLoggingBoolean(d->WdfHold, "WdfHold"),
        TraceLoggingBoolean(d->ComponentHold, "ComponentHold"),
        TraceLoggingUInt32(reason, "Reason"));
}

static VOID ReleaseComponentHold(PWM_DEVICE *d, POHANDLE handle, ULONG reason)
{
    if (d->ComponentHold) {
        PoFxIdleComponent(handle, 0, 0);
        d->ComponentHold = FALSE;
    }
    TraceLoggingWrite(SunxiTrace, "PwmPowerHold",
        TraceLoggingBoolean(d->WdfHold, "WdfHold"),
        TraceLoggingBoolean(d->ComponentHold, "ComponentHold"),
        TraceLoggingUInt32(reason, "Reason"));
}

static NTSTATUS QueryPepStatus(POHANDLE handle, SUNXI_PEP_PWM2_STATUS_V1 *status)
{
    const ULONG known = SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL |
        SUNXI_PEP_PWM2_STATUS_ALLOW_F1 | SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED |
        SUNXI_PEP_PWM2_STATUS_IN_D0 | SUNXI_PEP_PWM2_STATUS_ENROLLED |
        SUNXI_PEP_PWM2_STATUS_BACKEND_READY | SUNXI_PEP_PWM2_STATUS_FAULTED |
        SUNXI_PEP_PWM2_STATUS_BLOCKED | SUNXI_PEP_PWM2_STATUS_OWNS_OFF |
        SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED;
    SIZE_T returned = 0;
    RtlZeroMemory(status, sizeof(*status));
    NTSTATUS s = PoFxPowerControl(handle, &Query, NULL, 0, status, sizeof(*status), &returned);
    if (!NT_SUCCESS(s)) return s;
    if (returned != sizeof(*status) || status->Size != sizeof(*status) ||
        status->Version != SUNXI_PEP_PWM2_STATUS_VERSION || status->Reserved ||
        (status->Flags & ~known))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    return STATUS_SUCCESS;
}

static PWM_POLICY_DECISION EvaluateStatus(WDFDEVICE wdf, ULONG flags)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    const ULONG readBackend = SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL |
        SUNXI_PEP_PWM2_STATUS_BACKEND_READY;
    const ULONG hazard = SUNXI_PEP_PWM2_STATUS_FAULTED |
        SUNXI_PEP_PWM2_STATUS_BLOCKED | SUNXI_PEP_PWM2_STATUS_OWNS_OFF;
    const int localInitialD0 = PwmPolicyInitialD0Proof(flags, d->DisableMask,
        d->FxConfigured, d->Candidate, d->InD0, d->PoHandle != NULL,
        d->WdfHold, d->ComponentHold, d->Fault != 0);
    const BOOLEAN pepD0 = (flags & SUNXI_PEP_PWM2_STATUS_IN_D0) != 0;
    const BOOLEAN mayRead = d->InD0 && !d->Fault && (flags & hazard) == 0 &&
        (flags & readBackend) == readBackend &&
        (pepD0 || localInitialD0) &&
        !(d->DisableMask & (SUNXI_PEP_DISABLE_DPM | SUNXI_PEP_DISABLE_PWM2_ENROLL));
    // Not yet in F0: report busy (no MMIO); IdleState(0) re-runs enrollment.
    const BOOLEAN allOff = !mayRead || (ComponentInF0(d) && PwmAllOff(d));
    return PwmPolicyEvaluate(flags, d->DisableMask, d->InD0,
        localInitialD0, allOff, d->Fault != 0);
}

static VOID TraceEnrollment(ULONG stage, NTSTATUS status, ULONG flags,
    ULONG reason, PWM_DEVICE *d)
{
    TraceLoggingWrite(SunxiTrace, "PwmEnrollment",
        TraceLoggingUInt32(stage, "Stage"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingUInt32(flags, "PepFlags"),
        TraceLoggingUInt32(reason, "Reason"),
        TraceLoggingUInt64(d->DisableMask, "LocalDisableMask"),
        TraceLoggingBoolean(d->WdfHold, "WdfHold"),
        TraceLoggingBoolean(d->ComponentHold, "ComponentHold"),
        TraceLoggingBoolean(d->Enrolled, "Enrolled"),
        TraceLoggingBoolean(d->F1Allowed, "F1Allowed"));
}

static VOID ScheduleRetry(WDFDEVICE wdf, NTSTATUS status)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    WDFTIMER timer = d->RetryTimer;
    if (!timer) return;
    if (!PwmPolicyRetryAllowed(d->RetryCount, status == STATUS_DEVICE_NOT_READY,
        TRUE, d->Candidate, d->InD0, d->PoHandle != NULL,
        d->Fault != 0, d->DisableMask)) {
        if (status == STATUS_DEVICE_NOT_READY && d->RetryCount >= SUNXI_PWM2_RETRY_LIMIT)
            TraceLoggingWrite(SunxiTrace, "PwmEnrollmentRetryExhausted",
                TraceLoggingUInt32(d->RetryCount, "Attempts"),
                TraceLoggingNTStatus(status, "Status"));
        return;
    }
    ++d->RetryCount;
    WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(SUNXI_PWM2_RETRY_DELAY_MS));
    TraceLoggingWrite(SunxiTrace, "PwmEnrollmentRetryScheduled",
        TraceLoggingUInt32(d->RetryCount, "Attempt"),
        TraceLoggingUInt32(SUNXI_PWM2_RETRY_DELAY_MS, "DelayMs"),
        TraceLoggingNTStatus(status, "Status"));
}

static VOID StopRetry(WDFDEVICE wdf, ULONG reason)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    if (d->RetryTimer) WdfTimerStop(d->RetryTimer, FALSE);
    d->RetryCount = 0;
    TraceLoggingWrite(SunxiTrace, "PwmEnrollmentRetryStopped",
        TraceLoggingUInt32(reason, "Reason"));
}

NTSTATUS PwmTryEnroll(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    POHANDLE handle = d->PoHandle;
    if (!d->FxConfigured || !d->Candidate || !handle || d->Fault) {
        TraceEnrollment(0, STATUS_DEVICE_NOT_READY, 0, 1, d);
        return STATUS_DEVICE_NOT_READY;
    }

    SUNXI_PEP_PWM2_STATUS_V1 pep;
    NTSTATUS status = QueryPepStatus(handle, &pep);
    if (!NT_SUCCESS(status)) {
        d->F1Allowed = FALSE;
        ScheduleRetry(wdf, status);
        TraceEnrollment(1, status, 0, 4, d);
        return status;
    }

    ULONG flags = pep.Flags;
    PWM_POLICY_DECISION decision = EvaluateStatus(wdf, flags);
    d->Enrolled = (flags & SUNXI_PEP_PWM2_STATUS_ENROLLED) != 0;
    d->EnrollmentMayHaveSucceeded = d->Enrolled;
    switch (decision) {
    case PwmPolicyQuarantine:
        d->F1Allowed = FALSE;
        if (!d->Fault) PwmClockFault(wdf);
        TraceEnrollment(1, STATUS_DEVICE_HARDWARE_ERROR, flags, 5, d);
        return STATUS_DEVICE_HARDWARE_ERROR;
    case PwmPolicyDisabled:
        d->F1Allowed = FALSE;
        StopRetry(wdf, 1);
        TraceEnrollment(1, STATUS_NOT_SUPPORTED, flags, 6, d);
        return STATUS_NOT_SUPPORTED;
    case PwmPolicyWait:
        d->F1Allowed = FALSE;
        ScheduleRetry(wdf, STATUS_DEVICE_NOT_READY);
        TraceEnrollment(1, STATUS_DEVICE_NOT_READY, flags, 7, d);
        return STATUS_DEVICE_NOT_READY;
    case PwmPolicyBusy:
        d->F1Allowed = FALSE;
        TraceEnrollment(1, STATUS_DEVICE_BUSY, flags, 8, d);
        return STATUS_DEVICE_BUSY;
    case PwmPolicyEnroll:
        if ((flags & SUNXI_PEP_PWM2_STATUS_IN_D0) == 0 &&
            (flags & SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED) != 0) {
            SUNXI_PEP_PWM2_ENROLL_V1 enroll = {
                sizeof(enroll), SUNXI_PEP_PWM2_ENROLL_VERSION,
                SUNXI_PEP_PWM2_ENROLL_INITIAL_D0, 0
            };
            status = PoFxPowerControl(handle, &Enroll, &enroll, sizeof(enroll),
                NULL, 0, NULL);
        } else {
            status = PoFxPowerControl(handle, &Enroll, NULL, 0, NULL, 0, NULL);
        }
        if (!NT_SUCCESS(status)) {
            d->F1Allowed = FALSE;
            if (status == STATUS_DEVICE_HARDWARE_ERROR) PwmClockFault(wdf);
            ScheduleRetry(wdf, status);
            TraceEnrollment(2, status, flags, 9, d);
            return status;
        }
        d->Enrolled = TRUE;
        d->EnrollmentMayHaveSucceeded = TRUE;
        status = QueryPepStatus(handle, &pep);
        if (!NT_SUCCESS(status)) {
            d->F1Allowed = FALSE;
            ScheduleRetry(wdf, status);
            TraceEnrollment(3, status, 0, 10, d);
            return status;
        }
        flags = pep.Flags;
        decision = EvaluateStatus(wdf, flags);
        d->Enrolled = (flags & SUNXI_PEP_PWM2_STATUS_ENROLLED) != 0;
        d->EnrollmentMayHaveSucceeded = d->Enrolled;
        if (decision == PwmPolicyEnroll) {
            d->F1Allowed = FALSE;
            ScheduleRetry(wdf, STATUS_DEVICE_NOT_READY);
            TraceEnrollment(3, STATUS_DEVICE_NOT_READY, flags, 11, d);
            return STATUS_DEVICE_NOT_READY;
        }
        break;
    case PwmPolicyHoldF0:
    case PwmPolicyReleaseF1:
        break;
    }

    if (decision == PwmPolicyQuarantine) {
        d->F1Allowed = FALSE;
        if (!d->Fault) PwmClockFault(wdf);
        TraceEnrollment(3, STATUS_DEVICE_HARDWARE_ERROR, flags, 12, d);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (decision == PwmPolicyWait) {
        d->F1Allowed = FALSE;
        ScheduleRetry(wdf, STATUS_DEVICE_NOT_READY);
        TraceEnrollment(3, STATUS_DEVICE_NOT_READY, flags, 13, d);
        return STATUS_DEVICE_NOT_READY;
    }
    if (decision == PwmPolicyDisabled) {
        d->F1Allowed = FALSE;
        StopRetry(wdf, 3);
        TraceEnrollment(3, STATUS_NOT_SUPPORTED, flags, 14, d);
        return STATUS_NOT_SUPPORTED;
    }
    if (decision == PwmPolicyBusy) {
        d->F1Allowed = FALSE;
        TraceEnrollment(3, STATUS_DEVICE_BUSY, flags, 15, d);
        return STATUS_DEVICE_BUSY;
    }

    d->Enrolled = TRUE;
    d->F1Allowed = decision == PwmPolicyReleaseF1;
    StopRetry(wdf, 4);
    if (d->F1Allowed) {
        ReleaseHold(wdf, handle, 2);
        TraceEnrollment(4, STATUS_SUCCESS, flags, 16, d);
    } else {
        TraceEnrollment(4, STATUS_SUCCESS, flags, 17, d);
    }
    return STATUS_SUCCESS;
}

static VOID RetryTimerCallback(WDFTIMER timer)
{
    WDFDEVICE wdf = (WDFDEVICE)WdfTimerGetParentObject(timer);
    PWM_DEVICE *d = PwmDevice(wdf);
    WdfWaitLockAcquire(d->Lock, NULL);
    // A stale tick (e.g. IdleState(0) racing a completed enrollment) must not re-run
    // enrollment once F1 is released: it would read F1 as busy and clear F1Allowed.
    if (d->Enrolled && d->F1Allowed && !d->ComponentHold)
        ;
    else if (d->FxConfigured && d->Candidate && d->InD0 && d->PoHandle && !d->Fault)
        (void)PwmTryEnroll(wdf);
    else
        StopRetry(wdf, 3);
    WdfWaitLockRelease(d->Lock);
}

NTSTATUS PwmEnterPoFxD0(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    if (!d->FxConfigured || !d->PoHandle || !d->InD0) return STATUS_SUCCESS;
    StopRetry(wdf, 5);
    NTSTATUS s = AcquireHold(wdf, d->PoHandle);
    if (!NT_SUCCESS(s)) {
        PwmClockFault(wdf);
        return s;
    }
    (void)PwmTryEnroll(wdf);
    // Provider readiness is asynchronous; keep F0 holds and never fail Start/D0
    // solely because the bounded enrollment retry is still pending.
    return d->Fault ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS;
}

VOID PwmRetryEnrollmentNow(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    StopRetry(wdf, 6);
    if (d->FxConfigured && d->Candidate && d->InD0 && d->PoHandle && !d->Fault)
        (void)PwmTryEnroll(wdf);
}

BOOLEAN PwmDisarm(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    StopRetry(wdf, 4);
    if (d->Fault) return FALSE;
    if (!PwmPolicyNeedsDisarm(d->Enrolled, d->EnrollmentMayHaveSucceeded)) return TRUE;
    if (!d->PoHandle) {
        d->F1Allowed = FALSE;
        PwmClockFault(wdf);
        TraceEnrollment(5, STATUS_INVALID_DEVICE_STATE, 0, 10, d);
        return FALSE;
    }
    NTSTATUS status = PoFxPowerControl(d->PoHandle, &Disarm, NULL, 0, NULL, 0, NULL);
    if (!NT_SUCCESS(status)) {
        d->F1Allowed = FALSE;
        PwmClockFault(wdf);
        TraceEnrollment(5, status, 0, 11, d);
        return FALSE;
    }
    d->Enrolled = FALSE;
    d->EnrollmentMayHaveSucceeded = FALSE;
    d->F1Allowed = FALSE;
    TraceEnrollment(5, STATUS_SUCCESS, 0, 12, d);
    return TRUE;
}

_Use_decl_annotations_
static NTSTATUS PostRegister(WDFDEVICE wdf, POHANDLE handle)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    WdfWaitLockAcquire(d->Lock, NULL);
    d->PoHandle = handle;
    d->CallbackHandle = handle;
    InterlockedExchange(&d->InF0, 1); // PoFx registers every component in F0.
    InterlockedExchange(&d->F0EnrollPending, 0);
    NTSTATUS s = PwmEnterPoFxD0(wdf);
    if (NT_SUCCESS(s) && d->Fault) s = STATUS_DEVICE_HARDWARE_ERROR;
    TraceLoggingWrite(SunxiTrace, "PwmPoFxPostRegister",
        TraceLoggingNTStatus(s, "Status"),
        TraceLoggingUInt32(d->FxConfigured, "FxConfigured"),
        TraceLoggingBoolean(d->Candidate, "Candidate"));
    WdfWaitLockRelease(d->Lock);
    return s;
}

VOID PwmReleaseActiveHold(WDFDEVICE wdf, POHANDLE handle, ULONG reason)
{
    ReleaseHold(wdf, handle, reason);
}

VOID PwmReleaseIdleHold(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    if (d->WdfHold) {
        WdfDeviceResumeIdle(wdf);
        d->WdfHold = FALSE;
        TraceLoggingWrite(SunxiTrace, "PwmPowerHold",
            TraceLoggingBoolean(FALSE, "WdfHold"),
            TraceLoggingBoolean(d->ComponentHold, "ComponentHold"),
            TraceLoggingUInt32(5, "Reason"));
    }
}

_Use_decl_annotations_
static VOID PreUnregister(WDFDEVICE wdf, POHANDLE handle)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    WdfWaitLockAcquire(d->Lock, NULL);
    BOOLEAN safe = PwmDisarm(wdf);
    if (safe) ReleaseHold(wdf, handle, 3);
    else {
        // Keep the independent WDF D0 hold; PoFx is about to invalidate its handle.
        ReleaseComponentHold(d, handle, 4);
        d->InD0 = FALSE;
        TraceLoggingWrite(SunxiTrace, "PwmQuarantine",
            TraceLoggingUInt32(1, "Reason"),
            TraceLoggingBoolean(d->WdfHold, "WdfHold"),
            TraceLoggingBoolean(d->ComponentHold, "ComponentHold"));
        if (!d->Mmio.Base) PwmReleaseIdleHold(wdf);
    }
    d->Candidate = FALSE;
    d->PoHandle = NULL;
    InterlockedExchange(&d->InF0, 0);
    InterlockedExchange(&d->F0EnrollPending, 0);
    WdfWaitLockRelease(d->Lock);
}

NTSTATUS PwmConfigureFx(WDFDEVICE wdf)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = wdf;
    WDF_WORKITEM_CONFIG work;
    WDF_WORKITEM_CONFIG_INIT(&work, FaultWorker);
    work.AutomaticSerialization = FALSE;
    NTSTATUS s = WdfWorkItemCreate(&work, &attr, &d->FaultWork);
    if (!NT_SUCCESS(s)) return s;
    WDF_TIMER_CONFIG timerConfig;
    WDF_TIMER_CONFIG_INIT(&timerConfig, RetryTimerCallback);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES timerAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    timerAttributes.ParentObject = wdf;
    timerAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    s = WdfTimerCreate(&timerConfig, &timerAttributes, &d->RetryTimer);
    if (!NT_SUCCESS(s)) return s;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle, IdleCannotWakeFromS0);
    idle.IdleTimeoutType = SystemManagedIdleTimeout;
    s = WdfDeviceAssignS0IdleSettings(wdf, &idle);
    if (!NT_SUCCESS(s)) return s;
    PO_FX_COMPONENT_IDLE_STATE states[2] = {
        {0, 0, PO_FX_UNKNOWN_POWER},
        {SUNXI_PEP_PWM2_F1_LATENCY, SUNXI_PEP_PWM2_F1_RESIDENCY, PO_FX_UNKNOWN_POWER}
    };
    PO_FX_COMPONENT component = {0};
    component.Id = ComponentId;
    component.IdleStateCount = RTL_NUMBER_OF(states);
    component.IdleStates = states;
    WDF_POWER_FRAMEWORK_SETTINGS fx;
    WDF_POWER_FRAMEWORK_SETTINGS_INIT(&fx);
    fx.Component = &component;
    fx.ComponentIdleStateCallback = IdleState;
    fx.PowerControlCallback = PowerControl;
    fx.PoFxDeviceContext = wdf;
    fx.DirectedPoFxEnabled = WdfFalse;
    fx.EvtDeviceWdmPostPoFxRegisterDevice = PostRegister;
    fx.EvtDeviceWdmPrePoFxUnregisterDevice = PreUnregister;
    return WdfDeviceWdmAssignPowerFrameworkSettings(wdf, &fx);
}

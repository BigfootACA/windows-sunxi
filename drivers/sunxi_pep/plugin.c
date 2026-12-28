/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pep_internal.h"
#include "feature_policy.h"
#include "pep_pwm2_contract.h"
#include "ppm.h"

DEVICE_TABLE *PepDevices;
PEP_KERNEL_INFORMATION PepKernel;
KSPIN_LOCK PepStateLock;
static ULONG_PTR NextToken;
ULONGLONG PepDisableMask;
BOOLEAN PepClockRemoved;

static const GUID Pwm2QueryCode = SUNXI_PEP_PWM2_QUERY_GUID;
static const GUID Pwm2EnrollCode = SUNXI_PEP_PWM2_ENROLL_GUID;
static const GUID Pwm2DisarmCode = SUNXI_PEP_PWM2_DISARM_GUID;

typedef enum { PwmNoControl, PwmQuery, PwmEnroll, PwmDisarm } PWM_CONTROL;
typedef struct {
    PWM_CONTROL Operation;
    ULONG Flags;
    ULONG Clock;
    BOOLEAN ReadClock;
    BOOLEAN InitialD0Request;
    ULONG D0ProofSource;
} PWM_CONTROL_TRACE;

C_ASSERT(sizeof(SUNXI_PEP_PWM2_STATUS_V1) == 16);
C_ASSERT(sizeof(SUNXI_PEP_PWM2_ENROLL_V1) == 16);

/* PoFx gets pointers to immutable provider-owned records. Never recycle a
   published record for a different registration. Exhaustion stays all-on. */
static PEP_WORK_INFORMATION WorkRecords[64][2];
static ULONG WorkSlot;

unsigned PepReadClock(void *context)
{
    return READ_REGISTER_ULONG((PULONG)context);
}

static void WriteClock(void *context, unsigned value)
{
    WRITE_REGISTER_ULONG((PULONG)context, value);
}

SUNXI_GATE_IO PepClockIo(const MANAGED_DEVICE *device)
{
    const GATE_PROFILE *profile = device->Profile;
    SUNXI_GATE_IO io = {device->Clock, profile ? profile->GateBit : 0,
                       profile ? profile->RequiredBits : 0, PepReadClock, WriteClock};
    return io;
}

/* Fx rows speak the PWM power-control contract; Dx rows gate on D-state only. */
BOOLEAN PepIsFx(const MANAGED_DEVICE *device)
{
    return device->Profile && device->Profile->Mode == SUNXI_GATE_MODE_FX;
}

BOOLEAN PepIsDx(const MANAGED_DEVICE *device)
{
    return device->Profile && device->Profile->Mode == SUNXI_GATE_MODE_DX;
}

/* PepDevices is immutable after PEP registration; mutable fields require PepStateLock. */
static MANAGED_DEVICE *Find(PCUNICODE_STRING id)
{
    WCHAR path[MAX_PATH_CHARS];
    if (!CanonicalPath(id, path))
        return NULL;
    for (ULONG i = 0; i < PepDevices->Count; ++i)
        if (!wcscmp(path, PepDevices->Items[i].Path))
            return &PepDevices->Items[i];
    return NULL;
}

static MANAGED_DEVICE *Active(PEPHANDLE token)
{
    if (token)
        for (ULONG i = 0; i < PepDevices->Count; ++i)
            if (PepDevices->Items[i].Token == token)
                return &PepDevices->Items[i];
    return NULL;
}

static BOOLEAN CheckRegistration(const MANAGED_DEVICE *device,
                                 const PEP_REGISTER_DEVICE_V2 *registration)
{
    const PEP_DEVICE_REGISTER_V2 *source = registration->Register;
    if (!source || !registration->KernelHandle || source->ComponentCount != device->Components)
        return FALSE;
    for (ULONG i = 0; i < source->ComponentCount; ++i) {
        const PEP_COMPONENT_V2 *component = source->Components[i];
        if (!component || !component->IdleStates ||
            component->IdleStateCount != (PepIsFx(device) ? 2u : 1u))
            return FALSE;

        if (PepIsFx(device) &&
            (component->DeepestWakeableIdleState != 0 ||
             !RtlEqualMemory(&component->Id, device->Profile->Component, sizeof(GUID)) ||
             component->IdleStates[0].TransitionLatency != 0 ||
             component->IdleStates[0].ResidencyRequirement != 0 ||
             component->IdleStates[0].NominalPower != PO_FX_UNKNOWN_POWER ||
             component->IdleStates[1].NominalPower != PO_FX_UNKNOWN_POWER ||
             component->IdleStates[1].TransitionLatency != device->Profile->F1Latency ||
             component->IdleStates[1].ResidencyRequirement != device->Profile->F1Residency))
            return FALSE;
    }
    return TRUE;
}

BOOLEAN PepCanAccessClock(const MANAGED_DEVICE *device)
{
    /* Turning a Dx row's bus gate back on is safe in any device state. */
    return device->Clock && !PepClockRemoved &&
        (PepIsDx(device) || device->Gate.D0 || device->D0ExitPending);
}

/* PepStateLock serializes the one-shot proof, explicit Dx and resource lifetime. */
static BOOLEAN CanProveInitialD0(const MANAGED_DEVICE *device)
{
    return device->D0Proof == SunxiD0ProofPending && device->Gate.Started &&
        !device->Gate.D0 && !device->D0ExitPending && !device->Gate.Enrolled &&
        !device->Gate.OwnsOff && !device->Gate.RestorePending && !device->Gate.Faulted &&
        !device->Gate.Blocked && device->Clock && !PepClockRemoved &&
        !(PepDisableMask & (SUNXI_PEP_DISABLE_DPM | SUNXI_PEP_DISABLE_PWM2_ENROLL));
}

void PepForgetInitialD0(MANAGED_DEVICE *device)
{
    if (device->D0Proof == SunxiD0ProofClient)
        device->Gate.D0 = FALSE;
    device->D0Proof = SunxiD0ProofUnavailable;
}

static BOOLEAN CanSendFault(const MANAGED_DEVICE *device)
{
    return device->Token && (device->Gate.Started || device->ControlReceived);
}

static void RequestFaultIfReady(MANAGED_DEVICE *device, BOOLEAN *request)
{
    if (device->Gate.FaultPending && !device->FaultWorkerRequested && CanSendFault(device)) {
        device->FaultWorkerRequested = TRUE;
        *request = TRUE;
    }
}

void PepEnterFault(MANAGED_DEVICE *device, BOOLEAN *request)
{
    PepForgetInitialD0(device);
    (void)PepGateQueueFault(&device->Gate);
    RequestFaultIfReady(device, request);
}

static BOOLEAN HandleFx(PEP_NOTIFY_COMPONENT_IDLE_STATE *notification, BOOLEAN *request,
                        SUNXI_GATE_RESULT *trace)
{
    MANAGED_DEVICE *device = Active(notification->DeviceHandle);
    notification->Completed = FALSE;
    if (!device || notification->Component >= device->Components ||
        notification->IdleState > (PepIsFx(device) ? 1u : 0u))
        return FALSE;

    if (!PepIsFx(device)) {
        notification->Completed = TRUE;
        return TRUE;
    }

    if (device->Gate.Faulted) {
        // The idle ABI cannot report failure. Leave it unconfirmed and notify
        // the function driver rather than acknowledge an unverified clock.
        RequestFaultIfReady(device, request);
        return TRUE;
    }

    if (notification->IdleState == 1 && !device->Gate.OwnsOff &&
        ((PepDisableMask & SUNXI_PEP_DISABLE_PWM2_F1) || !device->Gate.Enrolled ||
         !device->Gate.Started || !device->Gate.D0 || device->Gate.Blocked || !device->Clock)) {
        // This is only a logical state; the optional physical gate remains on.
        notification->Completed = TRUE;
        return TRUE;
    }

    SUNXI_GATE_IO io = PepClockIo(device);
    if (!PepCanAccessClock(device))
        io.Context = NULL;
    SUNXI_GATE_RESULT result = PepGateTransition(&device->Gate, &io,
        notification->IdleState, notification->DriverNotified);
    *trace = result;
    switch (result) {
    case SunxiGateComplete:
    case SunxiGateUnchanged:
        notification->Completed = TRUE;
        return TRUE;
    case SunxiGateRecover:
        if (PepGateQueueRestore(&device->Gate))
            *request = TRUE;
        return TRUE;
    case SunxiGateFault:
        PepEnterFault(device, request);
        return TRUE;
    case SunxiGateRefused:
        // A failed F1 clear can leave the controller safely on. An unsafe
        // F0 post-notification must never be reported as completed.
        notification->Completed = notification->IdleState == 1 && !device->Gate.OwnsOff;
        return TRUE;
    }
    return FALSE;
}

static SUNXI_GATE_WORK HandleWork(PEP_WORK *work)
{
    work->NeedWork = FALSE;
    work->WorkInformation = NULL;
    for (ULONG i = 0; i < PepDevices->Count; ++i) {
        MANAGED_DEVICE *device = &PepDevices->Items[i];
        if (!device->Token || !PepIsFx(device))
            continue;
        SUNXI_GATE_IO io = PepClockIo(device);
        if (!PepCanAccessClock(device))
            io.Context = NULL;
        SUNXI_GATE_WORK result = PepGateNextWork(&device->Gate, &io);
        switch (result) {
        case SunxiGateIdleComplete:
            work->WorkInformation = device->RestoreInfo;
            break;
        case SunxiGateClockFault:
            PepForgetInitialD0(device);
            if (!CanSendFault(device)) {
                device->Gate.FaultPending = TRUE;
                device->Gate.FaultIssued = FALSE;
                continue;
            }
            device->FaultWorkerRequested = FALSE;
            work->WorkInformation = device->FaultInfo;
            break;
        case SunxiGateNoWork:
            continue;
        }
        work->NeedWork = TRUE;
        return result;
    }
    return SunxiGateNoWork;
}

/* PepStateLock held. D-state profile: the device's own D0/Dx IRPs bracket every
   register access, so the bus gate may be off exactly while it sits in Dx.
   D0 pre-notification comes before the D0 IRP reaches the driver; Dx
   post-notification after the driver finished its D0Exit. */
static VOID DxPower(MANAGED_DEVICE *device, const PEP_DEVICE_POWER_STATE *notification)
{
    SUNXI_GATE_IO io = PepClockIo(device);
    SUNXI_GATE_RESULT result = SunxiGateUnchanged;
    if (!device->Clock || PepClockRemoved)
        io.Context = NULL;

    if (notification->PowerState == PowerDeviceD0) {
        if (!notification->Complete) {
            if (device->Gate.OwnsOff) {
                result = io.Context ? PepGateRestore(&device->Gate, &io) : SunxiGateRecover;
                if (result == SunxiGateRecover)
                    device->Gate.Blocked = TRUE;
            }
        } else {
            device->Gate.D0 = TRUE;
        }
    } else {
        device->Gate.D0 = FALSE;
        if (notification->Complete && !(PepDisableMask & SUNXI_PEP_DISABLE_DPM))
            result = PepGateDxOff(&device->Gate, &io);
    }
    if (result != SunxiGateUnchanged)
        TraceLoggingWrite(SunxiTrace, "DxClockTransition",
            TraceLoggingUInt32(device->Profile->Uid, "Uid"),
            TraceLoggingString(device->Profile->ResourceId, "Resource"),
            TraceLoggingUInt32((ULONG)notification->PowerState - 1, "Dx"),
            TraceLoggingBoolean(notification->Complete, "Complete"),
            TraceLoggingUInt32(result, "Result"),
            TraceLoggingHexUInt32(io.Context ? PepReadClock(device->Clock) : MAXULONG, "ClockWord"));
}

static BOOLEAN DevicePower(const PEP_DEVICE_POWER_STATE *notification, BOOLEAN *request)
{
    MANAGED_DEVICE *device = Active(notification->DeviceHandle);
    if (!device)
        return FALSE;
    if (!device->Profile)
        return TRUE;
    if (PepIsDx(device)) {
        DxPower(device, notification);
        return TRUE;
    }

    if (notification->PowerState == PowerDeviceD0) {
        if (notification->Complete) {
            PepForgetInitialD0(device);
            device->D0ExitPending = FALSE;
            device->Gate.D0 = TRUE;
        } else {
            if (device->D0Proof == SunxiD0ProofClient) {
                device->Gate.Enrolled = FALSE;
                SUNXI_GATE_IO io = PepClockIo(device);
                if (device->Gate.OwnsOff &&
                    (!PepCanAccessClock(device) || PepGateRestore(&device->Gate, &io) == SunxiGateRecover))
                    PepEnterFault(device, request);
            }
            PepForgetInitialD0(device);
        }
    } else {
        // D0 exit is no longer eligible to enroll or gate. Until the
        // completion notification, the function driver may still disarm.
        device->D0ExitPending = !notification->Complete &&
            (device->Gate.D0 || device->D0ExitPending);
        PepForgetInitialD0(device);
        device->Gate.D0 = FALSE;
        device->Gate.Enrolled = FALSE;
        if (device->Gate.OwnsOff) {
            SUNXI_GATE_IO io = PepClockIo(device);
            if (!PepCanAccessClock(device) || PepGateRestore(&device->Gate, &io) == SunxiGateRecover)
                PepEnterFault(device, request);
        }
    }
    return TRUE;
}

static ULONG PwmStatus(const MANAGED_DEVICE *device)
{
    ULONG flags = 0;
    if (!(PepDisableMask & (SUNXI_PEP_DISABLE_DPM | SUNXI_PEP_DISABLE_PWM2_ENROLL)))
        flags |= SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL;
    if ((flags & SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL) && !(PepDisableMask & SUNXI_PEP_DISABLE_PWM2_F1))
        flags |= SUNXI_PEP_PWM2_STATUS_ALLOW_F1;
    if (device->Gate.Started) flags |= SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED;
    if (device->Gate.D0) flags |= SUNXI_PEP_PWM2_STATUS_IN_D0;
    if (device->Gate.Enrolled) flags |= SUNXI_PEP_PWM2_STATUS_ENROLLED;
    if (device->Clock && !PepClockRemoved) flags |= SUNXI_PEP_PWM2_STATUS_BACKEND_READY;
    if (device->Gate.Faulted) flags |= SUNXI_PEP_PWM2_STATUS_FAULTED;
    if (device->Gate.Blocked) flags |= SUNXI_PEP_PWM2_STATUS_BLOCKED;
    if (device->Gate.OwnsOff) flags |= SUNXI_PEP_PWM2_STATUS_OWNS_OFF;
    if (CanProveInitialD0(device)) flags |= SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED;
    return flags;
}

static const SUNXI_PEP_PWM2_ENROLL_V1 *SnapshotPowerControl(
    const PEP_POWER_CONTROL_REQUEST *request, PWM_CONTROL_TRACE *trace,
    SUNXI_PEP_PWM2_ENROLL_V1 *proof)
{
    // The caller-owned code and input are read at the callback's original IRQL.
    if (request->PowerControlCode) {
        if (RtlEqualMemory(request->PowerControlCode, &Pwm2QueryCode, sizeof(GUID)))
            trace->Operation = PwmQuery;
        else if (RtlEqualMemory(request->PowerControlCode, &Pwm2EnrollCode, sizeof(GUID)))
            trace->Operation = PwmEnroll;
        else if (RtlEqualMemory(request->PowerControlCode, &Pwm2DisarmCode, sizeof(GUID)))
            trace->Operation = PwmDisarm;
    }
    if (trace->Operation == PwmEnroll && request->InBuffer &&
        request->InBufferSize == sizeof(*proof)) {
        RtlCopyMemory(proof, request->InBuffer, sizeof(*proof));
        return proof;
    }
    return NULL;
}

static BOOLEAN PowerControl(PEP_POWER_CONTROL_REQUEST *request, BOOLEAN *work,
    PWM_CONTROL_TRACE *trace, const SUNXI_PEP_PWM2_ENROLL_V1 *proof)
{
    request->BytesReturned = 0;
    request->Status = STATUS_NOT_SUPPORTED;
    if (trace->Operation == PwmNoControl)
        return FALSE;

    MANAGED_DEVICE *device = Active(request->DeviceHandle);
    if (!device || !PepIsFx(device) ||
        !RtlEqualMemory(device->Profile->EnrollControl, &Pwm2EnrollCode, sizeof(GUID)) ||
        !RtlEqualMemory(device->Profile->DisarmControl, &Pwm2DisarmCode, sizeof(GUID)))
        return TRUE;
    device->ControlReceived = TRUE;
    RequestFaultIfReady(device, work);
    trace->Flags = PwmStatus(device);

    if (request->InBuffer || request->InBufferSize) {
        if (!proof || proof->Size != sizeof(*proof) || proof->Version != SUNXI_PEP_PWM2_ENROLL_VERSION ||
            proof->Flags != SUNXI_PEP_PWM2_ENROLL_INITIAL_D0 || proof->Reserved) {
            request->Status = STATUS_INVALID_PARAMETER;
            return TRUE;
        }
        trace->InitialD0Request = TRUE;
    }
    if (trace->Operation == PwmQuery) {
        if (request->OutBufferSize < sizeof(SUNXI_PEP_PWM2_STATUS_V1)) {
            request->BytesReturned = sizeof(SUNXI_PEP_PWM2_STATUS_V1);
            request->Status = STATUS_INSUFFICIENT_RESOURCES;
        } else if (!request->OutBuffer) {
            request->Status = STATUS_INVALID_PARAMETER;
        } else {
            request->BytesReturned = sizeof(SUNXI_PEP_PWM2_STATUS_V1);
            request->Status = STATUS_SUCCESS;
        }
        return TRUE;
    }
    if (request->OutBuffer || request->OutBufferSize) {
        request->Status = STATUS_INVALID_PARAMETER;
        return TRUE;
    }

    if (trace->Operation == PwmEnroll) {
        if (!(trace->Flags & SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL))
            return TRUE;
        if (device->Gate.Faulted) {
            request->Status = STATUS_DEVICE_HARDWARE_ERROR;
            return TRUE;
        }
        if (!device->Clock || PepClockRemoved || device->Gate.Blocked ||
            device->Gate.OwnsOff || (trace->InitialD0Request ?
                !CanProveInitialD0(device) : !device->Gate.D0)) {
            request->Status = STATUS_DEVICE_NOT_READY;
            return TRUE;
        }
    } else {
        device->Gate.Enrolled = FALSE;
        if (device->D0Proof == SunxiD0ProofPending)
            PepForgetInitialD0(device);
        trace->Flags = PwmStatus(device);
        if (!PepCanAccessClock(device)) {
            PepForgetInitialD0(device);
            request->Status = device->Gate.Faulted || device->Gate.OwnsOff ?
                STATUS_DEVICE_HARDWARE_ERROR : STATUS_DEVICE_NOT_READY;
            return TRUE;
        }
        SUNXI_GATE_IO io = PepClockIo(device);
        if (PepGateRestore(&device->Gate, &io) == SunxiGateRecover) {
            PepEnterFault(device, work);
            trace->Flags = PwmStatus(device);
            request->Status = STATUS_DEVICE_HARDWARE_ERROR;
            return TRUE;
        }
    }

    ULONG expected = device->Profile->GateBit | device->Profile->RequiredBits;
    trace->Clock = PepReadClock(device->Clock);
    trace->ReadClock = TRUE;
    if (trace->Clock == MAXULONG || (trace->Clock & expected) != expected) {
        PepEnterFault(device, work);
        trace->Flags = PwmStatus(device);
        request->Status = STATUS_DEVICE_HARDWARE_ERROR;
        return TRUE;
    }
    if (trace->Operation == PwmEnroll) {
        if (trace->InitialD0Request) {
            device->Gate.D0 = TRUE;
            device->D0Proof = SunxiD0ProofClient;
        }
        device->Gate.Enrolled = TRUE;
        trace->D0ProofSource = device->D0Proof == SunxiD0ProofClient ? 2u : 1u;
    } else {
        PepForgetInitialD0(device);
    }
    trace->Flags = PwmStatus(device);
    request->Status = STATUS_SUCCESS;
    return TRUE;
}

/* PepStateLock held. */
static ULONG DeviceUid(PEPHANDLE handle)
{
    const MANAGED_DEVICE *device = Active(handle);
    return device && device->Profile ? device->Profile->Uid : MAXULONG;
}

BOOLEAN PepNotify(ULONG notification, PVOID data)
{
    BOOLEAN accepted = FALSE;
    BOOLEAN request = FALSE;
    SUNXI_GATE_RESULT gateTrace = SunxiGateUnchanged;
    SUNXI_GATE_WORK workTrace = SunxiGateNoWork;
    PWM_CONTROL_TRACE controlTrace = {0};
    ULONG traceUid = MAXULONG;
    KIRQL irql;
    const KIRQL currentIrql = KeGetCurrentIrql();
    if (!data || currentIrql > DISPATCH_LEVEL)
        return FALSE;

    MANAGED_DEVICE *matched = NULL;
    if (notification == PEP_DPM_PREPARE_DEVICE ||
        notification == PEP_DPM_ABANDON_DEVICE ||
        notification == PEP_DPM_REGISTER_DEVICE) {
        PCUNICODE_STRING id;
        const PEP_REGISTER_DEVICE_V2 *registration = NULL;
        if (currentIrql != PASSIVE_LEVEL)
            return FALSE;
        if (notification == PEP_DPM_PREPARE_DEVICE)
            id = ((PEP_PREPARE_DEVICE *)data)->DeviceId;
        else if (notification == PEP_DPM_ABANDON_DEVICE)
            id = ((PEP_ABANDON_DEVICE *)data)->DeviceId;
        else {
            registration = data;
            if (!registration->Register || !registration->KernelHandle)
                return FALSE;
            id = registration->DeviceId;
        }
        if (!id || !id->Buffer || !id->Length || id->Length % sizeof(WCHAR) ||
            id->Length > id->MaximumLength)
            return FALSE;
        matched = Find(id);
        if (!matched) {
            /* Processor devices belong to the PPM half of this plug-in. */
            if (notification == PEP_DPM_PREPARE_DEVICE && PpmPrepareDevice(data))
                return TRUE;
            if (notification == PEP_DPM_ABANDON_DEVICE && PpmAbandonDevice(data))
                return TRUE;
            if (registration && PpmRegisterDevice(data))
                return TRUE;
        }
        if (registration && matched && !CheckRegistration(matched, registration))
            matched = NULL;
    }
    /* PPM handles are aligned pointers into Cpus[]; DPM tokens are small
       integers, so PpmUnregisterDevice validates under CpuLock without a
       lockless read of PepDevices->Items[].Token. */
    if (notification == PEP_DPM_UNREGISTER_DEVICE && PpmUnregisterDevice(data))
        return TRUE;
    SUNXI_PEP_PWM2_ENROLL_V1 proof;
    const SUNXI_PEP_PWM2_ENROLL_V1 *proofSnapshot = NULL;
    if (notification == PEP_DPM_POWER_CONTROL_REQUEST)
        proofSnapshot = SnapshotPowerControl(data, &controlTrace, &proof);
    KeAcquireSpinLock(&PepStateLock, &irql);
    switch (notification) {
    case PEP_DPM_PREPARE_DEVICE: {
        PEP_PREPARE_DEVICE *n = data;
        n->DeviceAccepted = matched && (!matched->Profile ||
            (matched->Clock && !matched->Gate.Blocked && !matched->Gate.Faulted && !matched->Gate.OwnsOff));
        if (n->DeviceAccepted)
            matched->Prepared = TRUE;
        accepted = TRUE;
        break;
    }
    case PEP_DPM_ABANDON_DEVICE: {
        PEP_ABANDON_DEVICE *n = data;
        n->DeviceAccepted = matched && matched->Prepared && !matched->Token;
        if (n->DeviceAccepted)
            matched->Prepared = FALSE;
        accepted = TRUE;
        break;
    }
    case PEP_DPM_REGISTER_DEVICE: {
        PEP_REGISTER_DEVICE_V2 *n = data;
        MANAGED_DEVICE *device = matched;
        n->DeviceAccepted = PepDeviceNotAccepted;
        n->DeviceHandle = NULL;
        accepted = TRUE;
        if (!device || !device->Prepared || device->Token || device->Gate.Blocked ||
            NextToken == MAXULONG_PTR ||
            (device->Profile && !device->Clock) ||
            (PepIsFx(device) && (!PepKernel.RequestWorker || WorkSlot >= RTL_NUMBER_OF(WorkRecords))))
            break;
        device->Token = (PEPHANDLE)++NextToken;
        device->KernelHandle = n->KernelHandle;
        device->ControlReceived = FALSE;
        device->FaultWorkerRequested = FALSE;
        device->D0ExitPending = FALSE;
        if (PepIsFx(device)) {
            PEP_WORK_INFORMATION *records = WorkRecords[WorkSlot++];
            records[0].WorkType = PepWorkCompleteIdleState;
            records[0].CompleteIdleState.DeviceHandle = n->KernelHandle;
            records[0].CompleteIdleState.Component = 0;
            records[1].WorkType = PepWorkRequestPowerControl;
            records[1].PowerControl.DeviceHandle = n->KernelHandle;
            records[1].PowerControl.PowerControlCode = device->Profile->FaultControl;
            records[1].PowerControl.RequestContext = device->Token;
            device->RestoreInfo = &records[0];
            device->FaultInfo = &records[1];
        }
        // Only a completed Dx notification or the bound driver can prove D0.
        device->Gate.D0 = FALSE;
        device->D0Proof = PepIsFx(device) ? SunxiD0ProofPending : SunxiD0ProofUnavailable;
        n->DeviceHandle = device->Token;
        n->DeviceAccepted = PepDeviceAccepted;
        break;
    }
    case PEP_DPM_UNREGISTER_DEVICE: {
        MANAGED_DEVICE *device = Active(((PEP_UNREGISTER_DEVICE *)data)->DeviceHandle);
        if (!device)
            break;
        SUNXI_GATE_IO io = PepClockIo(device);
        if (device->Gate.OwnsOff &&
            (!PepCanAccessClock(device) || PepGateRestore(&device->Gate, &io) == SunxiGateRecover))
            device->Gate.Blocked = TRUE;
        PepForgetInitialD0(device);
        PepGateRetire(&device->Gate);
        device->Token = NULL;
        device->KernelHandle = NULL;
        device->ControlReceived = FALSE;
        device->FaultWorkerRequested = FALSE;
        device->D0ExitPending = FALSE;
        device->RestoreInfo = NULL;
        device->FaultInfo = NULL;
        accepted = TRUE;
        break;
    }
    case PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE:
        traceUid = DeviceUid(((PEP_NOTIFY_COMPONENT_IDLE_STATE *)data)->DeviceHandle);
        accepted = HandleFx(data, &request, &gateTrace);
        break;
    case PEP_DPM_DEVICE_POWER_STATE:
        accepted = DevicePower(data, &request);
        break;
    case PEP_DPM_REGISTER_DEBUGGER: {
        MANAGED_DEVICE *device = Active(((PEP_REGISTER_DEBUGGER *)data)->DeviceHandle);
        if (!device)
            break;
        device->Gate.Blocked = TRUE;
        SUNXI_GATE_IO io = PepClockIo(device);
        if (device->Gate.OwnsOff &&
            (!PepCanAccessClock(device) || PepGateRestore(&device->Gate, &io) == SunxiGateRecover))
            PepEnterFault(device, &request);
        accepted = TRUE;
        break;
    }
    case PEP_DPM_DEVICE_STARTED: {
        MANAGED_DEVICE *device = Active(((PEP_DEVICE_STARTED *)data)->DeviceHandle);
        if (device) {
            device->Gate.Started = TRUE;
            RequestFaultIfReady(device, &request);
            accepted = TRUE;
        }
        break;
    }
    case PEP_DPM_WORK:
        workTrace = HandleWork(data);
        accepted = TRUE;
        break;
    case PEP_DPM_POWER_CONTROL_REQUEST:
        traceUid = DeviceUid(((PEP_POWER_CONTROL_REQUEST *)data)->DeviceHandle);
        accepted = PowerControl(data, &request, &controlTrace, proofSnapshot);
        break;
    case PEP_DPM_POWER_CONTROL_COMPLETE: {
        PEP_POWER_CONTROL_COMPLETE *n = data;
        MANAGED_DEVICE *device = Active(n->DeviceHandle);
        accepted = device && PepIsFx(device) && n->PowerControlCode &&
            RtlEqualMemory(n->PowerControlCode, device->Profile->FaultControl, sizeof(GUID)) &&
            n->RequestContext == device->Token && device->Gate.FaultIssued;
        break;
    }
    }
    KeReleaseSpinLock(&PepStateLock, irql);
    if (controlTrace.Operation != PwmNoControl) {
        const PEP_POWER_CONTROL_REQUEST *control = data;
        if (controlTrace.Operation == PwmQuery && control->Status == STATUS_SUCCESS) {
            const SUNXI_PEP_PWM2_STATUS_V1 reply = {
                sizeof(SUNXI_PEP_PWM2_STATUS_V1), SUNXI_PEP_PWM2_STATUS_VERSION, controlTrace.Flags, 0
            };
            // Respect the original callback IRQL for the caller-owned buffer.
            RtlCopyMemory(control->OutBuffer, &reply, sizeof(reply));
        }
        TraceLoggingWrite(SunxiTrace, "Pwm2PowerControl",
            TraceLoggingUInt32(traceUid, "Uid"),
            TraceLoggingUInt32((ULONG)controlTrace.Operation, "Operation"),
            TraceLoggingNTStatus(control->Status, "Status"),
            TraceLoggingBoolean(control->Status == STATUS_SUCCESS, "Accepted"),
            TraceLoggingUInt32(controlTrace.Flags, "Flags"),
            TraceLoggingUInt64(PepDisableMask, "DisableMask"),
            TraceLoggingBoolean(controlTrace.ReadClock, "ClockRead"),
            TraceLoggingUInt32(controlTrace.Clock, "ClockWord"),
            TraceLoggingBoolean(controlTrace.InitialD0Request, "InitialD0Request"),
            // 1 = completed PoFx Dx notification, 2 = device-driver proof.
            TraceLoggingUInt32(controlTrace.D0ProofSource, "D0ProofSource"),
            TraceLoggingUInt64(control->BytesReturned, "BytesReturned"));
    }
    if (notification == PEP_DPM_REGISTER_DEVICE && matched && matched->Profile) {
        const PEP_REGISTER_DEVICE_V2 *n = data;
        TraceLoggingWrite(SunxiTrace, "PepDeviceRegister",
            TraceLoggingUInt32(matched->Profile->Uid, "Uid"),
            TraceLoggingString(matched->Profile->ResourceId, "Resource"),
            TraceLoggingUInt32(n->Register->ComponentCount, "Components"),
            TraceLoggingBoolean(n->DeviceAccepted == PepDeviceAccepted, "Accepted"));
    }
    if (gateTrace != SunxiGateUnchanged && gateTrace != SunxiGateRefused) {
        const PEP_NOTIFY_COMPONENT_IDLE_STATE *fx = data;
        TraceLoggingWrite(SunxiTrace, "Pwm2ClockTransition",
            TraceLoggingUInt32(traceUid, "Uid"),
            TraceLoggingUInt32(fx->IdleState, "Fx"),
            TraceLoggingUInt32(gateTrace, "Result"));
    }
    if (workTrace != SunxiGateNoWork)
        TraceLoggingWrite(SunxiTrace, "Pwm2ClockRecovery",
            TraceLoggingUInt32(workTrace, "Result"));
    if (request)
        PepKernel.RequestWorker(PepKernel.Plugin);
    return accepted;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_watchdog: the Allwinner SoC watchdog (A733 WDT v103, ACPI RADXA020)
 * as a system-hang watchdog.
 *
 * In D0 the watchdog counts in whole-system-reset mode and a timer DPC
 * restarts it every TimeoutSeconds / 4. When the kernel stops running
 * timer DPCs (a hard hang, a bus lock-up, a CPU spinning at raised IRQL on
 * a single-core path) the board resets. During a bugcheck the dump I/O
 * callback keeps it fed, so a crash dump is written in full; after the dump
 * the watchdog either resets the board (ResetAfterBugcheck = 1, default) or
 * is stopped so the bugcheck screen stays.
 *
 * Off when:
 *  - Parameters\Enabled = 0 (or CONFIGURE Enable = 0),
 *  - a kernel debugger is enabled and Parameters\ArmWithDebugger = 0: a
 *    debugger break stops every CPU and the watchdog would reset the board
 *    under the debugger,
 *  - the device leaves D0 (system shutdown included: PSCI SYSTEM_OFF must
 *    not turn into a reset).
 *
 * The register block is shared with firmware: EFI ResetSystem
 * (SunxiWdtResetSystemLib) disables the watchdog and resets through
 * WDT_SRST, which is fine while this driver has it armed.
 *
 * Registers: A733 User Manual 8.3.6 (WDT v103). Every write to CFG and
 * MODE carries the key 0x16AA in bits 31:16; CTRL restarts the counter with
 * key 0xA57 in bits 12:1 and bit 0 set.
 */
#include "../../lib/sunxi_common/sunxi_common.h"
#include <initguid.h>
#include "sunxi_watchdog_ioctl.h"

#define WDT_CTRL            0x0C
#define WDT_CTRL_RESTART    ((0xA57u << 1) | 1u)
#define WDT_CFG             0x10
#define WDT_CFG_DCXO_750    0x100u              // count DCXO / 750
#define WDT_CFG_SYSTEM      0x1u                // expiry resets the whole system
#define WDT_MODE            0x14
#define WDT_MODE_ENABLE     0x1u
#define WDT_MODE_INTERVAL   0xF0u
#define WDT_KEY             0x16AA0000u
#define WDT_REGS            0x20

#define DEFAULT_TIMEOUT_S   16
#define MAX_HEARTBEAT_S     3600

// MODE bits 7:4 -> seconds (code 0 = 0.5 s is not used).
static const struct { UCHAR Seconds, Code; } Intervals[] = {
    {1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}, {6, 6}, {8, 7}, {10, 8}, {12, 9}, {14, 10}, {16, 11}
};

typedef struct {
    SUNXI_MMIO Mmio;
    WDFTIMER Timer;
    KSPIN_LOCK Lock;
    // policy
    BOOLEAN Enabled, ArmWithDebugger, ResetAfterBugcheck;
    ULONG TimeoutSeconds, Code, FeedMs;
    // state (Lock)
    BOOLEAN InD0, Armed, TimerRunning, Starving, HeartbeatMissed;
    ULONG Reason;
    WDFFILEOBJECT HeartbeatOwner;
    ULONG HeartbeatSeconds;
    ULONGLONG HeartbeatDeadline;
    ULONGLONG FeedCount, LastFeed;
    // bugcheck
    KBUGCHECK_REASON_CALLBACK_RECORD DumpIoRecord;
    KBUGCHECK_CALLBACK_RECORD BugcheckRecord;
    BOOLEAN DumpIoRegistered, BugcheckRegistered;
} WDT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WDT, Wdt)

static VOID PickInterval(WDT *w, ULONG seconds)
{
    ULONG i = 0;
    while (i + 1 < RTL_NUMBER_OF(Intervals) && Intervals[i].Seconds < seconds) ++i;
    w->TimeoutSeconds = Intervals[i].Seconds;
    w->Code = Intervals[i].Code;
    w->FeedMs = w->TimeoutSeconds * 1000 / 4;
}

static ULONG ReadReg(WDT *w, ULONG offset)
{
    ULONG value = 0;
    SunxiRead32(&w->Mmio, offset, &value);
    return value;
}

static VOID Feed(WDT *w)
{
    SunxiWrite32(&w->Mmio, WDT_CTRL, WDT_CTRL_RESTART);
}

// Lock held.
static VOID HwDisarm(WDT *w)
{
    SunxiWrite32(&w->Mmio, WDT_MODE, WDT_KEY);
    w->Armed = FALSE;
}

// Lock held. FALSE when MODE does not read back as written.
static BOOLEAN HwArm(WDT *w)
{
    ULONG want = (w->Code << 4) | WDT_MODE_ENABLE;
    SunxiWrite32(&w->Mmio, WDT_MODE, WDT_KEY);                       // off while configuring
    SunxiWrite32(&w->Mmio, WDT_CFG, WDT_KEY | WDT_CFG_DCXO_750 | WDT_CFG_SYSTEM);
    SunxiWrite32(&w->Mmio, WDT_MODE, WDT_KEY | want);
    Feed(w);
    if ((ReadReg(w, WDT_MODE) & (WDT_MODE_INTERVAL | WDT_MODE_ENABLE)) != want) {
        HwDisarm(w);
        return FALSE;
    }
    w->Armed = TRUE;
    w->Starving = FALSE;
    if (w->HeartbeatMissed) {                // re-armed by an administrator: the
        w->HeartbeatOwner = NULL;            // stale obligation does not carry over
        w->HeartbeatSeconds = 0;
        w->HeartbeatMissed = FALSE;
    }
    w->LastFeed = KeQueryInterruptTime();
    return TRUE;
}

// Lock held: bring the hardware to what policy and power state ask for.
static VOID Apply(WDT *w, BOOLEAN rearm)
{
    ULONG reason;
    BOOLEAN debugger = KD_DEBUGGER_ENABLED ? TRUE : FALSE;
    if (!w->InD0) reason = SunxiWdtNotInD0;
    else if (!w->Enabled) reason = SunxiWdtDisabledByPolicy;
    else if (debugger && !w->ArmWithDebugger) reason = SunxiWdtDisabledDebugger;
    else reason = SunxiWdtArmed;

    if (reason == SunxiWdtArmed && (!w->Armed || rearm)) {
        if (!HwArm(w)) reason = SunxiWdtHardwareError;
    } else if (reason != SunxiWdtArmed && w->Armed) {
        HwDisarm(w);
    }
    if (reason != w->Reason || rearm) {
        ULONG timeout = w->TimeoutSeconds, code = w->Code, feed = w->FeedMs;
        ULONG mode = ReadReg(w, WDT_MODE), cfg = ReadReg(w, WDT_CFG);
        TraceLoggingWrite(SunxiTrace, "WdtState", TraceLoggingUInt32(reason, "Reason"),
            TraceLoggingBoolean(w->Armed, "Armed"), TraceLoggingUInt32(timeout, "TimeoutSeconds"),
            TraceLoggingUInt32(code, "Code"), TraceLoggingUInt32(feed, "FeedMs"),
            TraceLoggingBoolean(debugger, "KernelDebugger"), TraceLoggingBoolean(w->ArmWithDebugger, "ArmWithDebugger"),
            TraceLoggingHexUInt32(mode, "Mode"), TraceLoggingHexUInt32(cfg, "Cfg"));
    }
    w->Reason = reason;
}

EVT_WDF_TIMER FeedTimer;
VOID FeedTimer(WDFTIMER timer)
{
    WDT *w = Wdt((WDFDEVICE)WdfTimerGetParentObject(timer));
    KIRQL irql;
    BOOLEAN missedNow = FALSE;
    ULONG due = 0;
    KeAcquireSpinLock(&w->Lock, &irql);
    if (w->TimerRunning) {
        ULONGLONG now = KeQueryInterruptTime();
        if (w->HeartbeatOwner && !w->HeartbeatMissed && now >= w->HeartbeatDeadline) {
            w->HeartbeatMissed = TRUE;
            missedNow = TRUE;
        }
        if (w->Armed && !w->Starving && !w->HeartbeatMissed) {
            Feed(w);
            w->FeedCount++;
            w->LastFeed = now;
        }
        due = w->FeedMs;
    }
    KeReleaseSpinLock(&w->Lock, irql);
    if (missedNow) {
        ULONG seconds = w->HeartbeatSeconds;
        TraceLoggingWrite(SunxiTrace, "WdtHeartbeatMissed", TraceLoggingUInt32(seconds, "Seconds"));
    }
    if (due) WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(due));
}

// Bugcheck paths run at HIGH_LEVEL with the lock possibly held by the
// crashed context: plain register writes only.
KBUGCHECK_REASON_CALLBACK_ROUTINE DumpIoCallback;
VOID DumpIoCallback(KBUGCHECK_CALLBACK_REASON reason, PKBUGCHECK_REASON_CALLBACK_RECORD record, PVOID data, ULONG length)
{
    WDT *w = CONTAINING_RECORD(record, WDT, DumpIoRecord);
    UNREFERENCED_PARAMETER(reason);
    UNREFERENCED_PARAMETER(data);
    UNREFERENCED_PARAMETER(length);
    if (w->Armed) Feed(w);
}

KBUGCHECK_CALLBACK_ROUTINE BugcheckCallback;
VOID BugcheckCallback(PVOID buffer, ULONG length)
{
    WDT *w = buffer;
    UNREFERENCED_PARAMETER(length);
    if (!w->Armed) return;
    if (w->ResetAfterBugcheck) Feed(w);
    else SunxiWrite32(&w->Mmio, WDT_MODE, WDT_KEY);
}

static NTSTATUS CheckBinding(WDFDEVICE device)
{
    static const SUNXI_VARIANT variants[] = {{"allwinner,wdt-v103", NULL}};
    const SUNXI_VARIANT *match = NULL;
    SUNXI_DSD dsd = NULL;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd, variants, RTL_NUMBER_OF(variants), &match);
    if (NT_SUCCESS(status)) SunxiLogBinding(match->Compatible, 1);
    ExFreePool(dsd);
    return status;
}

EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST resources)
{
    WDT *w = Wdt(device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = NULL;
    UNREFERENCED_PARAMETER(raw);
    for (ULONG i = 0; i < WdfCmResourceListGetCount(resources); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(resources, i);
        if (d && d->Type == CmResourceTypeMemory) { mem = d; break; }
    }
    if (!mem || mem->u.Memory.Length < WDT_REGS) return STATUS_DEVICE_CONFIGURATION_ERROR;
    NTSTATUS status = CheckBinding(device);
    if (!NT_SUCCESS(status)) return status;
    w->Mmio.Length = WDT_REGS;
    w->Mmio.Base = MmMapIoSpaceEx(mem->u.Memory.Start, w->Mmio.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!w->Mmio.Base) return STATUS_INSUFFICIENT_RESOURCES;

    KeInitializeCallbackRecord(&w->BugcheckRecord);
    w->BugcheckRegistered = KeRegisterBugCheckCallback(&w->BugcheckRecord, BugcheckCallback, w, sizeof(*w),
        (PUCHAR)"sunxi_watchdog");
    KeInitializeCallbackRecord(&w->DumpIoRecord);
    w->DumpIoRegistered = KeRegisterBugCheckReasonCallback(&w->DumpIoRecord, DumpIoCallback, KbCallbackDumpIo,
        (PUCHAR)"sunxi_watchdog");
    {
        ULONG mode = ReadReg(w, WDT_MODE), cfg = ReadReg(w, WDT_CFG);
        BOOLEAN dumpIo = w->DumpIoRegistered, bugcheck = w->BugcheckRegistered;
        TraceLoggingWrite(SunxiTrace, "WdtPrepare", TraceLoggingHexUInt64(mem->u.Memory.Start.QuadPart, "Base"),
            TraceLoggingHexUInt32(mode, "Mode"), TraceLoggingHexUInt32(cfg, "Cfg"),
            TraceLoggingBoolean(dumpIo, "DumpIoCallback"), TraceLoggingBoolean(bugcheck, "BugcheckCallback"));
    }
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
NTSTATUS Release(WDFDEVICE device, WDFCMRESLIST resources)
{
    WDT *w = Wdt(device);
    UNREFERENCED_PARAMETER(resources);
    if (w->DumpIoRegistered) KeDeregisterBugCheckReasonCallback(&w->DumpIoRecord);
    if (w->BugcheckRegistered) KeDeregisterBugCheckCallback(&w->BugcheckRecord);
    w->DumpIoRegistered = w->BugcheckRegistered = FALSE;
    if (w->Mmio.Base) {
        KIRQL irql;
        KeAcquireSpinLock(&w->Lock, &irql);
        if (w->Armed) HwDisarm(w);
        KeReleaseSpinLock(&w->Lock, irql);
        MmUnmapIoSpace(w->Mmio.Base, w->Mmio.Length);
    }
    w->Mmio.Base = NULL;
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_D0_ENTRY Enter;
NTSTATUS Enter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    WDT *w = Wdt(device);
    KIRQL irql;
    ULONG due;
    UNREFERENCED_PARAMETER(previous);
    KeAcquireSpinLock(&w->Lock, &irql);
    w->InD0 = TRUE;
    w->TimerRunning = TRUE;
    Apply(w, FALSE);
    due = w->FeedMs;
    KeReleaseSpinLock(&w->Lock, irql);
    WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_MS(due));
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_D0_EXIT Leave;
NTSTATUS Leave(WDFDEVICE device, WDF_POWER_DEVICE_STATE next)
{
    WDT *w = Wdt(device);
    KIRQL irql;
    UNREFERENCED_PARAMETER(next);
    KeAcquireSpinLock(&w->Lock, &irql);
    w->TimerRunning = FALSE;
    w->InD0 = FALSE;
    Apply(w, FALSE);
    KeReleaseSpinLock(&w->Lock, irql);
    WdfTimerStop(w->Timer, TRUE);
    return STATUS_SUCCESS;
}

EVT_WDF_FILE_CLEANUP Cleanup;
VOID Cleanup(WDFFILEOBJECT file)
{
    WDT *w = Wdt(WdfFileObjectGetDevice(file));
    KIRQL irql;
    BOOLEAN ended = FALSE;
    KeAcquireSpinLock(&w->Lock, &irql);
    if (w->HeartbeatOwner == file && !w->HeartbeatMissed) {
        w->HeartbeatOwner = NULL;
        w->HeartbeatSeconds = 0;
        ended = TRUE;
    }
    KeReleaseSpinLock(&w->Lock, irql);
    if (ended) TraceLoggingWrite(SunxiTrace, "WdtHeartbeat", TraceLoggingUInt32(0, "Seconds"), TraceLoggingString("close", "Why"));
}

static NTSTATUS Query(WDT *w, WDFREQUEST request, size_t *info)
{
    SUNXI_WDT_STATUS *s;
    KIRQL irql;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, sizeof(*s), (PVOID *)&s, NULL);
    if (!NT_SUCCESS(status)) return status;
    RtlZeroMemory(s, sizeof(*s));
    KeAcquireSpinLock(&w->Lock, &irql);
    ULONGLONG now = KeQueryInterruptTime();
    s->Version = SUNXI_WDT_INTERFACE_VERSION;
    s->Reason = w->Reason;
    s->Armed = w->Armed;
    s->TimeoutSeconds = w->TimeoutSeconds;
    s->FeedPeriodMs = w->FeedMs;
    s->Starving = w->Starving;
    s->HeartbeatSeconds = w->HeartbeatOwner ? w->HeartbeatSeconds : 0;
    s->HeartbeatMissed = w->HeartbeatMissed;
    s->KernelDebugger = KD_DEBUGGER_ENABLED ? 1 : 0;
    s->ArmWithDebugger = w->ArmWithDebugger;
    s->ResetAfterBugcheck = w->ResetAfterBugcheck;
    s->ModeRegister = w->Mmio.Base ? ReadReg(w, WDT_MODE) : 0;
    s->ConfigRegister = w->Mmio.Base ? ReadReg(w, WDT_CFG) : 0;
    s->FeedCount = w->FeedCount;
    s->LastFeedAgeMs = w->LastFeed ? (now - w->LastFeed) / 10000 : MAXULONGLONG;
    KeReleaseSpinLock(&w->Lock, irql);
    *info = sizeof(*s);
    return STATUS_SUCCESS;
}

static NTSTATUS Configure(WDT *w, WDFREQUEST request)
{
    SUNXI_WDT_CONFIG *c;
    KIRQL irql;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(request, sizeof(*c), (PVOID *)&c, NULL);
    if (!NT_SUCCESS(status)) return status;
    if (c->Version != SUNXI_WDT_INTERFACE_VERSION || c->Enable > 1 ||
        (c->Enable && (c->TimeoutSeconds < 1 || c->TimeoutSeconds > 16))) return STATUS_INVALID_PARAMETER;
    KeAcquireSpinLock(&w->Lock, &irql);
    w->Enabled = c->Enable ? TRUE : FALSE;
    if (c->Enable) PickInterval(w, c->TimeoutSeconds);
    Apply(w, w->Enabled);
    status = w->Reason == SunxiWdtHardwareError ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS;
    KeReleaseSpinLock(&w->Lock, irql);
    return status;
}

static NTSTATUS Heartbeat(WDT *w, WDFREQUEST request)
{
    SUNXI_WDT_HEARTBEAT *h;
    WDFFILEOBJECT file = WdfRequestGetFileObject(request);
    KIRQL irql;
    BOOLEAN log = FALSE;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(request, sizeof(*h), (PVOID *)&h, NULL);
    if (!NT_SUCCESS(status)) return status;
    if (!file || h->Version != SUNXI_WDT_INTERFACE_VERSION || h->Seconds > MAX_HEARTBEAT_S) return STATUS_INVALID_PARAMETER;
    ULONG seconds = h->Seconds;
    KeAcquireSpinLock(&w->Lock, &irql);
    if (w->HeartbeatMissed) status = STATUS_TIMEOUT;                 // too late: the reset is on its way
    else if (w->HeartbeatOwner && w->HeartbeatOwner != file) status = STATUS_SHARING_VIOLATION;
    else if (seconds == 0) {
        log = w->HeartbeatOwner != NULL;
        w->HeartbeatOwner = NULL;
        w->HeartbeatSeconds = 0;
    } else {
        log = w->HeartbeatOwner == NULL || w->HeartbeatSeconds != seconds;
        w->HeartbeatOwner = file;
        w->HeartbeatSeconds = seconds;
        w->HeartbeatDeadline = KeQueryInterruptTime() + (ULONGLONG)seconds * 10000000;
    }
    KeReleaseSpinLock(&w->Lock, irql);
    if (log) TraceLoggingWrite(SunxiTrace, "WdtHeartbeat", TraceLoggingUInt32(seconds, "Seconds"), TraceLoggingString("ioctl", "Why"));
    return status;
}

static NTSTATUS Starve(WDT *w, WDFREQUEST request)
{
    ULONG *magic;
    KIRQL irql;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(request, sizeof(*magic), (PVOID *)&magic, NULL);
    if (!NT_SUCCESS(status)) return status;
    if (*magic != SUNXI_WDT_STARVE_MAGIC) return STATUS_INVALID_PARAMETER;
    KeAcquireSpinLock(&w->Lock, &irql);
    if (!w->Armed) status = STATUS_INVALID_DEVICE_STATE;
    else w->Starving = TRUE;
    ULONG timeout = w->TimeoutSeconds;
    KeReleaseSpinLock(&w->Lock, irql);
    if (NT_SUCCESS(status)) TraceLoggingWrite(SunxiTrace, "WdtStarve", TraceLoggingUInt32(timeout, "TimeoutSeconds"));
    return status;
}

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL Control;
VOID Control(WDFQUEUE queue, WDFREQUEST request, size_t outSize, size_t inSize, ULONG ioctl)
{
    WDT *w = Wdt(WdfIoQueueGetDevice(queue));
    size_t info = 0;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(outSize);
    UNREFERENCED_PARAMETER(inSize);
    switch (ioctl) {
    case IOCTL_SUNXI_WDT_QUERY: status = Query(w, request, &info); break;
    case IOCTL_SUNXI_WDT_CONFIGURE: status = Configure(w, request); break;
    case IOCTL_SUNXI_WDT_HEARTBEAT: status = Heartbeat(w, request); break;
    case IOCTL_SUNXI_WDT_TEST_STARVE: status = Starve(w, request); break;
    default: status = STATUS_INVALID_DEVICE_REQUEST; break;
    }
    WdfRequestCompleteWithInformation(request, status, info);
}

static ULONG ReadParameter(WDFKEY key, PCWSTR name, ULONG fallback)
{
    UNICODE_STRING n;
    ULONG value;
    RtlInitUnicodeString(&n, name);
    return key && NT_SUCCESS(WdfRegistryQueryULong(key, &n, &value)) ? value : fallback;
}

static VOID LoadPolicy(WDFDRIVER driver, WDT *w)
{
    WDFKEY key = NULL;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) key = NULL;
    ULONG timeout = ReadParameter(key, L"TimeoutSeconds", DEFAULT_TIMEOUT_S);
    w->Enabled = ReadParameter(key, L"Enabled", 1) != 0;
    w->ArmWithDebugger = ReadParameter(key, L"ArmWithDebugger", 0) != 0;
    w->ResetAfterBugcheck = ReadParameter(key, L"ResetAfterBugcheck", 1) != 0;
    if (key) WdfRegistryClose(key);
    PickInterval(w, timeout < 1 ? 1 : timeout > 16 ? 16 : timeout);
}

// Add steps report themselves: a failed AddDevice otherwise leaves only
// CM_PROB_FAILED_ADD and an unloaded driver.
#define STEP(name, expr) do { status = (expr); \
    TraceLoggingWrite(SunxiTrace, "WdtAdd", TraceLoggingString(name, "Step"), TraceLoggingHexInt32(status, "Status")); \
    if (!NT_SUCCESS(status)) return status; } while (0)

EVT_WDF_DRIVER_DEVICE_ADD Add;
NTSTATUS Add(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_FILEOBJECT_CONFIG file;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_IO_QUEUE_CONFIG q;
    WDF_TIMER_CONFIG timer;
    WDFDEVICE dev;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = Prepare;
    pnp.EvtDeviceReleaseHardware = Release;
    pnp.EvtDeviceD0Entry = Enter;
    pnp.EvtDeviceD0Exit = Leave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_FILEOBJECT_CONFIG_INIT(&file, NULL, NULL, Cleanup);
    WdfDeviceInitSetFileObjectConfig(init, &file, WDF_NO_OBJECT_ATTRIBUTES);
    // Access (SYSTEM and Administrators only) comes from the INF's .HW
    // Security value: an SDDL assigned to this PnP FDO here fails
    // WdfDeviceCreate with STATUS_INVALID_SECURITY_DESCR.
    NTSTATUS status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, WDT);
    STEP("DeviceCreate", WdfDeviceCreate(&init, &a, &dev));
    WDT *w = Wdt(dev);
    KeInitializeSpinLock(&w->Lock);
    w->Reason = SunxiWdtNotInD0;
    LoadPolicy(driver, w);

    WDF_TIMER_CONFIG_INIT(&timer, FeedTimer);
    timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = dev;
    STEP("TimerCreate", WdfTimerCreate(&timer, &a, &w->Timer));

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q, WdfIoQueueDispatchParallel);
    q.EvtIoDeviceControl = Control;
    q.PowerManaged = WdfFalse;
    STEP("QueueCreate", WdfIoQueueCreate(dev, &q, WDF_NO_OBJECT_ATTRIBUTES, NULL));
    STEP("DeviceInterface", WdfDeviceCreateDeviceInterface(dev, &GUID_DEVINTERFACE_SUNXI_WATCHDOG, NULL));
    return status;
}

EVT_WDF_DRIVER_UNLOAD Unload;
VOID Unload(WDFDRIVER driver)
{
    UNREFERENCED_PARAMETER(driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, Add);
    config.EvtDriverUnload = Unload;
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;
    status = WdfDriverCreate(object, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

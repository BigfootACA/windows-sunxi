/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>   /* this file holds the storage of the interface GUIDs */
#include <wdmguid.h>
#include "gpu_accel_internal.hxx"
#include "gpu_bo.hxx"
#include "../../sunxi_cedar_ve/sunxi_cedar_ve_enc_ioctl.h"
#include "../../sunxi_cedar_ve/sunxi_ve_gpu_input.h"
#include "gpu_log.hxx"
#include "../../sunxi_iommu/sunxi_iommu_interface.h"     /* SUNXI_IOMMU_IDENTITY_BASE (GUIDs are selectany) */

ULONG g_SunxiGpuAccelClients = SUNXI_GPU_ACCEL_ENABLE_ALL;
ULONG g_SunxiGpuVeIommu = 1u;

NTKERNELAPI NTSTATUS NTAPI PsGetProcessExitStatus(PEPROCESS Process);

namespace {

struct DI_CLIENT_STREAM {
    LIST_ENTRY Link;
    PEPROCESS Owner;
    ULONGLONG Handle;
    ULONG_PTR Provider;
    ULONG Width, Height;
};

VOID FreeDiStreamLocked(SUNXI_GPU_ACCEL_CLIENTS *c, DI_CLIENT_STREAM *s)
{
    if (c->DiBound && c->DiIface.CloseStream)
        c->DiIface.CloseStream(c->DiIface.Header.Context, s->Provider);
    RemoveEntryList(&s->Link);
    ObDereferenceObject(s->Owner);
    ExFreePoolWithTag(s, 'iGxS');
}

VOID ReapDiLocked(SUNXI_GPU_ACCEL_CLIENTS *c)
{
    for (PLIST_ENTRY e = c->DiStreams.Flink; e != &c->DiStreams;) {
        auto *s = CONTAINING_RECORD(e, DI_CLIENT_STREAM, Link);
        e = e->Flink;
        if (PsGetProcessExitStatus(s->Owner) != STATUS_PENDING) FreeDiStreamLocked(c, s);
    }
}

VOID DetachDiLocked(SUNXI_GPU_ACCEL_CLIENTS *c, const char *why)
{
    while (!IsListEmpty(&c->DiStreams))
        FreeDiStreamLocked(c, CONTAINING_RECORD(c->DiStreams.Flink, DI_CLIENT_STREAM, Link));
    if (c->DiIface.Header.InterfaceDereference)
        c->DiIface.Header.InterfaceDereference(c->DiIface.Header.Context);
    RtlZeroMemory(&c->DiIface, sizeof(c->DiIface));
    RtlZeroMemory(&c->DiCaps, sizeof(c->DiCaps));
    c->DiBound = FALSE;
    if (c->DiFileObj) ObDereferenceObject(c->DiFileObj);
    c->DiFileObj = nullptr;
    SunxiGpuLog("SUNXI_GPU: accel: DI unbound (%s)\n", why);
}

NTSTATUS QueryInterfaceSync(
    PDEVICE_OBJECT devObj,
    const GUID *ifaceGuid,
    USHORT size,
    USHORT version,
    PINTERFACE outIface)
{
    if (!devObj || !ifaceGuid || !outIface) return STATUS_INVALID_PARAMETER;

    KEVENT evt;
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IO_STATUS_BLOCK iosb = {};

    PIRP irp = IoBuildSynchronousFsdRequest(
        IRP_MJ_PNP, devObj, nullptr, 0u, nullptr, &evt, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = ifaceGuid;
    sp->Parameters.QueryInterface.Size = size;
    sp->Parameters.QueryInterface.Version = version;
    sp->Parameters.QueryInterface.Interface = outIface;
    sp->Parameters.QueryInterface.InterfaceSpecificData = nullptr;

    NTSTATUS st = IoCallDriver(devObj, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, nullptr);
        st = iosb.Status;
    }
    return st;
}

/* DISPATCH_LEVEL, from the DPC of the video engine. */
VOID VeDoneCallback(PVOID callbackCtx, ULONGLONG fenceToken, NTSTATUS completionStatus, ULONG rawIrqStatus)
{
    UNREFERENCED_PARAMETER(rawIrqStatus);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(callbackCtx);
    if (!c) return;
    InterlockedExchange64(&c->VeLastFence, static_cast<LONG64>(fenceToken));
    InterlockedExchange(&c->VeLastStatus, static_cast<LONG>(completionStatus));
    InterlockedIncrement64(&c->VeDone);
}

VOID DetachG2dLocked(SUNXI_GPU_ACCEL_CLIENTS *c, const char *why)
{
    if (c->G2dBound) {
        if (c->G2dIface.Header.InterfaceDereference) {
            c->G2dIface.Header.InterfaceDereference(c->G2dIface.Header.Context);
        }
        if (c->G2dIface2.Header.InterfaceDereference) {
            c->G2dIface2.Header.InterfaceDereference(c->G2dIface2.Header.Context);
        }
        RtlZeroMemory(&c->G2dIface, sizeof(c->G2dIface));
        RtlZeroMemory(&c->G2dIface2, sizeof(c->G2dIface2));
        RtlZeroMemory(&c->G2dCaps, sizeof(c->G2dCaps));
        c->G2dBound = FALSE;
        SunxiGpuLog("SUNXI_GPU: accel: G2D unbound (%s)\n", why);
    }
    if (c->G2dFileObj) {
        ObDereferenceObject(c->G2dFileObj);
        c->G2dFileObj = nullptr;
        c->G2dDevObj = nullptr;
    }
}

VOID DetachVeLocked(SUNXI_GPU_ACCEL_CLIENTS *c, const char *why)
{
    if (c->VeBound) {
        if (c->VeIface.RegisterDoneCallback) {
            (void)c->VeIface.RegisterDoneCallback(c->VeIface.Header.Context, nullptr, nullptr);
        }
        if (c->VeIface.Header.InterfaceDereference) {
            c->VeIface.Header.InterfaceDereference(c->VeIface.Header.Context);
        }
        if (c->VeIface3.Header.InterfaceDereference) {
            c->VeIface3.Header.InterfaceDereference(c->VeIface3.Header.Context);
        }
        if (c->VeIface4.Header.InterfaceDereference) {
            c->VeIface4.Header.InterfaceDereference(c->VeIface4.Header.Context);
        }
        RtlZeroMemory(&c->VeIface, sizeof(c->VeIface));
        RtlZeroMemory(&c->VeIface3, sizeof(c->VeIface3));
        RtlZeroMemory(&c->VeIface4, sizeof(c->VeIface4));
        RtlZeroMemory(&c->VeCaps, sizeof(c->VeCaps));
        c->VeBound = FALSE;
        SunxiGpuLog("SUNXI_GPU: accel: video engine unbound (%s)\n", why);
    }
    if (c->VeFileObj) {
        ObDereferenceObject(c->VeFileObj);
        c->VeFileObj = nullptr;
        c->VeDevObj = nullptr;
    }
}

NTSTATUS G2dTargetCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context);
NTSTATUS VeTargetCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context);

PVOID TakeNotify(PVOID *slot)
{
    PVOID h = *slot;
    *slot = nullptr;
    return h;
}

/*
 * Lock held. Asks to be told when the provider's device is to be removed
 * (driver update, disable): without this the open file object makes the PnP
 * manager refuse the removal, and the provider can only be replaced by a
 * reboot. The PnP manager takes no reference on the file object; watched is
 * only compared against, never used.
 */
VOID WatchTargetLocked(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    PFILE_OBJECT fo,
    PDRIVER_NOTIFICATION_CALLBACK_ROUTINE callback,
    PVOID *notify,
    PFILE_OBJECT *watched,
    const char *name)
{
    *notify = nullptr;
    *watched = nullptr;
    if (!c->DriverObject) return;
    const NTSTATUS st = IoRegisterPlugPlayNotification(
        EventCategoryTargetDeviceChange, 0u, fo, c->DriverObject, callback, c, notify);
    if (NT_SUCCESS(st)) {
        *watched = fo;
    } else {
        *notify = nullptr;
        SunxiGpuLog("SUNXI_GPU: accel: cannot watch the %s device 0x%08lx: it cannot be removed while bound\n",
                    name, static_cast<ULONG>(st));
    }
}

/* Lock held, not bound, G2dTargetNotify taken out by the caller. */
VOID BindG2dLocked(SUNXI_GPU_ACCEL_CLIENTS *c, PUNICODE_STRING link)
{
    PFILE_OBJECT fo = nullptr;
    PDEVICE_OBJECT dev = nullptr;
    NTSTATUS st = IoGetDeviceObjectPointer(link, FILE_READ_DATA, &fo, &dev);
    if (!NT_SUCCESS(st)) {
        SunxiGpuLog("SUNXI_GPU: accel: G2D open failed 0x%08lx\n", static_cast<ULONG>(st));
        return;
    }
    SUNXI_G2D_INTERFACE iface = {};
    st = QueryInterfaceSync(
        dev, &GUID_SUNXI_G2D_INTERFACE,
        static_cast<USHORT>(sizeof(iface)), SUNXI_G2D_INTERFACE_VERSION,
        reinterpret_cast<PINTERFACE>(&iface));
    if (!NT_SUCCESS(st) || !iface.QueryCaps || !iface.SubmitBlitPhys) {
        if (NT_SUCCESS(st) && iface.Header.InterfaceDereference) {
            iface.Header.InterfaceDereference(iface.Header.Context);
        }
        ObDereferenceObject(fo);
        SunxiGpuLog("SUNXI_GPU: accel: G2D interface query failed 0x%08lx\n", static_cast<ULONG>(st));
        return;
    }
    c->G2dFileObj = fo;
    c->G2dDevObj = dev;
    c->G2dIface = iface;
    /* Interface 2 (video path) is optional: an older G2D driver lacks it. */
    SUNXI_G2D_INTERFACE2 iface2 = {};
    const NTSTATUS st2 = QueryInterfaceSync(
        dev, &GUID_SUNXI_G2D_INTERFACE2,
        static_cast<USHORT>(sizeof(iface2)), SUNXI_G2D_INTERFACE2_VERSION,
        reinterpret_cast<PINTERFACE>(&iface2));
    if (NT_SUCCESS(st2) && iface2.SubmitVideoPhys) {
        c->G2dIface2 = iface2;
    } else if (NT_SUCCESS(st2) && iface2.Header.InterfaceDereference) {
        iface2.Header.InterfaceDereference(iface2.Header.Context);
    }
    c->G2dBound = TRUE;
    (void)c->G2dIface.QueryCaps(c->G2dIface.Header.Context, &c->G2dCaps);
    WatchTargetLocked(c, fo, G2dTargetCallback, &c->G2dTargetNotify, &c->G2dWatchedFile, "G2D");
    SunxiGpuLog(
        "SUNXI_GPU: accel: G2D bound: IP version 0x%08lx, capabilities 0x%lx, mixer up to %lux%lu, rotator up to %lu\n",
        c->G2dCaps.IpVersion, c->G2dCaps.Capabilities,
        c->G2dCaps.MaxWidth, c->G2dCaps.MaxHeight, c->G2dCaps.MaxRotDim);
}

/* Lock held, not bound, VeTargetNotify taken out by the caller. */
VOID BindVeLocked(SUNXI_GPU_ACCEL_CLIENTS *c, PUNICODE_STRING link)
{
    PFILE_OBJECT fo = nullptr;
    PDEVICE_OBJECT dev = nullptr;
    NTSTATUS st = IoGetDeviceObjectPointer(link, FILE_READ_DATA, &fo, &dev);
    if (!NT_SUCCESS(st)) {
        SunxiGpuLog("SUNXI_GPU: accel: video engine open failed 0x%08lx\n", static_cast<ULONG>(st));
        return;
    }
    SUNXI_CEDAR_VE_INTERFACE iface = {};
    st = QueryInterfaceSync(
        dev, &GUID_SUNXI_CEDAR_VE_INTERFACE,
        static_cast<USHORT>(sizeof(iface)), SUNXI_CEDAR_VE_INTERFACE_VERSION,
        reinterpret_cast<PINTERFACE>(&iface));
    if (!NT_SUCCESS(st) || !iface.QueryCaps || !iface.SubmitSlicePhys) {
        if (NT_SUCCESS(st) && iface.Header.InterfaceDereference) {
            iface.Header.InterfaceDereference(iface.Header.Context);
        }
        ObDereferenceObject(fo);
        SunxiGpuLog("SUNXI_GPU: accel: video engine interface query failed 0x%08lx\n", static_cast<ULONG>(st));
        return;
    }
    c->VeFileObj = fo;
    c->VeDevObj = dev;
    c->VeIface = iface;
    /* Interface 3 (IOVA slices) is optional: an older video engine driver lacks it. */
    SUNXI_CEDAR_VE_INTERFACE3 iface3 = {};
    const NTSTATUS st3 = QueryInterfaceSync(
        dev, &GUID_SUNXI_CEDAR_VE_INTERFACE3,
        static_cast<USHORT>(sizeof(iface3)), SUNXI_CEDAR_VE_INTERFACE3_VERSION,
        reinterpret_cast<PINTERFACE>(&iface3));
    if (NT_SUCCESS(st3) && iface3.QueryIommu && iface3.SubmitSliceCheckedEx) {
        c->VeIface3 = iface3;
    } else if (NT_SUCCESS(st3) && iface3.Header.InterfaceDereference) {
        iface3.Header.InterfaceDereference(iface3.Header.Context);
    }
    /* Interface 4 (HEVC) is optional as well. */
    SUNXI_CEDAR_VE_INTERFACE4 iface4 = {};
    NTSTATUS st4 = QueryInterfaceSync(
        dev, &GUID_SUNXI_CEDAR_VE_INTERFACE4,
        static_cast<USHORT>(sizeof(iface4)), SUNXI_CEDAR_VE_INTERFACE4_VERSION,
        reinterpret_cast<PINTERFACE>(&iface4));
    if (!NT_SUCCESS(st4)) {
        /* An engine driver from before VE 22.0.0.33 exposes the table without SubmitVc1Picture: ask for that size. */
        iface4 = {};
        st4 = QueryInterfaceSync(
            dev, &GUID_SUNXI_CEDAR_VE_INTERFACE4,
            static_cast<USHORT>(FIELD_OFFSET(SUNXI_CEDAR_VE_INTERFACE4, SubmitVc1Picture)),
            SUNXI_CEDAR_VE_INTERFACE4_VERSION, reinterpret_cast<PINTERFACE>(&iface4));
        iface4.SubmitVc1Picture = nullptr;
    }
    if (NT_SUCCESS(st4) && iface4.QueryCaps && iface4.SubmitHevcSlice) {
        c->VeIface4 = iface4;
    } else if (NT_SUCCESS(st4) && iface4.Header.InterfaceDereference) {
        iface4.Header.InterfaceDereference(iface4.Header.Context);
    }
    c->VeBound = TRUE;
    /* Version 4's capabilities name HEVC; versions 2 and 3 report H.264 only. */
    if (!c->VeIface4.QueryCaps || !NT_SUCCESS(c->VeIface4.QueryCaps(c->VeIface4.Header.Context, &c->VeCaps))) {
        (void)c->VeIface.QueryCaps(c->VeIface.Header.Context, &c->VeCaps);
    }
    if (c->VeIface.RegisterDoneCallback) {
        (void)c->VeIface.RegisterDoneCallback(c->VeIface.Header.Context, VeDoneCallback, c);
    }
    WatchTargetLocked(c, fo, VeTargetCallback, &c->VeTargetNotify, &c->VeWatchedFile, "video engine");
    SunxiGpuLog(
        "SUNXI_GPU: accel: video engine bound: IP version 0x%08lx, codecs 0x%lx, up to %lux%lu, interface 3 %s, interface 4 %s\n",
        c->VeCaps.IpVersion, c->VeCaps.SupportedCodecs, c->VeCaps.MaxWidth, c->VeCaps.MaxHeight,
        c->VeIface3.SubmitSliceCheckedEx ? "yes (IOVA slices)" : "no",
        c->VeIface4.SubmitHevcSlice ? "yes (HEVC)" : "no");
}

/*
 * Lock held, not bound. A removal was called off: the interface never went
 * away, so no arrival will be reported; look the provider up again.
 */
VOID RebindLocked(SUNXI_GPU_ACCEL_CLIENTS *c, const GUID *ifaceGuid, bool g2d)
{
    PWSTR list = nullptr;
    const NTSTATUS st = IoGetDeviceInterfaces(ifaceGuid, nullptr, 0u, &list);
    if (!NT_SUCCESS(st) || !list) return;
    for (PWSTR p = list; *p != L'\0'; p += wcslen(p) + 1u) {
        UNICODE_STRING link;
        RtlInitUnicodeString(&link, p);
        if (g2d) {
            BindG2dLocked(c, &link);
            if (c->G2dBound) break;
        } else {
            BindVeLocked(c, &link);
            if (c->VeBound) break;
        }
    }
    ExFreePool(list);
}

/*
 * PASSIVE_LEVEL, on a system thread (or inside IoRegisterPlugPlayNotification
 * for an interface that exists already). Opening the provider here is fine:
 * neither provider enumerates children, so the open causes no PnP event.
 * A notification entry is always unregistered after the lock is released.
 */
NTSTATUS G2dNotifyCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    auto *note = static_cast<PDEVICE_INTERFACE_CHANGE_NOTIFICATION>(NotificationStructure);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(Context);
    if (!note || !c || !c->Initialized) return STATUS_SUCCESS;

    PVOID stale = nullptr;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (IsEqualGUID(note->Event, GUID_DEVICE_INTERFACE_ARRIVAL) && !c->G2dBound) {
        stale = TakeNotify(&c->G2dTargetNotify);   /* of a device that went without saying so */
        BindG2dLocked(c, note->SymbolicLinkName);
    } else if (IsEqualGUID(note->Event, GUID_DEVICE_INTERFACE_REMOVAL)) {
        DetachG2dLocked(c, "its interface went away");
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (stale) (void)IoUnregisterPlugPlayNotificationEx(stale);
    return STATUS_SUCCESS;
}

NTSTATUS VeNotifyCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    auto *note = static_cast<PDEVICE_INTERFACE_CHANGE_NOTIFICATION>(NotificationStructure);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(Context);
    if (!note || !c || !c->Initialized) return STATUS_SUCCESS;

    PVOID stale = nullptr;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (IsEqualGUID(note->Event, GUID_DEVICE_INTERFACE_ARRIVAL) && !c->VeBound) {
        stale = TakeNotify(&c->VeTargetNotify);
        BindVeLocked(c, note->SymbolicLinkName);
    } else if (IsEqualGUID(note->Event, GUID_DEVICE_INTERFACE_REMOVAL)) {
        DetachVeLocked(c, "its interface went away");
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (stale) (void)IoUnregisterPlugPlayNotificationEx(stale);
    return STATUS_SUCCESS;
}

/*
 * PASSIVE_LEVEL, from the PnP manager, about the device that is bound
 * (WatchTargetLocked).
 *
 * Query-remove: let go at once. Holding the lock means no engine call is
 * running (each one runs under it), and the next ones answer
 * STATUS_DEVICE_NOT_READY. The registration stays, for what follows:
 * remove-cancelled binds again, remove-complete only tidies up; the new
 * driver's interface arrival binds as at start.
 *
 * An event of a registration that was replaced meanwhile is ignored.
 */
NTSTATUS G2dTargetCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    auto *note = static_cast<PTARGET_DEVICE_REMOVAL_NOTIFICATION>(NotificationStructure);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(Context);
    if (!note || !c || !c->Initialized) return STATUS_SUCCESS;

    PVOID stale = nullptr;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (c->G2dTargetNotify && note->FileObject == c->G2dWatchedFile) {
        if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_QUERY_REMOVE)) {
            DetachG2dLocked(c, "its device is asked to go");
        } else if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_REMOVE_CANCELLED)) {
            if (!c->G2dBound) {
                stale = TakeNotify(&c->G2dTargetNotify);
                c->G2dWatchedFile = nullptr;
                RebindLocked(c, &GUID_SUNXI_G2D_INTERFACE, true);
            }
        } else if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_REMOVE_COMPLETE)) {
            DetachG2dLocked(c, "its device is gone");
            stale = TakeNotify(&c->G2dTargetNotify);
            c->G2dWatchedFile = nullptr;
        }
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (stale) (void)IoUnregisterPlugPlayNotificationEx(stale);
    return STATUS_SUCCESS;
}

NTSTATUS VeTargetCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    auto *note = static_cast<PTARGET_DEVICE_REMOVAL_NOTIFICATION>(NotificationStructure);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(Context);
    if (!note || !c || !c->Initialized) return STATUS_SUCCESS;

    PVOID stale = nullptr;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (c->VeTargetNotify && note->FileObject == c->VeWatchedFile) {
        if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_QUERY_REMOVE)) {
            DetachVeLocked(c, "its device is asked to go");
        } else if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_REMOVE_CANCELLED)) {
            if (!c->VeBound) {
                stale = TakeNotify(&c->VeTargetNotify);
                c->VeWatchedFile = nullptr;
                RebindLocked(c, &GUID_SUNXI_CEDAR_VE_INTERFACE, false);
            }
        } else if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_REMOVE_COMPLETE)) {
            DetachVeLocked(c, "its device is gone");
            stale = TakeNotify(&c->VeTargetNotify);
            c->VeWatchedFile = nullptr;
        }
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (stale) (void)IoUnregisterPlugPlayNotificationEx(stale);
    return STATUS_SUCCESS;
}


NTSTATUS DiTargetCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context);

VOID BindDiLocked(SUNXI_GPU_ACCEL_CLIENTS *c, PUNICODE_STRING link)
{
    if (c->DiStopping) return;
    PFILE_OBJECT fo = nullptr;
    PDEVICE_OBJECT dev = nullptr;
    NTSTATUS st = IoGetDeviceObjectPointer(link, FILE_READ_DATA, &fo, &dev);
    if (!NT_SUCCESS(st)) return;
    SUNXI_DEINTERLACER_INTERFACE iface = {};
    st = QueryInterfaceSync(dev, &GUID_SUNXI_DEINTERLACER_INTERFACE,
        static_cast<USHORT>(sizeof(iface)), SUNXI_DEINTERLACER_INTERFACE_VERSION,
        reinterpret_cast<PINTERFACE>(&iface));
    SUNXI_DEINTERLACER_CAPS caps = {};
    if (NT_SUCCESS(st)) {
        if (!iface.QueryCaps || !iface.OpenStream || !iface.CloseStream || !iface.Process)
            st = STATUS_NOT_SUPPORTED;
        else st = iface.QueryCaps(iface.Header.Context, &caps);
    }
    if (!NT_SUCCESS(st)) {
        if (iface.Header.InterfaceDereference) iface.Header.InterfaceDereference(iface.Header.Context);
        ObDereferenceObject(fo);
        return;
    }
    c->DiIface = iface;
    c->DiCaps = caps;
    c->DiFileObj = fo;
    c->DiBound = TRUE;
    WatchTargetLocked(c, fo, DiTargetCallback, &c->DiTargetNotify, &c->DiWatchedFile, "DI");
    SunxiGpuLog("SUNXI_GPU: accel: DI bound, IP %08lx caps %lx\n", caps.IpVersion, caps.Flags);
}

VOID RebindDiLocked(SUNXI_GPU_ACCEL_CLIENTS *c)
{
    PWSTR list = nullptr;
    if (!NT_SUCCESS(IoGetDeviceInterfaces(&GUID_SUNXI_DEINTERLACER_INTERFACE, nullptr, 0, &list)) || !list) return;
    for (PWSTR p = list; *p && !c->DiBound; p += wcslen(p) + 1) {
        UNICODE_STRING link;
        RtlInitUnicodeString(&link, p);
        BindDiLocked(c, &link);
    }
    ExFreePool(list);
}

NTSTATUS DiNotifyCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    auto *note = static_cast<PDEVICE_INTERFACE_CHANGE_NOTIFICATION>(NotificationStructure);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(Context);
    if (!note || !c || !c->Initialized) return STATUS_SUCCESS;
    PVOID stale = nullptr;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (c->DiStopping) {
        KeReleaseMutex(&c->Lock, FALSE);
        return STATUS_SUCCESS;
    }
    if (IsEqualGUID(note->Event, GUID_DEVICE_INTERFACE_ARRIVAL) && !c->DiBound) {
        stale = TakeNotify(&c->DiTargetNotify);
        BindDiLocked(c, note->SymbolicLinkName);
    } else if (IsEqualGUID(note->Event, GUID_DEVICE_INTERFACE_REMOVAL)) {
        DetachDiLocked(c, "interface removed");
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (stale) (void)IoUnregisterPlugPlayNotificationEx(stale);
    return STATUS_SUCCESS;
}

NTSTATUS DiTargetCallback(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    auto *note = static_cast<PTARGET_DEVICE_REMOVAL_NOTIFICATION>(NotificationStructure);
    auto *c = static_cast<SUNXI_GPU_ACCEL_CLIENTS *>(Context);
    if (!note || !c || !c->Initialized) return STATUS_SUCCESS;
    PVOID stale = nullptr;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (!c->DiStopping && c->DiTargetNotify && note->FileObject == c->DiWatchedFile) {
        if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_QUERY_REMOVE)) {
            // Keep the watched identity for the remove-cancelled notification.
            DetachDiLocked(c, "query remove");
        } else if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_REMOVE_CANCELLED)) {
            if (!c->DiBound) {
                stale = TakeNotify(&c->DiTargetNotify);
                c->DiWatchedFile = nullptr;
                RebindDiLocked(c);
            }
        } else if (IsEqualGUID(note->Event, GUID_TARGET_DEVICE_REMOVE_COMPLETE)) {
            DetachDiLocked(c, "removed");
            stale = TakeNotify(&c->DiTargetNotify);
        }
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (stale) (void)IoUnregisterPlugPlayNotificationEx(stale);
    return STATUS_SUCCESS;
}

} // namespace

VOID SunxiGpuAccelClientsInit(SUNXI_GPU_ACCEL_CLIENTS *c)
{
    if (!c) return;
    RtlZeroMemory(c, sizeof(*c));
    KeInitializeMutex(&c->Lock, 0);
    InitializeListHead(&c->DiStreams);
    c->Initialized = TRUE;
}

VOID SunxiGpuAccelClientsStart(SUNXI_GPU_ACCEL_CLIENTS *c, PDRIVER_OBJECT drvObj, ULONG enabledMask)
{
    if (!c || !c->Initialized || !drvObj) return;
    c->EnabledMask = enabledMask & SUNXI_GPU_ACCEL_ENABLE_ALL;
    c->DiStopping = FALSE;
    c->DriverObject = drvObj;   /* before the registrations: an interface that exists is bound inside them */

    if ((c->EnabledMask & SUNXI_GPU_ACCEL_ENABLE_G2D) != 0u && !c->G2dPnpNotify) {
        const NTSTATUS st = IoRegisterPlugPlayNotification(
            EventCategoryDeviceInterfaceChange,
            PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
            const_cast<GUID *>(&GUID_SUNXI_G2D_INTERFACE),
            drvObj, G2dNotifyCallback, c, &c->G2dPnpNotify);
        if (!NT_SUCCESS(st)) {
            c->G2dPnpNotify = nullptr;
            SunxiGpuLog("SUNXI_GPU: accel: cannot watch for the G2D 0x%08lx\n", static_cast<ULONG>(st));
        }
    }
    if ((c->EnabledMask & SUNXI_GPU_ACCEL_ENABLE_VE) != 0u && !c->VePnpNotify) {
        const NTSTATUS st = IoRegisterPlugPlayNotification(
            EventCategoryDeviceInterfaceChange,
            PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
            const_cast<GUID *>(&GUID_SUNXI_CEDAR_VE_INTERFACE),
            drvObj, VeNotifyCallback, c, &c->VePnpNotify);
        if (!NT_SUCCESS(st)) {
            c->VePnpNotify = nullptr;
            SunxiGpuLog("SUNXI_GPU: accel: cannot watch for the video engine 0x%08lx\n", static_cast<ULONG>(st));
        }
    }
    if ((c->EnabledMask & SUNXI_GPU_ACCEL_ENABLE_DI) != 0u && !c->DiPnpNotify) {
        const NTSTATUS st = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
            PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
            const_cast<GUID *>(&GUID_SUNXI_DEINTERLACER_INTERFACE), drvObj,
            DiNotifyCallback, c, &c->DiPnpNotify);
        if (!NT_SUCCESS(st)) c->DiPnpNotify = nullptr;
    }
    SunxiGpuLog("SUNXI_GPU: accel: clients started, mask 0x%lx: G2D %s, video engine %s\n",
                c->EnabledMask,
                c->G2dBound ? "bound" : (c->G2dPnpNotify ? "not present yet" : "off"),
                c->VeBound ? "bound" : (c->VePnpNotify ? "not present yet" : "off"));
}

VOID SunxiGpuAccelClientsStop(SUNXI_GPU_ACCEL_CLIENTS *c)
{
    if (!c || !c->Initialized) return;

    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    c->DiStopping = TRUE;
    KeReleaseMutex(&c->Lock, FALSE);

    /* Unregistering waits for a callback that is running, so no lock may be held here. */
    if (c->G2dPnpNotify) {
        IoUnregisterPlugPlayNotificationEx(c->G2dPnpNotify);
        c->G2dPnpNotify = nullptr;
    }
    if (c->VePnpNotify) {
        IoUnregisterPlugPlayNotificationEx(c->VePnpNotify);
        c->VePnpNotify = nullptr;
    }

    if (c->DiPnpNotify) {
        IoUnregisterPlugPlayNotificationEx(c->DiPnpNotify);
        c->DiPnpNotify = nullptr;
    }
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    DetachDiLocked(c, "adapter stop");
    PVOID diTarget = TakeNotify(&c->DiTargetNotify);
    c->DiWatchedFile = nullptr;
    DetachG2dLocked(c, "adapter stop");
    DetachVeLocked(c, "adapter stop");
    PVOID g2dTarget = TakeNotify(&c->G2dTargetNotify);
    PVOID veTarget = TakeNotify(&c->VeTargetNotify);
    c->G2dWatchedFile = nullptr;
    c->VeWatchedFile = nullptr;
    KeReleaseMutex(&c->Lock, FALSE);
    if (diTarget) (void)IoUnregisterPlugPlayNotificationEx(diTarget);
    if (g2dTarget) (void)IoUnregisterPlugPlayNotificationEx(g2dTarget);
    if (veTarget) (void)IoUnregisterPlugPlayNotificationEx(veTarget);
}

BOOLEAN SunxiGpuAccelHasG2d(const SUNXI_GPU_ACCEL_CLIENTS *c)
{
    return (c && c->Initialized && c->G2dBound) ? TRUE : FALSE;
}

BOOLEAN SunxiGpuAccelHasVe(const SUNXI_GPU_ACCEL_CLIENTS *c)
{
    return (c && c->Initialized && c->VeBound) ? TRUE : FALSE;
}

NTSTATUS SunxiGpuAccelVeSubmitSlicePhys(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    const SUNXI_VE_SLICE_DESC *desc,
    ULONGLONG fenceToken,
    BOOLEAN asyncCb)
{
    if (!c || !c->Initialized || !desc) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (c->VeBound && c->VeIface.SubmitSlicePhys) {
        st = c->VeIface.SubmitSlicePhys(c->VeIface.Header.Context, desc, fenceToken, asyncCb);
    }
    KeReleaseMutex(&c->Lock, FALSE);
    return st;
}

VOID SunxiGpuAccelEscQuery(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_ESC_ACCEL_QUERY *out)
{
    if (!out) return;
    out->abi = 1u;
    out->enabled = 0u;
    out->g2d_bound = 0u;
    out->g2d_ip_version = 0u;
    out->g2d_caps = 0u;
    out->g2d_max_width = 0u;
    out->g2d_max_height = 0u;
    out->g2d_max_rot_dim = 0u;
    out->ve_bound = 0u;
    out->ve_ip_version = 0u;
    out->ve_codecs = 0u;
    out->ve_max_width = 0u;
    out->ve_max_height = 0u;
    out->ve_flags = 0u;
    out->g2d_jobs = 0ULL;
    out->g2d_failures = 0ULL;
    out->ve_done = 0ULL;
    if (!c || !c->Initialized) return;

    /* Both sides must reach the IOMMU: this driver maps the BOs, the video engine's translates. */
    const bool iommu = g_SunxiGpuVeIommu != 0u && SunxiGpuIommuAvailable();
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    out->enabled = c->EnabledMask;
    if (c->G2dBound) {
        out->g2d_bound = 1u;
        out->g2d_ip_version = c->G2dCaps.IpVersion;
        out->g2d_caps = c->G2dCaps.Capabilities;
        out->g2d_max_width = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kMixerMaxIn, c->G2dCaps.MaxWidth);
        out->g2d_max_height = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kMixerMaxIn, c->G2dCaps.MaxHeight);
        out->g2d_max_rot_dim = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kRotateMax, c->G2dCaps.MaxRotDim);
    }
    if (c->VeBound) {
        out->ve_bound = 1u;
        out->ve_ip_version = c->VeCaps.IpVersion;
        /* Only the codecs this driver has an escape for (H.264, HEVC, MPEG-1/2, VP8, MPEG-4, JPEG, VP9, VC-1), of those the video engine reports. */
        out->ve_codecs = c->VeCaps.SupportedCodecs & (SUNXI_VE_CODEC_BIT_H264 | SUNXI_VE_CODEC_BIT_HEVC |
                                                      SUNXI_VE_CODEC_BIT_MPEG12 | SUNXI_VE_CODEC_BIT_VP8 |
                                                      SUNXI_VE_CODEC_BIT_MPEG4 | SUNXI_VE_CODEC_BIT_JPEG |
                                                      SUNXI_VE_CODEC_BIT_VP9 | SUNXI_VE_CODEC_BIT_VC1);
        /* An engine driver older than the HEVC descriptor this driver sends (SUNXI_VE_CODEC_BIT_HEVC_DESC2): no HEVC. */
        if ((c->VeCaps.SupportedCodecs & SUNXI_VE_CODEC_BIT_HEVC_DESC2) == 0u) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_HEVC;
        if (!c->VeIface4.SubmitVp9Frame) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_VP9;
        if (!c->VeIface4.SubmitMpeg12Picture) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_MPEG12;
        if (!c->VeIface4.SubmitVp8Frame) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_VP8;
        if (!c->VeIface4.SubmitMpeg4Packet) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_MPEG4;
        if (!c->VeIface4.SubmitJpegPicture) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_JPEG;
        if (!c->VeIface4.SubmitVc1Picture) out->ve_codecs &= ~SUNXI_VE_CODEC_BIT_VC1;
        out->ve_max_width = c->VeCaps.MaxWidth;
        out->ve_max_height = c->VeCaps.MaxHeight;
        ULONG veIommu = 0u;
        if (iommu && c->VeIface3.QueryIommu &&
            NT_SUCCESS(c->VeIface3.QueryIommu(c->VeIface3.Header.Context, &veIommu)) &&
            (veIommu & SUNXI_VE_IOMMU_TRANSLATES) != 0u) {
            out->ve_flags |= SUNXI_GPU_ACCEL_VE_FLAG_IOMMU;
        }
    }
    KeReleaseMutex(&c->Lock, FALSE);
    out->g2d_jobs = static_cast<uint64_t>(InterlockedCompareExchange64(&c->G2dJobs, 0, 0));
    out->g2d_failures = static_cast<uint64_t>(InterlockedCompareExchange64(&c->G2dFailures, 0, 0));
    out->ve_done = static_cast<uint64_t>(InterlockedCompareExchange64(&c->VeDone, 0, 0));
}

/* Keep the pin through completion. VE2 must check that its translated
 * session uses the same provider before accepting a GPU mapping. */
NTSTATUS SunxiGpuEncodeNv12(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_ESC_VE_ENCODE *req)
{
    req->bitstream_bytes = req->header_bytes = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || req->width < 16 || req->width > SUNXI_VE_ENC_MAX_WIDTH ||
        req->height < 16 || req->height > SUNXI_VE_ENC_MAX_HEIGHT || req->rows != req->height ||
        req->stride < req->width || req->stride > SUNXI_VE_ENC_MAX_STRIDE ||
        ((req->width | req->height | req->stride | req->offset) & 15u) ||
        req->qp > 51 || (req->flags & ~SUNXI_VE_ENC_FRAME_FLAGS))
        return STATUS_INVALID_PARAMETER;
    ULONGLONG addr = 0, size = 0;
    bool iova = false;
    PVOID context = nullptr;
    NTSTATUS st = SunxiGpuBoPinEngine(mgr,req->bo_handle,&addr,&size,&iova,&context);
    if (!NT_SUCCESS(st)) return st;
    const ULONG bytes = req->stride * (req->rows + req->rows/2);
    const ULONGLONG limit = iova ? SUNXI_IOMMU_IOVA_LIMIT : SUNXI_IOMMU_IDENTITY_LIMIT;
    if ((iova && !context) || addr < (iova ? SUNXI_IOMMU_IOVA_BASE : SUNXI_IOMMU_IDENTITY_BASE) ||
        (addr & 15u) || addr >= limit ||
        req->offset > size || bytes > size - req->offset ||
        addr + req->offset + bytes > limit) {
        st = STATUS_INVALID_DEVICE_REQUEST;
    } else if (req->mapping_id) {
        PWSTR list = nullptr;
        st = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC,nullptr,0,&list);
        if (NT_SUCCESS(st)) {
            st = STATUS_DEVICE_NOT_READY;
            PFILE_OBJECT file = nullptr;
            PDEVICE_OBJECT target = nullptr;
            if (list && *list) {
                UNICODE_STRING link;
                RtlInitUnicodeString(&link,list);
                st = IoGetDeviceObjectPointer(&link,FILE_READ_ATTRIBUTES,&file,&target);
            }
            if (list) ExFreePool(list);
            if (NT_SUCCESS(st)) {
                SUNXI_VE_GPU_IOVA_INPUT in = {{PsGetCurrentProcess(),addr + req->offset,req->mapping_id,
                    req->width,req->height,req->stride,bytes,req->qp,req->flags},context};
                SUNXI_VE_GPU_RESULT out = {};
                IO_STATUS_BLOCK iosb = {};
                KEVENT done;
                KeInitializeEvent(&done, NotificationEvent, FALSE);
                const ULONG ioctl = iova ? IOCTL_SUNXI_VE_INPUT_GPU_IOVA : IOCTL_SUNXI_VE_INPUT_GPU;
                const ULONG length = iova ? sizeof(in) : sizeof(in.Frame);
                PIRP irp = IoBuildDeviceIoControlRequest(ioctl,target,&in,length,
                                                        &out,sizeof(out),TRUE,&done,&iosb);
                if (!irp) st = STATUS_INSUFFICIENT_RESOURCES;
                else {
                    IoGetNextIrpStackLocation(irp)->FileObject = file;
                    st = IoCallDriver(target,irp);
                    if (st == STATUS_PENDING) {
                        KeWaitForSingleObject(&done,Executive,KernelMode,FALSE,nullptr);
                        st = iosb.Status;
                    }
                    if (NT_SUCCESS(st)) {
                        if (iosb.Information != sizeof(out) || !out.Bytes || out.Headers >= out.Bytes)
                            st = STATUS_DATA_ERROR;
                        else {
                            req->bitstream_bytes = out.Bytes;
                            req->header_bytes = out.Headers;
                        }
                    }
                }
                ObDereferenceObject(file);
            }
        }
    }
    SunxiGpuBoUnpin(mgr, req->bo_handle);
    return st;
}

VOID SunxiGpuAccelDiReap(SUNXI_GPU_ACCEL_CLIENTS *c)
{
    if (!c || !c->Initialized) return;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    ReapDiLocked(c);
    KeReleaseMutex(&c->Lock, FALSE);
}

VOID SunxiGpuAccelDiQuery(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_ESC_ACCEL_DI_QUERY *out)
{
    if (!out) return;
    RtlZeroMemory(reinterpret_cast<PUCHAR>(out) + sizeof(out->hdr), sizeof(*out) - sizeof(out->hdr));
    out->abi = 1u;
    if (!c || !c->Initialized) return;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    if (c->DiBound) {
        // Refresh IOMMU availability after a provider arrival.
        SUNXI_DEINTERLACER_CAPS caps = {};
        if (NT_SUCCESS(c->DiIface.QueryCaps(c->DiIface.Header.Context, &caps))) {
            c->DiCaps = caps;
            out->bound = 1u;
            out->ip_version = caps.IpVersion;
            out->functions = caps.Functions;
            out->caps = caps.Flags;
            out->min_width = caps.MinWidth;
            out->min_height = caps.MinHeight;
            out->max_width = caps.MaxWidth;
            out->max_height = caps.MaxHeight;
            out->size_align = caps.SizeAlign;
            out->modes = caps.Modes;
            out->formats = caps.Formats;
        }
    }
    KeReleaseMutex(&c->Lock, FALSE);
}

NTSTATUS SunxiGpuAccelDiOpen(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_ESC_ACCEL_DI_OPEN *r)
{
    if (!r) return STATUS_INVALID_PARAMETER;
    r->stream = 0u;
    if (r->width < 16u || r->width > 4096u || r->height < 16u || r->height > 4096u ||
        ((r->width | r->height) & 1u) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!c || !c->Initialized) return STATUS_DEVICE_NOT_READY;
    auto *s = static_cast<DI_CLIENT_STREAM *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(DI_CLIENT_STREAM), 'iGxS'));
    if (!s) return STATUS_INSUFFICIENT_RESOURCES;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    ReapDiLocked(c);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (!c->DiStopping && c->DiBound && c->DiNextStream != MAXULONGLONG) {
        SUNXI_DEINTERLACER_STREAM_DESC desc = {};
        desc.Size = sizeof(desc);
        desc.Width = r->width;
        desc.Height = r->height;
        st = c->DiIface.OpenStream(c->DiIface.Header.Context, &desc, &s->Provider);
        if (NT_SUCCESS(st)) {
            s->Owner = PsGetCurrentProcess();
            ObReferenceObject(s->Owner);
            s->Handle = ++c->DiNextStream;
            s->Width = r->width;
            s->Height = r->height;
            InsertTailList(&c->DiStreams, &s->Link);
            r->stream = s->Handle;
        }
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (!NT_SUCCESS(st)) ExFreePoolWithTag(s, 'iGxS');
    return st;
}

NTSTATUS SunxiGpuAccelDiClose(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_GPU_ESC_ACCEL_DI_CLOSE *r)
{
    if (!c || !c->Initialized || !r) return STATUS_DEVICE_NOT_READY;
    NTSTATUS st = STATUS_SUCCESS;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    for (PLIST_ENTRY e = c->DiStreams.Flink; e != &c->DiStreams; e = e->Flink) {
        auto *s = CONTAINING_RECORD(e, DI_CLIENT_STREAM, Link);
        if (s->Handle != r->stream) continue;
        if (s->Owner != PsGetCurrentProcess()) st = STATUS_ACCESS_DENIED;
        else FreeDiStreamLocked(c, s);
        break;
    }
    KeReleaseMutex(&c->Lock, FALSE);
    return st;
}

NTSTATUS SunxiGpuAccelDiProcess(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_MEM_MGR *mem, SUNXI_GPU_ESC_ACCEL_DI *r)
{
    if (!c || !c->Initialized || !mem || !r) return STATUS_DEVICE_NOT_READY;
    r->check = r->irq_status = r->tnr_gain = r->elapsed_us = 0u;
    r->sequence = 0u;
    RtlZeroMemory(r->stats, sizeof(r->stats));
    if (r->reserved) return STATUS_INVALID_PARAMETER;
    NTSTATUS st = STATUS_INVALID_HANDLE;
    ULONG pinned[6] = {};
    SUNXI_DEINTERLACER_PROCESS_DESC desc = {};
    desc.Size = sizeof(desc);
    desc.Mode = r->mode;
    desc.Flags = r->flags;
    desc.Width = r->width;
    desc.Height = r->height;
    desc.TnrLevel = r->tnr_level;
    desc.WeavePhase[0] = r->weave_phase[0];
    desc.WeavePhase[1] = r->weave_phase[1];
    SUNXI_DEINTERLACER_SURFACE *surfaces[6] = { &desc.Previous, &desc.Current, &desc.Next,
        &desc.Output[0], &desc.Output[1], &desc.TnrOutput };
    SUNXI_DEINTERLACER_PROCESS_RESULT result = {};
    result.Size = sizeof(result);

    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    DI_CLIENT_STREAM *stream = nullptr;
    for (PLIST_ENTRY e = c->DiStreams.Flink; e != &c->DiStreams; e = e->Flink) {
        auto *s = CONTAINING_RECORD(e, DI_CLIENT_STREAM, Link);
        if (s->Handle == r->stream) { stream = s; break; }
    }
    if (!c->DiBound) st = STATUS_DEVICE_NOT_READY;
    else if (!stream) st = STATUS_INVALID_HANDLE;
    else if (stream->Owner != PsGetCurrentProcess()) st = STATUS_ACCESS_DENIED;
    else if (stream->Width != r->width || stream->Height != r->height) st = STATUS_INVALID_PARAMETER;
    else st = STATUS_SUCCESS;

    // Pin whole BOs and derive each plane's remaining extent. The provider
    // validates the actual DMA access against it, including cross-surface overlap.
    for (ULONG i = 0; i < 6 && NT_SUCCESS(st); ++i) {
        const auto &u = r->surfaces[i];
        auto *d = surfaces[i];
        if (u.reserved) { st = STATUS_INVALID_PARAMETER; break; }
        if (!u.bo) {
            SUNXI_GPU_ESC_DI_SURFACE zero = {};
            if (RtlCompareMemory(&u, &zero, sizeof(u)) != sizeof(u)) st = STATUS_INVALID_PARAMETER;
            continue;
        }
        ULONG planes = u.format == SunxiDeinterlacerFmtNv12 || u.format == SunxiDeinterlacerFmtNv21 ? 2u :
            (u.format == SunxiDeinterlacerFmtYuv420p || u.format == SunxiDeinterlacerFmtYuv422p ? 3u : 0u);
        if (!planes) { st = STATUS_INVALID_PARAMETER; break; }
        ULONGLONG addr = 0, bytes = 0;
        bool iova = false;
        if ((c->DiCaps.Flags & SUNXI_DEINTERLACER_CAP_IOVA) != 0u)
            st = SunxiGpuBoPinEngine(mem, u.bo, &addr, &bytes, &iova);
        else {
            st = SunxiGpuBoPinContiguous(mem, u.bo, &addr, &bytes);
            iova = addr < SUNXI_IOMMU_IDENTITY_BASE;
        }
        if (!NT_SUCCESS(st)) break;
        pinned[i] = u.bo;
        if (iova && (c->DiCaps.Flags & SUNXI_DEINTERLACER_CAP_IOVA) == 0u) { st = STATUS_NOT_SUPPORTED; break; }
        d->Format = u.format;
        for (ULONG p = 0; p < 3; ++p) {
            if (p >= planes) {
                if (u.offset[p] || u.pitch[p]) st = STATUS_INVALID_PARAMETER;
                continue;
            }
            if (u.offset[p] >= bytes || addr > MAXULONGLONG - u.offset[p]) { st = STATUS_INVALID_PARAMETER; break; }
            d->Plane[p].Addr = addr + u.offset[p];
            d->Plane[p].Bytes = bytes - u.offset[p];
            d->Plane[p].Pitch = u.pitch[p];
        }
    }
    if (NT_SUCCESS(st)) {
        st = c->DiIface.Process(c->DiIface.Header.Context, stream->Provider, &desc, &result);
        r->check = result.Check;
        r->irq_status = result.IrqStatus;
        r->tnr_gain = result.TnrGain;
        r->elapsed_us = result.ElapsedUs;
        r->sequence = result.Sequence;
        RtlCopyMemory(r->stats, &result.Stats, sizeof(r->stats));
        if (NT_SUCCESS(st) && result.Check) st = STATUS_INVALID_PARAMETER;
    }
    for (ULONG i = 0; i < 6; ++i) if (pinned[i]) SunxiGpuBoUnpin(mem, pinned[i]);
    KeReleaseMutex(&c->Lock, FALSE);
    return st;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_optee: Windows supplicant for the OP-TEE fTPM NV (ACPI RADXA040).
 *
 * The fTPM TA keeps its NV in OP-TEE's REE FS. tpm.sys talks to the TA over
 * the CRB + Arm SMC interface (TPM2 StartMethod 11), and that path cannot
 * service RPCs. OP-TEE (CFG_FTPM_CRB_NV_DEFERRED) therefore keeps CRB NV
 * writes in the TA's memory and marks them dirty. This driver holds a
 * normal OP-TEE session to the TA, serves the REE FS RPCs from a raw area
 * of the boot disk, and writes the dirty NV back (TA_FTPM_NV_FLUSH) at
 * IRP_MJ_SHUTDOWN or on IOCTL_SUNXI_OPTEE_FLUSH. The raw area and its
 * on-disk format (OpteeRawFs, lib/optee_rawfs) are the same ones the UEFI
 * supplicant and Linux tee-supplicant --rawfs use.
 *
 * _DSD (firmware, from the device tree):
 *   "shm-base", "shm-size"   part of OP-TEE's static SHM this driver owns
 *                            (the fTPM CRB window excluded); checked
 *                            against OPTEE_SMC_GET_SHM_CONFIG
 *   "rawfs-disk-guid"        GPT disk GUID of the disk holding the area
 *   "rawfs-offset", "rawfs-size"  the area, in bytes, 4 KiB aligned
 *
 * A crash loses the NV changes made since the last flush; the TA reloads
 * the flushed state at the next boot.
 *
 * UEFI variables: with OP-TEE StMM the firmware keeps
 * the variable store as a REE FS object in the same area. SetVariable from
 * Windows runs through the firmware runtime services, which cannot serve
 * RPCs either, so OP-TEE (CFG_STMM_SUNXI_VAR_CACHE) keeps those writes in
 * secure memory. This driver also flushes that copy with the fTPM: at
 * shutdown, on the IOCTL and every STMM_FLUSH_PERIOD_MS. It goes through
 * the concurrent PTA_SUNXI_VARFLUSH pseudo TA, never a StMM session: a call
 * holding StMM busy across our RPCs would make a runtime GetVariable spin in
 * OP-TEE with interrupts masked and lock up the IPIs. Without StMM in OP-TEE
 * the pseudo TA is absent and only the fTPM is served.
 *
 * Every SMC goes through OpteeSmc (optee_smc.asm).
 */
#include "../../lib/sunxi_common/sunxi_common.h"
#include <ntdddisk.h>
#include <initguid.h>
#include <ntddstor.h>
#include <wdmguid.h>
#include "sunxi_optee_ioctl.h"
#include "../../lib/optee_rawfs/OpteeMsgClient.h"

#define POOL_TAG                'eTpO'

#define OPTEE_SMC_CALLS_UID     0xBF00FF01u
#define OPTEE_SMC_GET_SHM_CONFIG 0xB2000007u
#define OPTEE_SMC_SHM_CACHED    1u
#define TA_FTPM_NV_FLUSH        2u
#define PTA_SUNXI_VARFLUSH_CMD_FLUSH 0u
#define STMM_FLUSH_PERIOD_MS    60000u
#define SHM_MIN                 (64u * 1024u)
#define LAYOUT_BUFFER           (64u * 1024u)

VOID OpteeSmc(UINT64 Regs[8]);

// bc50d971-d4c9-42c4-82cb-343fb7f37896
static const uint8_t FtpmUuid[16] = {
    0xBC, 0x50, 0xD9, 0x71, 0xD4, 0xC9, 0x42, 0xC4,
    0x82, 0xCB, 0x34, 0x3F, 0xB7, 0xF3, 0x78, 0x96
};

// 3dfb3e93-a4c7-40e0-9291-bc1146c4618d (edk2-sunxi optee_os PTA_SUNXI_VARFLUSH_UUID)
static const uint8_t VarFlushUuid[16] = {
    0x3D, 0xFB, 0x3E, 0x93, 0xA4, 0xC7, 0x40, 0xE0,
    0x92, 0x91, 0xBC, 0x11, 0x46, 0xC4, 0x61, 0x8D
};

typedef struct {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;                 // every OP-TEE call and the disk
    WDFWORKITEM DiskWork;
    WDFWORKITEM FlushWork;
    WDFTIMER FlushTimer;
    PVOID PnpNotify;
    KSPIN_LOCK PendingLock;
    LIST_ENTRY Pending;               // DISK_ARRIVAL, waiting for DiskWork
    // configuration
    GUID DiskGuid;
    ULONGLONG ShmBase, ShmSize, AreaOffset, AreaSize;
    PUCHAR ShmVa;
    // state (Lock)
    PDEVICE_OBJECT Disk;              // referenced
    PFILE_OBJECT DiskFile;
    ULONG BlockSize;
    RAWFS *Fs;
    OMC *Omc;
    ULONG Session;
    ULONG StmmSession;
    BOOLEAN Started;
    BOOLEAN StmmOpen;                 // OP-TEE has StMM: varflush PTA session open
    NTSTATUS OpenStatus;
    ULONG LastFlushResult;
    ULONGLONG Flushes;
} OPTEE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OPTEE, Optee)

typedef struct {
    LIST_ENTRY Link;
    UNICODE_STRING Name;
    WCHAR Buffer[1];
} DISK_ARRIVAL;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD OpteeDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE OpteePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE OpteeReleaseHardware;
EVT_WDF_WORKITEM OpteeDiskWork;
EVT_WDF_WORKITEM OpteeFlushWork;
EVT_WDF_TIMER OpteeFlushTimer;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL OpteeIoctl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS OpteeShutdown;
EVT_WDF_DRIVER_UNLOAD OpteeUnload;
DRIVER_NOTIFICATION_CALLBACK_ROUTINE OpteeDiskNotify;

/* ---- OMC back end: SMC, time, sleep ---- */

static void SmcOp(void *ctx, uint64_t regs[8])
{
    UNREFERENCED_PARAMETER(ctx);
    OpteeSmc((UINT64 *)regs);
}

static void TimeOp(void *ctx, uint64_t *seconds, uint64_t *nanoseconds)
{
    LARGE_INTEGER now;
    ULONGLONG t;
    UNREFERENCED_PARAMETER(ctx);
    KeQuerySystemTimePrecise(&now);
    t = (ULONGLONG)now.QuadPart - 116444736000000000ull;     // 1601 -> 1970, 100 ns
    *seconds = t / 10000000ull;
    *nanoseconds = (t % 10000000ull) * 100ull;
}

static void SleepOp(void *ctx, uint32_t ms)
{
    LARGE_INTEGER due;
    UNREFERENCED_PARAMETER(ctx);
    due.QuadPart = -(LONGLONG)ms * 10000;                    // OP-TEE asked to wait
    KeDelayExecutionThread(KernelMode, FALSE, &due);
}

/* ---- disk ---- */

static NTSTATUS DiskIo(OPTEE *o, UCHAR major, ULONGLONG offset, PVOID buffer, ULONG length)
{
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER pos;
    PIRP irp;
    NTSTATUS status;

    KeInitializeEvent(&done, NotificationEvent, FALSE);
    pos.QuadPart = (LONGLONG)offset;
    irp = IoBuildSynchronousFsdRequest(major, o->Disk, buffer, length,
                                       major == IRP_MJ_FLUSH_BUFFERS ? NULL : &pos, &done, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->FileObject = o->DiskFile;
    if (major == IRP_MJ_WRITE)
        IoGetNextIrpStackLocation(irp)->Flags |= SL_FORCE_DIRECT_WRITE;   // sectors outside volumes
    status = IoCallDriver(o->Disk, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (NT_SUCCESS(status) && major != IRP_MJ_FLUSH_BUFFERS && iosb.Information != length)
        status = STATUS_IO_DEVICE_ERROR;
    return status;
}

static int AreaRead(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    OPTEE *o = ctx;
    return NT_SUCCESS(DiskIo(o, IRP_MJ_READ, o->AreaOffset + (ULONGLONG)lba * RAWFS_BLOCK,
                             buf, count * RAWFS_BLOCK)) ? RAWFS_OK : RAWFS_EIO;
}

static int AreaWrite(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    OPTEE *o = ctx;
    if (!NT_SUCCESS(DiskIo(o, IRP_MJ_WRITE, o->AreaOffset + (ULONGLONG)lba * RAWFS_BLOCK,
                           (PVOID)buf, count * RAWFS_BLOCK)))
        return RAWFS_EIO;
    // OpteeRawFs orders data before the table: keep that on the medium.
    return NT_SUCCESS(DiskIo(o, IRP_MJ_FLUSH_BUFFERS, 0, NULL, 0)) ? RAWFS_OK : RAWFS_EIO;
}

static NTSTATUS DiskIoctl(PDEVICE_OBJECT dev, PFILE_OBJECT file, ULONG code, PVOID out, ULONG outLen)
{
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS status;

    KeInitializeEvent(&done, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(code, dev, NULL, 0, out, outLen, FALSE, &done, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->FileObject = file;
    status = IoCallDriver(dev, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    return status;
}

/* Both table blocks all 0x00 or all 0xFF: a never-written area. */
static BOOLEAN AreaBlank(OPTEE *o)
{
    PUCHAR buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, 2 * RAWFS_BLOCK, POOL_TAG);
    BOOLEAN blank = FALSE;
    ULONG i;

    if (buf && AreaRead(o, 0, 2, buf) == RAWFS_OK && (buf[0] == 0x00 || buf[0] == 0xFF)) {
        blank = TRUE;
        for (i = 1; i < 2 * RAWFS_BLOCK; ++i)
            if (buf[i] != buf[0]) { blank = FALSE; break; }
    }
    if (buf) ExFreePoolWithTag(buf, POOL_TAG);
    return blank;
}

/* ---- OP-TEE ---- */

static BOOLEAN OpteePresent(VOID)
{
    UINT64 r[8] = { OPTEE_SMC_CALLS_UID };
    OpteeSmc(r);
    // 384fb3e0-e7f8-11e3-af63-0002a5d5c51b
    return (ULONG)r[0] == 0x384FB3E0u && (ULONG)r[1] == 0xE7F811E3u &&
           (ULONG)r[2] == 0xAF630002u && (ULONG)r[3] == 0xA5D5C51Bu;
}

/* The _DSD window must lie inside OP-TEE's cached static SHM. */
static NTSTATUS CheckShm(OPTEE *o)
{
    UINT64 r[8] = { OPTEE_SMC_GET_SHM_CONFIG };
    OpteeSmc(r);
    if (r[0] != 0 || r[3] != OPTEE_SMC_SHM_CACHED || r[2] == 0) return STATUS_NOT_FOUND;
    if (o->ShmBase < r[1] || o->ShmSize < SHM_MIN || o->ShmBase + o->ShmSize > r[1] + r[2] ||
        o->ShmBase + o->ShmSize < o->ShmBase || (o->ShmBase & (PAGE_SIZE - 1)) || (o->ShmSize & (PAGE_SIZE - 1)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS TeeToNt(ULONG ret)
{
    switch (ret) {
    case 0: return STATUS_SUCCESS;
    case SUPP_TEE_ERROR_ITEM_NOT_FOUND: return STATUS_NOT_FOUND;
    case SUPP_TEE_ERROR_OUT_OF_MEMORY: return STATUS_INSUFFICIENT_RESOURCES;
    case SUPP_TEE_ERROR_BAD_PARAMS: return STATUS_INVALID_PARAMETER;
    case OMC_TEE_ERROR_BUSY: return STATUS_DEVICE_BUSY;
    default: return STATUS_UNSUCCESSFUL;
    }
}

// Lock held; the disk is open.
static NTSTATUS StartSession(OPTEE *o)
{
    const RAWFS_DEV dev = { o, AreaRead, AreaWrite };
    const OMC_OPS ops = { o, SmcOp, TimeOp, SleepOp };
    ULONG blocks = (ULONG)(o->AreaSize / RAWFS_BLOCK);
    uint32_t origin = 0, ret;
    int r;

    r = rawfs_mount(o->Fs, &dev, blocks, 0);
    if (r == RAWFS_ENOENT) {
        if (!AreaBlank(o)) return STATUS_DISK_CORRUPT_ERROR;   // not ours: never format
        r = rawfs_mount(o->Fs, &dev, blocks, 1);
    }
    if (r != RAWFS_OK) return r == RAWFS_EIO ? STATUS_IO_DEVICE_ERROR : STATUS_DISK_CORRUPT_ERROR;

    omc_init(o->Omc, &ops, o->ShmBase, o->ShmVa, o->ShmSize, o->Fs);
    ret = omc_open_session(o->Omc, FtpmUuid, NULL, 0, (uint32_t *)&o->Session, &origin);
    if (ret != 0) {
        o->Session = 0;
        return TeeToNt(ret);
    }
    o->Started = TRUE;

    // UEFI variables: StMM already runs (the firmware opened it at boot);
    // without StMM in OP-TEE the open fails and only the fTPM is served.
    origin = 0;
    ret = omc_open_session(o->Omc, VarFlushUuid, NULL, 0, (uint32_t *)&o->StmmSession, &origin);
    o->StmmOpen = ret == 0;
    if (!o->StmmOpen) o->StmmSession = 0;
    TraceLoggingWrite(SunxiTrace, "OpteeStmmSession", TraceLoggingHexUInt32(ret, "Result"),
                      TraceLoggingUInt32(origin, "Origin"));
    return STATUS_SUCCESS;
}

// Lock held.
static ULONG FlushLocked(OPTEE *o)
{
    uint32_t origin = 0, ret;
    if (!o->Started) return OMC_TEE_ERROR_COMMUNICATION;
    ret = omc_invoke(o->Omc, o->Session, TA_FTPM_NV_FLUSH, NULL, 0, &origin);
    if (o->StmmOpen) {
        uint32_t stmm = omc_invoke(o->Omc, o->StmmSession, PTA_SUNXI_VARFLUSH_CMD_FLUSH, NULL, 0, &origin);
        if (ret == 0) ret = stmm;
    }
    o->LastFlushResult = ret;
    ++o->Flushes;
    return ret;
}

// Lock held.
static VOID StopLocked(OPTEE *o)
{
    if (o->Started) {
        FlushLocked(o);
        o->Omc->fs.fs = NULL;                 // a late FS RPC is refused, not served
        if (o->StmmOpen) {                    // the varflush PTA stays (keep-alive)
            omc_close_session(o->Omc, o->StmmSession);
            o->StmmOpen = FALSE;
            o->StmmSession = 0;
        }
        omc_close_session(o->Omc, o->Session);
        o->Started = FALSE;
        o->Session = 0;
    }
    if (o->DiskFile) {
        ObDereferenceObject(o->DiskFile);
        o->DiskFile = NULL;
        o->Disk = NULL;
    }
}

/* ---- disk arrival ---- */

// Open one disk; keep it if its GPT disk GUID is ours. PASSIVE_LEVEL, Lock held.
static VOID TryDisk(OPTEE *o, PUNICODE_STRING name)
{
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT dev = NULL;
    PDRIVE_LAYOUT_INFORMATION_EX layout = NULL;
    DISK_GEOMETRY_EX geo;
    NTSTATUS status;

    if (o->DiskFile) return;
    status = IoGetDeviceObjectPointer(name, FILE_READ_DATA | FILE_WRITE_DATA, &file, &dev);
    if (!NT_SUCCESS(status)) return;

    layout = ExAllocatePool2(POOL_FLAG_NON_PAGED, LAYOUT_BUFFER, POOL_TAG);
    if (!layout) goto skip;
    status = DiskIoctl(dev, file, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, layout, LAYOUT_BUFFER);
    if (!NT_SUCCESS(status) || layout->PartitionStyle != PARTITION_STYLE_GPT ||
        !IsEqualGUID(&layout->Gpt.DiskId, &o->DiskGuid))
        goto skip;
    RtlZeroMemory(&geo, sizeof(geo));
    status = DiskIoctl(dev, file, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, &geo, sizeof(geo));
    if (!NT_SUCCESS(status) || geo.Geometry.BytesPerSector == 0 || geo.Geometry.BytesPerSector > RAWFS_BLOCK ||
        (RAWFS_BLOCK % geo.Geometry.BytesPerSector) || (ULONGLONG)geo.DiskSize.QuadPart < o->AreaOffset + o->AreaSize) {
        o->OpenStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto skip;
    }

    o->Disk = dev;
    o->DiskFile = file;
    o->BlockSize = geo.Geometry.BytesPerSector;
    file = NULL;
    o->OpenStatus = StartSession(o);
    if (!NT_SUCCESS(o->OpenStatus)) StopLocked(o);
skip:
    if (layout) ExFreePoolWithTag(layout, POOL_TAG);
    if (file) ObDereferenceObject(file);
}

VOID OpteeDiskWork(WDFWORKITEM item)
{
    OPTEE *o = Optee(WdfWorkItemGetParentObject(item));
    for (;;) {
        PLIST_ENTRY e = ExInterlockedRemoveHeadList(&o->Pending, &o->PendingLock);
        DISK_ARRIVAL *a;
        if (!e) break;
        a = CONTAINING_RECORD(e, DISK_ARRIVAL, Link);
        WdfWaitLockAcquire(o->Lock, NULL);
        TryDisk(o, &a->Name);
        WdfWaitLockRelease(o->Lock);
        ExFreePoolWithTag(a, POOL_TAG);
    }
}

// Opening the disk here could deadlock against its start: hand it to the work item.
NTSTATUS OpteeDiskNotify(PVOID notification, PVOID context)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION n = notification;
    OPTEE *o = context;
    DISK_ARRIVAL *a;
    USHORT len;

    if (!IsEqualGUID(&n->Event, &GUID_DEVICE_INTERFACE_ARRIVAL) || o->DiskFile) return STATUS_SUCCESS;
    len = n->SymbolicLinkName->Length;
    a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a) + len, POOL_TAG);
    if (!a) return STATUS_SUCCESS;
    RtlCopyMemory(a->Buffer, n->SymbolicLinkName->Buffer, len);
    a->Name.Buffer = a->Buffer;
    a->Name.Length = len;
    a->Name.MaximumLength = len + sizeof(WCHAR);
    ExInterlockedInsertTailList(&o->Pending, &a->Link, &o->PendingLock);
    WdfWorkItemEnqueue(o->DiskWork);
    return STATUS_SUCCESS;
}

/* ---- configuration ---- */

static NTSTATUS DsdInteger(SUNXI_DSD dsd, PCSTR name, ULONGLONG *value)
{
    SUNXI_ARG arg;
    NTSTATUS status = SunxiProperty(dsd, name, &arg);
    return NT_SUCCESS(status) ? SunxiInteger(arg, value) : status;
}

static NTSTATUS ReadConfig(OPTEE *o)
{
    PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(o->Device);
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG arg = NULL;
    PCSTR guid = NULL;
    ANSI_STRING ansi;
    UNICODE_STRING text;
    WCHAR buffer[40];
    NTSTATUS status;

    status = SunxiEvaluateDsd(pdo, &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = DsdInteger(dsd, "shm-base", &o->ShmBase);
    if (NT_SUCCESS(status)) status = DsdInteger(dsd, "shm-size", &o->ShmSize);
    if (NT_SUCCESS(status)) status = DsdInteger(dsd, "rawfs-offset", &o->AreaOffset);
    if (NT_SUCCESS(status)) status = DsdInteger(dsd, "rawfs-size", &o->AreaSize);
    if (NT_SUCCESS(status)) status = SunxiProperty(dsd, "rawfs-disk-guid", &arg);
    if (NT_SUCCESS(status)) status = SunxiString(arg, &guid);
    if (NT_SUCCESS(status)) {
        // "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}"
        RtlInitAnsiString(&ansi, guid);
        text.Buffer = buffer;
        text.MaximumLength = sizeof(buffer);
        status = RtlAnsiStringToUnicodeString(&text, &ansi, FALSE);
        if (NT_SUCCESS(status)) status = RtlGUIDFromString(&text, &o->DiskGuid);
    }
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) return status;
    if ((o->AreaOffset % RAWFS_BLOCK) || (o->AreaSize % RAWFS_BLOCK) || o->AreaSize < 2 * RAWFS_BLOCK ||
        o->AreaSize > (ULONGLONG)RAWFS_MAX_BLOCKS * RAWFS_BLOCK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

/* ---- device ---- */

NTSTATUS OpteePrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    OPTEE *o = Optee(device);
    PHYSICAL_ADDRESS pa;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(raw);
    UNREFERENCED_PARAMETER(translated);

    status = ReadConfig(o);
    if (!NT_SUCCESS(status)) return status;
    if (!OpteePresent()) return STATUS_DEVICE_DOES_NOT_EXIST;
    status = CheckShm(o);
    if (!NT_SUCCESS(status)) return status;

    pa.QuadPart = (LONGLONG)o->ShmBase;
    o->ShmVa = MmMapIoSpaceEx(pa, (SIZE_T)o->ShmSize, PAGE_READWRITE);     // OP-TEE maps it cached
    if (!o->ShmVa) return STATUS_INSUFFICIENT_RESOURCES;

    o->Fs = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(RAWFS), POOL_TAG);
    o->Omc = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(OMC), POOL_TAG);
    if (!o->Fs || !o->Omc) return STATUS_INSUFFICIENT_RESOURCES;

    o->OpenStatus = STATUS_PENDING;
    WdfTimerStart(o->FlushTimer, WDF_REL_TIMEOUT_IN_MS(STMM_FLUSH_PERIOD_MS));
    return IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
                                          PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                                          (PVOID)&GUID_DEVINTERFACE_DISK,
                                          WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(device)),
                                          OpteeDiskNotify, o, &o->PnpNotify);
}

NTSTATUS OpteeReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    OPTEE *o = Optee(device);
    UNREFERENCED_PARAMETER(translated);

    if (o->PnpNotify) {
        IoUnregisterPlugPlayNotificationEx(o->PnpNotify);
        o->PnpNotify = NULL;
    }
    WdfTimerStop(o->FlushTimer, TRUE);
    WdfWorkItemFlush(o->FlushWork);
    WdfWorkItemFlush(o->DiskWork);
    WdfWaitLockAcquire(o->Lock, NULL);
    StopLocked(o);
    WdfWaitLockRelease(o->Lock);
    if (o->ShmVa) { MmUnmapIoSpace(o->ShmVa, (SIZE_T)o->ShmSize); o->ShmVa = NULL; }
    if (o->Fs) { ExFreePoolWithTag(o->Fs, POOL_TAG); o->Fs = NULL; }
    if (o->Omc) { ExFreePoolWithTag(o->Omc, POOL_TAG); o->Omc = NULL; }
    return STATUS_SUCCESS;
}

/* Periodic flush: runtime SetVariable writes reach the disk within a period. */
VOID OpteeFlushTimer(WDFTIMER timer)
{
    OPTEE *o = Optee(WdfTimerGetParentObject(timer));
    WdfWorkItemEnqueue(o->FlushWork);
}

VOID OpteeFlushWork(WDFWORKITEM item)
{
    OPTEE *o = Optee(WdfWorkItemGetParentObject(item));
    WdfWaitLockAcquire(o->Lock, NULL);
    if (o->Started) FlushLocked(o);     // nothing dirty: OP-TEE returns at once
    WdfWaitLockRelease(o->Lock);
}

// IRP_MJ_SHUTDOWN comes while the disk stack is still up (power IRPs are too late).
NTSTATUS OpteeShutdown(WDFDEVICE device, PIRP irp)
{
    OPTEE *o = Optee(device);
    WdfWaitLockAcquire(o->Lock, NULL);
    FlushLocked(o);
    WdfWaitLockRelease(o->Lock);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

VOID OpteeIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    OPTEE *o = Optee(WdfIoQueueGetDevice(queue));
    SUNXI_OPTEE_STATUS *st;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;
    UNREFERENCED_PARAMETER(outLen);
    UNREFERENCED_PARAMETER(inLen);

    switch (code) {
    case IOCTL_SUNXI_OPTEE_FLUSH:
        WdfWaitLockAcquire(o->Lock, NULL);
        status = o->Started ? TeeToNt(FlushLocked(o)) : STATUS_DEVICE_NOT_READY;
        WdfWaitLockRelease(o->Lock);
        break;
    case IOCTL_SUNXI_OPTEE_STATUS:
        status = WdfRequestRetrieveOutputBuffer(request, sizeof(*st), (PVOID *)&st, NULL);
        if (!NT_SUCCESS(status)) break;
        WdfWaitLockAcquire(o->Lock, NULL);
        RtlZeroMemory(st, sizeof(*st));
        st->Version = 1;
        st->Session = o->Started ? o->Session : 0;
        st->OpenStatus = o->OpenStatus;
        st->LastFlushResult = o->LastFlushResult;
        st->Flushes = o->Flushes;
        st->ShmBase = o->ShmBase;
        st->ShmSize = o->ShmSize;
        st->AreaOffset = o->AreaOffset;
        st->AreaSize = o->AreaSize;
        WdfWaitLockRelease(o->Lock);
        info = sizeof(*st);
        break;
    default:
        break;
    }
    WdfRequestCompleteWithInformation(request, status, info);
}

NTSTATUS OpteeDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_IO_QUEUE_CONFIG queue;
    WDF_WORKITEM_CONFIG work;
    UCHAR shutdown = IRP_MJ_SHUTDOWN;
    WDFDEVICE device;
    OPTEE *o;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = OpteePrepareHardware;
    pnp.EvtDeviceReleaseHardware = OpteeReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(init, OpteeShutdown, IRP_MJ_SHUTDOWN, &shutdown, 0);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OPTEE);
    status = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;
    o = Optee(device);
    o->Device = device;
    KeInitializeSpinLock(&o->PendingLock);
    InitializeListHead(&o->Pending);

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWaitLockCreate(&attr, &o->Lock);
    if (!NT_SUCCESS(status)) return status;

    WDF_WORKITEM_CONFIG_INIT(&work, OpteeDiskWork);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWorkItemCreate(&work, &attr, &o->DiskWork);
    if (!NT_SUCCESS(status)) return status;

    WDF_WORKITEM_CONFIG_INIT(&work, OpteeFlushWork);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWorkItemCreate(&work, &attr, &o->FlushWork);
    if (!NT_SUCCESS(status)) return status;

    {
        WDF_TIMER_CONFIG timer;
        WDF_TIMER_CONFIG_INIT_PERIODIC(&timer, OpteeFlushTimer, STMM_FLUSH_PERIOD_MS);
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = device;
        status = WdfTimerCreate(&timer, &attr, &o->FlushTimer);
        if (!NT_SUCCESS(status)) return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchParallel);
    queue.EvtIoDeviceControl = OpteeIoctl;
    status = WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;

    status = IoRegisterShutdownNotification(WdfDeviceWdmGetDeviceObject(device));
    if (!NT_SUCCESS(status)) return status;
    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_OPTEE, NULL);
}

VOID OpteeUnload(WDFDRIVER driver)
{
    UNREFERENCED_PARAMETER(driver);
    SunxiLogUnregister();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    SunxiLogRegister();
    WDF_DRIVER_CONFIG_INIT(&config, OpteeDeviceAdd);
    config.EvtDriverUnload = OpteeUnload;
    status = WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

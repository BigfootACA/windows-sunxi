/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <TraceLoggingProvider.h>
#include "gpu_power_client.hxx"
#include "gpu_backend.hxx"
extern "C" {
#include "../../../lib/sunxi_common/sunxi_log.h"
#include "pvr_regs.h"
#include "pvr_bvnc.h"
}

namespace {

constexpr LONGLONG kA733GpuMmioBase = 0x01800000LL;
constexpr ULONG    kA733GpuIdMapLen = 0x1000u;

VOID OnGpuPowerNotify(PVOID ctx, SUNXI_GPU_POWER_STATE newState)
{
    auto *c = static_cast<SUNXI_GPU_POWER_CLIENT *>(ctx);
    if (!c) return;
    if (newState != SunxiGpuPowerReady) {
        InterlockedExchange(&c->Revoked, 1);
    }
}

NTSTATUS QueryGpuPowerInterface(PDEVICE_OBJECT target, PINTERFACE out, USHORT size, USHORT version)
{
    KEVENT event;
    KeInitializeEvent(&event, NotificationEvent, FALSE);

    IO_STATUS_BLOCK iosb = {};
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, target, nullptr, 0u, nullptr, &event, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_GPU_POWER_INTERFACE;
    sp->Parameters.QueryInterface.Size = size;
    sp->Parameters.QueryInterface.Version = version;
    sp->Parameters.QueryInterface.Interface = out;
    sp->Parameters.QueryInterface.InterfaceSpecificData = nullptr;

    NTSTATUS s = IoCallDriver(target, irp);
    if (s == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, nullptr);
        s = iosb.Status;
    }
    return s;
}

} // namespace

NTSTATUS SunxiGpuPowerClientConnect(SUNXI_GPU_POWER_CLIENT *client)
{
    if (!client) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(client, sizeof(*client));

    PZZWSTR list = nullptr;
    NTSTATUS s = IoGetDeviceInterfaces(&GUID_SUNXI_GPU_POWER_INTERFACE, nullptr, 0u, &list);
    if (!NT_SUCCESS(s) || !list || list[0] == L'\0') {
        if (list) ExFreePool(list);
        return NT_SUCCESS(s) ? STATUS_OBJECT_NAME_NOT_FOUND : s;
    }

    UNICODE_STRING sym;
    RtlInitUnicodeString(&sym, list);
    PFILE_OBJECT fileObj = nullptr;
    PDEVICE_OBJECT devObj = nullptr;
    s = IoGetDeviceObjectPointer(&sym, FILE_READ_ATTRIBUTES, &fileObj, &devObj);
    ExFreePool(list);
    if (!NT_SUCCESS(s)) return s;

    /* v2 (GPU DVFS) first; a v1 provider refuses it, then ask for v1. */
    SUNXI_GPU_POWER_INTERFACE_V2 iface2 = {};
    SUNXI_GPU_POWER_INTERFACE iface = {};
    s = QueryGpuPowerInterface(devObj, reinterpret_cast<PINTERFACE>(&iface2),
                               static_cast<USHORT>(sizeof(iface2)), SUNXI_GPU_POWER_INTERFACE_VERSION_2);
    if (NT_SUCCESS(s) && iface2.V1.Header.Version >= SUNXI_GPU_POWER_INTERFACE_VERSION_2 &&
        iface2.V1.Header.Size >= sizeof(iface2)) {
        iface = iface2.V1;
        client->QueryPerformance = iface2.QueryPerformance;
        client->SetPerformance = iface2.SetPerformance;
    } else {
        if (NT_SUCCESS(s) && iface2.V1.Header.InterfaceDereference) {
            iface2.V1.Header.InterfaceDereference(iface2.V1.Header.Context);
        }
        s = QueryGpuPowerInterface(devObj, reinterpret_cast<PINTERFACE>(&iface),
                                   static_cast<USHORT>(sizeof(iface)), SUNXI_GPU_POWER_INTERFACE_VERSION);
    }
    if (!NT_SUCCESS(s) || !iface.Acquire || !iface.Release || !iface.QueryStatus) {
        if (NT_SUCCESS(s) && iface.Header.InterfaceDereference) {
            iface.Header.InterfaceDereference(iface.Header.Context);
        }
        ObDereferenceObject(fileObj);
        client->QueryPerformance = nullptr;
        client->SetPerformance = nullptr;
        return NT_SUCCESS(s) ? STATUS_NOT_SUPPORTED : s;
    }

    client->FileObj = fileObj;
    client->TargetDev = devObj;
    client->Iface = iface;
    client->Bound = true;

    if (iface.RegisterNotify) {
        NTSTATUS ns = iface.RegisterNotify(iface.Header.Context, OnGpuPowerNotify, client);
        client->NotifyRegistered = NT_SUCCESS(ns);
    }
    return STATUS_SUCCESS;
}

VOID SunxiGpuPowerClientDisconnect(SUNXI_GPU_POWER_CLIENT *client)
{
    if (!client || !client->Bound) return;

    if (client->LeaseHeld) {
        SunxiGpuPowerClientRelease(client);
    }
    if (client->NotifyRegistered && client->Iface.UnregisterNotify) {
        client->Iface.UnregisterNotify(client->Iface.Header.Context, OnGpuPowerNotify, client);
        client->NotifyRegistered = false;
    }
    if (client->Iface.Header.InterfaceDereference) {
        client->Iface.Header.InterfaceDereference(client->Iface.Header.Context);
    }
    if (client->FileObj) {
        ObDereferenceObject(client->FileObj);
    }
    RtlZeroMemory(client, sizeof(*client));
}

NTSTATUS SunxiGpuPowerClientAcquire(SUNXI_GPU_POWER_CLIENT *client, SUNXI_GPU_POWER_LEASE *outLease)
{
    if (!client || !client->Bound || !client->Iface.Acquire) return STATUS_DEVICE_NOT_READY;
    if (client->LeaseHeld) {
        if (outLease) *outLease = client->Lease;
        return STATUS_SUCCESS;
    }

    InterlockedExchange(&client->Revoked, 0);
    SUNXI_GPU_POWER_LEASE lease = {};
    NTSTATUS s = client->Iface.Acquire(client->Iface.Header.Context, &lease);
    if (!NT_SUCCESS(s)) {
        if (outLease) *outLease = lease;
        return s;
    }

    if (lease.Size < sizeof(lease) ||
        lease.Version != SUNXI_GPU_POWER_INTERFACE_VERSION ||
        lease.State != SunxiGpuPowerReady ||
        lease.LeaseToken == 0ULL ||
        lease.CoreClockHz == 0u) {
        if (lease.LeaseToken != 0ULL && client->Iface.Release) {
            client->Iface.Release(client->Iface.Header.Context, lease.LeaseToken);
        }
        if (outLease) *outLease = lease;
        return STATUS_DEVICE_POWER_FAILURE;
    }

    client->Lease = lease;
    client->LeaseHeld = true;
    if (outLease) *outLease = lease;
    return STATUS_SUCCESS;
}

VOID SunxiGpuPowerClientRelease(SUNXI_GPU_POWER_CLIENT *client)
{
    if (!client || !client->Bound || !client->LeaseHeld) return;
    const ULONGLONG token = client->Lease.LeaseToken;
    client->LeaseHeld = false;
    client->Lease.LeaseToken = 0ULL;
    client->Lease.State = SunxiGpuPowerOff;
    if (token != 0ULL && client->Iface.Release) {
        client->Iface.Release(client->Iface.Header.Context, token);
    }
}

NTSTATUS SunxiGpuPowerClientQueryStatus(SUNXI_GPU_POWER_CLIENT *client, SUNXI_GPU_POWER_LEASE *outStatus)
{
    if (!client || !client->Bound || !client->Iface.QueryStatus || !outStatus) {
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(outStatus, sizeof(*outStatus));
    return client->Iface.QueryStatus(client->Iface.Header.Context, outStatus);
}

VOID SunxiGpuRunPowerLeaseSelfTest(SUNXI_GPU_BACKEND *gpu)
{
    SUNXI_GPU_POWER_CLIENT client = {};
    NTSTATUS s = SunxiGpuPowerClientConnect(&client);
    TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
        TraceLoggingString("Connect", "Step"),
        TraceLoggingNTStatus(s, "Status"),
        TraceLoggingBoolean(client.Bound, "Bound"),
        TraceLoggingBoolean(client.NotifyRegistered, "NotifyRegistered"));
    if (!NT_SUCCESS(s)) return;

    SUNXI_GPU_POWER_LEASE stBefore = {};
    NTSTATUS q0 = SunxiGpuPowerClientQueryStatus(&client, &stBefore);
    TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
        TraceLoggingString("QueryBefore", "Step"),
        TraceLoggingNTStatus(q0, "Status"),
        TraceLoggingUInt32(stBefore.State, "State"),
        TraceLoggingUInt32(stBefore.CoreClockHz, "CoreClockHz"),
        TraceLoggingHexUInt64(stBefore.LeaseToken, "Token"));

    SUNXI_GPU_POWER_LEASE lease = {};
    NTSTATUS acq = SunxiGpuPowerClientAcquire(&client, &lease);
    TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
        TraceLoggingString("Acquire", "Step"),
        TraceLoggingNTStatus(acq, "Status"),
        TraceLoggingUInt32(lease.State, "State"),
        TraceLoggingUInt32(lease.CoreClockHz, "CoreClockHz"),
        TraceLoggingUInt32(lease.PhysAddrBits, "PhysAddrBits"),
        TraceLoggingBoolean(lease.CacheCoherent != FALSE, "CacheCoherent"),
        TraceLoggingBoolean(lease.IommuEnabled != FALSE, "IommuEnabled"),
        TraceLoggingHexUInt64(lease.LeaseToken, "Token"));

    /* Fail-closed: NEVER touch 0x01800000 unless Acquire returned SunxiGpuPowerReady. */
    if (NT_SUCCESS(acq) && client.LeaseHeld && InterlockedCompareExchange(&client.Revoked, 0, 0) == 0) {
        PUCHAR regBase = nullptr;
        bool tempMapped = false;

        if (gpu && gpu->Mapped && gpu->RegBase && PvrRegOffsetFits(PVR_CR_CORE_ID_PBVNC, 8u, gpu->RegLength)) {
            regBase = gpu->RegBase;
        } else {
            PHYSICAL_ADDRESS pa = {};
            pa.QuadPart = kA733GpuMmioBase;
            regBase = static_cast<PUCHAR>(MmMapIoSpaceEx(pa, kA733GpuIdMapLen, PAGE_READWRITE | PAGE_NOCACHE));
            tempMapped = (regBase != nullptr);
        }

        if (regBase && InterlockedCompareExchange(&client.Revoked, 0, 0) == 0) {
            const ULONG lo = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(regBase + PVR_CR_CORE_ID_PBVNC));
            const ULONG hi = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(regBase + PVR_CR_CORE_ID_PBVNC + 4u));
            const ULONGLONG rawBvnc = static_cast<ULONGLONG>(lo) | (static_cast<ULONGLONG>(hi) << 32);

            PVR_BVNC bvnc = {};
            PvrDecodePbvncReg(rawBvnc, &bvnc);
            PVR_CORE_PROFILE prof = {};
            PvrResolveProfile(&bvnc, &prof);
            char fwName[40] = {};
            PvrFormatFirmwareName(&bvnc, fwName, sizeof(fwName));

            TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
                TraceLoggingString("ReadBvnc", "Step"),
                TraceLoggingNTStatus(STATUS_SUCCESS, "Status"),
                TraceLoggingHexUInt64(rawBvnc, "BvncHex"),
                TraceLoggingUInt32(bvnc.b, "B"),
                TraceLoggingUInt32(bvnc.v, "V"),
                TraceLoggingUInt32(bvnc.n, "N"),
                TraceLoggingUInt32(bvnc.c, "C"),
                TraceLoggingString(prof.name, "CoreName"),
                TraceLoggingString(fwName, "FwName"));
        } else {
            TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
                TraceLoggingString("ReadBvnc", "Step"),
                TraceLoggingNTStatus(regBase ? STATUS_DEVICE_POWER_FAILURE : STATUS_INSUFFICIENT_RESOURCES, "Status"),
                TraceLoggingBoolean(InterlockedCompareExchange(&client.Revoked, 0, 0) != 0, "Revoked"));
        }

        if (tempMapped && regBase) {
            MmUnmapIoSpace(regBase, kA733GpuIdMapLen);
        }

        const ULONGLONG relToken = client.Lease.LeaseToken;
        SunxiGpuPowerClientRelease(&client);
        TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
            TraceLoggingString("Release", "Step"),
            TraceLoggingNTStatus(STATUS_SUCCESS, "Status"),
            TraceLoggingHexUInt64(relToken, "Token"));
    }

    SUNXI_GPU_POWER_LEASE stAfter = {};
    NTSTATUS q1 = SunxiGpuPowerClientQueryStatus(&client, &stAfter);
    TraceLoggingWrite(SunxiTrace, "GpuLeaseSelfTest",
        TraceLoggingString("QueryAfter", "Step"),
        TraceLoggingNTStatus(q1, "Status"),
        TraceLoggingUInt32(stAfter.State, "State"),
        TraceLoggingUInt32(stAfter.CoreClockHz, "CoreClockHz"),
        TraceLoggingHexUInt64(stAfter.LeaseToken, "Token"));

    SunxiGpuPowerClientDisconnect(&client);
}

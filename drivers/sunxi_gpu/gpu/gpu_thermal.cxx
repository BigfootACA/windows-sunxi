/* SPDX-License-Identifier: GPL-2.0-or-later */
// GPU thermal cap for the DVFS governor; see gpu_thermal.hxx.
#include <ntddk.h>
#include <TraceLoggingProvider.h>
#include <initguid.h>
#include "gpu_thermal.hxx"
#include "../../sunxi_thermal_sensor/sunxi_ths_interface.h"
#include "../../../lib/sunxi_common/sunxi_log.h"
#include "gpu_log.hxx"

ULONG g_SunxiGpuThermalCap = 1u;

namespace {

constexpr ULONG kGpuChannel     = 4u;        /* sun60iw2p1 DT: gpu_thermal_zone thermal-sensors = <&ths 4> */
constexpr ULONG kTargetDeciK    = 3632u;     /* 90 C, gpu_target */
constexpr ULONG kResumeDeciK    = 3582u;     /* 85 C */
constexpr ULONG kCriticalDeciK  = 3832u;     /* 110 C, gpu_crit */
constexpr ULONG kMaxSteps       = 3u;        /* map1: cooling states 0..3 */
constexpr ULONG kCheckWindows   = 10u;       /* governor calls are 100 ms apart: check every second */
constexpr ULONG kRetryWindows   = 100u;      /* no sensor yet: look again after 10 s */

PFILE_OBJECT g_File;
PDEVICE_OBJECT g_Device;
KMUTEX g_Lock;
volatile LONG g_LockState; /* 0 = uninit, 1 = init, 2 = ready */
ULONG g_Steps;           /* current cap: levels below the top */
ULONG g_Calls;
ULONG g_NextCheck;
volatile LONG g_LastDeciK;
ULONGLONG g_LastReadTime;

constexpr ULONGLONG kCacheTtl100ns = 10000000ULL; /* 1 s */

VOID EnsureLock()
{
    LONG s = InterlockedCompareExchange(&g_LockState, 1, 0);
    if (s == 0) {
        KeInitializeMutex(&g_Lock, 0);
        InterlockedExchange(&g_LockState, 2);
    } else {
        while (InterlockedCompareExchange(&g_LockState, 2, 2) != 2) {
            YieldProcessor();
        }
    }
}

VOID CloseLocked()
{
    if (g_File) ObDereferenceObject(g_File);
    g_File = nullptr;
    g_Device = nullptr;
}

/* The single GUID_SUNXI_THS_CHANNELS instance, or nothing. */
BOOLEAN Open()
{
    if (g_Device) return TRUE;
    PZZWSTR list = nullptr;
    if (!NT_SUCCESS(IoGetDeviceInterfaces(&GUID_SUNXI_THS_CHANNELS, nullptr, 0, &list)) || !list) return FALSE;
    BOOLEAN ok = FALSE;
    if (*list && !list[wcslen(list) + 1]) {
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, list);
        ok = NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &g_File, &g_Device));
        if (!ok) { g_File = nullptr; g_Device = nullptr; }
    }
    ExFreePool(list);
    return ok;
}

/* The GPU channel in tenths of kelvin, or 0. */
ULONG Read()
{
    if (!Open()) return 0u;
    SUNXI_THS_CHANNELS out = {};
    KEVENT done;
    IO_STATUS_BLOCK io = {};
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_SUNXI_THS_READ_CHANNELS, g_Device, nullptr, 0,
                                             &out, sizeof(out), TRUE, &done, &io);
    if (!irp) return 0u;
    IoGetNextIrpStackLocation(irp)->FileObject = g_File;
    NTSTATUS s = IoCallDriver(g_Device, irp);
    if (s == STATUS_PENDING) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = -10000LL * 200;  /* the owner answers from its own lock; 200 ms is generous */
        if (KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, nullptr);
            return 0u;
        }
        s = io.Status;
    }
    if (!NT_SUCCESS(s)) {
        /* The owner went away (disable / removal): reopen next time. */
        if (s != STATUS_DEVICE_NOT_READY) CloseLocked();
        return 0u;
    }
    if (io.Information != sizeof(out) || out.Version != SUNXI_THS_CHANNELS_VERSION || out.Count <= kGpuChannel) return 0u;
    const ULONG dk = out.DeciKelvin[kGpuChannel];
    return (dk > 2531u && dk < 4231u) ? dk : 0u;  /* -20 .. 150 C, else not a reading */
}

} // namespace

ULONG SunxiGpuThermalLastDeciK()
{
    return (ULONG)InterlockedCompareExchange(&g_LastDeciK, 0, 0);
}

ULONG SunxiGpuThermalReadDeciK()
{
    const ULONG cached = (ULONG)InterlockedCompareExchange(&g_LastDeciK, 0, 0);
    const ULONGLONG now = KeQueryInterruptTime();
    if (cached != 0u && g_LastReadTime != 0ULL && (now - g_LastReadTime) < kCacheTtl100ns) {
        return cached;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return cached;
    }
    EnsureLock();
    KeWaitForSingleObject(&g_Lock, Executive, KernelMode, FALSE, nullptr);
    const ULONGLONG nowLocked = KeQueryInterruptTime();
    ULONG dk = (ULONG)InterlockedCompareExchange(&g_LastDeciK, 0, 0);
    if (dk == 0u || g_LastReadTime == 0ULL || (nowLocked - g_LastReadTime) >= kCacheTtl100ns) {
        dk = Read();
        if (dk != 0u) {
            InterlockedExchange(&g_LastDeciK, (LONG)dk);
            g_LastReadTime = nowLocked;
        }
    }
    KeReleaseMutex(&g_Lock, FALSE);
    return dk;
}

VOID SunxiGpuThermalClose()
{
    if (InterlockedCompareExchange(&g_LockState, 2, 2) == 2 && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeWaitForSingleObject(&g_Lock, Executive, KernelMode, FALSE, nullptr);
        CloseLocked();
        KeReleaseMutex(&g_Lock, FALSE);
    } else {
        CloseLocked();
    }
}

ULONG SunxiGpuThermalLimit(ULONG want, ULONG top)
{
    if (!g_SunxiGpuThermalCap) return want;
    if (++g_Calls >= g_NextCheck) {
        EnsureLock();
        KeWaitForSingleObject(&g_Lock, Executive, KernelMode, FALSE, nullptr);
        const ULONG dk = Read();
        const BOOLEAN hasDevice = g_Device != nullptr;
        const ULONG prevDk = (ULONG)InterlockedCompareExchange(&g_LastDeciK, (LONG)dk, (LONG)g_LastDeciK);
        if (dk != 0u) g_LastReadTime = KeQueryInterruptTime();
        KeReleaseMutex(&g_Lock, FALSE);

        const ULONG oldSteps = g_Steps;
        const ULONG maxSteps = top < kMaxSteps ? top : kMaxSteps;
        g_NextCheck = g_Calls + (dk || hasDevice ? kCheckWindows : kRetryWindows);
        if (!dk) {
            g_Steps = 0u;                       /* no reading: no cap */
        } else if (dk >= kCriticalDeciK) {
            g_Steps = top;                      /* cooling state 3: the lowest level */
        } else if (dk >= kTargetDeciK) {
            if (g_Steps < maxSteps) ++g_Steps;
            if (g_Steps > maxSteps) g_Steps = maxSteps;   /* coming down from critical */
        } else if (dk < kResumeDeciK && g_Steps > 0u) {
            --g_Steps;
        }
        if (g_Steps != oldSteps || (dk == 0u) != (prevDk == 0u)) {
            TraceLoggingWrite(SunxiTrace, "GpuThermalCap",
                TraceLoggingUInt32(dk, "DeciKelvin"),
                TraceLoggingUInt32(oldSteps, "FromSteps"),
                TraceLoggingUInt32(g_Steps, "ToSteps"),
                TraceLoggingUInt32(top - (g_Steps < top ? g_Steps : top), "MaxLevel"));
        }
    }
    const ULONG cap = top - (g_Steps < top ? g_Steps : top);
    return want < cap ? want : cap;
}

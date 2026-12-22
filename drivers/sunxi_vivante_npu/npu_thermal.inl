/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NPU thermal sensor integration (THS channel 2 on A733 / sun60iw2p1).
 * Reads GUID_SUNXI_THS_CHANNELS / IOCTL_SUNXI_THS_READ_CHANNELS from
 * sunxi_thermal_sensor (RADXA510), exposes live temperature via WDDM/MCDM
 * DXGKQAITYPE_ADAPTERPERFDATA, and enforces thermal backoff/critical trip
 * before submitting NPU transactions.
 */
#define NPU_THS_CHANNEL       2u     /* sun60iw2p1 DT: npu_thermal_zone thermal-sensors = <&ths 2> */
#define NPU_THS_TARGET_DK     3632u  /* 90.0 C warning / throttle */
#define NPU_THS_RESUME_DK     3582u  /* 85.0 C clear throttle */
#define NPU_THS_CRITICAL_DK   3832u  /* 110.0 C critical trip */
#define NPU_THS_CACHE_TTL     10000000ULL /* 1 s in 100 ns units */
#define NPU_THS_RETRY_TTL     50000000ULL /* 5 s retry when sensor absent */

static void NpuThermalInit(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    KeInitializeMutex(&a->Thermal.Lock, 0);
    a->Thermal.File = NULL;
    a->Thermal.Device = NULL;
    a->Thermal.LastReadTime = 0;
    a->Thermal.LastRetryTime = 0;
    a->Thermal.LastDeciK = 0;
    a->Thermal.Throttled = FALSE;
#else
    (void)a;
#endif
}

static void NpuThermalCloseLocked(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    if (a->Thermal.File) {
        ObDereferenceObject(a->Thermal.File);
        a->Thermal.File = NULL;
    }
    a->Thermal.Device = NULL;
#else
    (void)a;
#endif
}

static void NpuThermalClose(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeWaitForSingleObject(&a->Thermal.Lock, Executive, KernelMode, FALSE, NULL);
        NpuThermalCloseLocked(a);
        KeReleaseMutex(&a->Thermal.Lock, FALSE);
    } else {
        NpuThermalCloseLocked(a);
    }
#else
    (void)a;
#endif
}

#ifdef _KERNEL_MODE
static BOOLEAN NpuThermalOpenLocked(NPU_ADAPTER *a)
{
    if (a->Thermal.Device) return TRUE;
    PZZWSTR list = NULL;
    if (!NT_SUCCESS(IoGetDeviceInterfaces(&GUID_SUNXI_THS_CHANNELS, NULL, 0, &list)) || !list) {
        return FALSE;
    }
    BOOLEAN ok = FALSE;
    if (*list && !list[wcslen(list) + 1]) {
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, list);
        ok = NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &a->Thermal.File, &a->Thermal.Device));
        if (!ok) {
            a->Thermal.File = NULL;
            a->Thermal.Device = NULL;
        }
    }
    ExFreePool(list);
    return ok;
}

static ULONG NpuThermalQueryLocked(NPU_ADAPTER *a)
{
    if (!NpuThermalOpenLocked(a)) return 0u;
    SUNXI_THS_CHANNELS out;
    RtlZeroMemory(&out, sizeof(out));
    KEVENT done;
    IO_STATUS_BLOCK io;
    RtlZeroMemory(&io, sizeof(io));
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_SUNXI_THS_READ_CHANNELS, a->Thermal.Device,
                                             NULL, 0, &out, sizeof(out), TRUE, &done, &io);
    if (!irp) return 0u;
    IoGetNextIrpStackLocation(irp)->FileObject = a->Thermal.File;
    NTSTATUS st = IoCallDriver(a->Thermal.Device, irp);
    if (st == STATUS_PENDING) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = -10000LL * 200; /* 200 ms */
        if (KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
            return 0u;
        }
        st = io.Status;
    }
    if (!NT_SUCCESS(st)) {
        if (st != STATUS_DEVICE_NOT_READY) NpuThermalCloseLocked(a);
        return 0u;
    }
    if (io.Information != sizeof(out) || out.Version != SUNXI_THS_CHANNELS_VERSION ||
        out.Count <= NPU_THS_CHANNEL) {
        return 0u;
    }
    const ULONG dk = out.DeciKelvin[NPU_THS_CHANNEL];
    return (dk > 2531u && dk < 4231u) ? dk : 0u; /* -20 .. 150 C */
}
#endif

ULONG NpuThermalReadDeciK(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    if (!a) return 0u;
    const ULONG cached = (ULONG)InterlockedCompareExchange(&a->Thermal.LastDeciK, 0, 0);
    const ULONGLONG now = KeQueryInterruptTime();
    if (cached != 0u && a->Thermal.LastReadTime != 0ULL &&
        (now - a->Thermal.LastReadTime) < NPU_THS_CACHE_TTL) {
        return cached;
    }
    if (cached == 0u && a->Thermal.LastRetryTime != 0ULL &&
        (now - a->Thermal.LastRetryTime) < NPU_THS_RETRY_TTL) {
        return 0u;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return cached;

    KeWaitForSingleObject(&a->Thermal.Lock, Executive, KernelMode, FALSE, NULL);
    const ULONGLONG nowLocked = KeQueryInterruptTime();
    ULONG dk = (ULONG)InterlockedCompareExchange(&a->Thermal.LastDeciK, 0, 0);
    if (dk == 0u || a->Thermal.LastReadTime == 0ULL ||
        (nowLocked - a->Thermal.LastReadTime) >= NPU_THS_CACHE_TTL) {
        dk = NpuThermalQueryLocked(a);
        if (dk != 0u) {
            const BOOLEAN wasThrottled = a->Thermal.Throttled;
            InterlockedExchange(&a->Thermal.LastDeciK, (LONG)dk);
            a->Thermal.LastReadTime = nowLocked;
            a->Thermal.LastRetryTime = 0;
            if (dk >= NPU_THS_TARGET_DK) a->Thermal.Throttled = TRUE;
            else if (dk < NPU_THS_RESUME_DK) a->Thermal.Throttled = FALSE;
            if (a->Thermal.Throttled != wasThrottled) {
                TraceLoggingWrite(SunxiTrace, "NpuThermal",
                    TraceLoggingUInt32(dk, "DeciKelvin"),
                    TraceLoggingBoolean(a->Thermal.Throttled, "Throttled"));
            }
        } else {
            a->Thermal.LastRetryTime = nowLocked;
        }
    }
    KeReleaseMutex(&a->Thermal.Lock, FALSE);
    return dk;
#else
    (void)a;
    return 0u;
#endif
}

NTSTATUS NpuThermalGate(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    if (!a || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_SUCCESS;
    const ULONG dk = NpuThermalReadDeciK(a);
    if (dk >= NPU_THS_CRITICAL_DK) {
        TraceLoggingWrite(SunxiTrace, "NpuThermalCritical", TraceLoggingUInt32(dk, "DeciKelvin"));
        return STATUS_DEVICE_NOT_READY;
    }
    if (a->Thermal.Throttled) {
        LARGE_INTEGER delay;
        delay.QuadPart = -50000LL; /* 5 ms cooling backoff when >= 90 C */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
#else
    (void)a;
#endif
    return STATUS_SUCCESS;
}

#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "sunxi_gpu_power_interface.h"

struct SUNXI_GPU_BACKEND;

/*
 * Kernel-mode client for sunxi_pep's GUID_SUNXI_GPU_POWER_INTERFACE v1.
 *
 * Strictly fail-closed:
 *   - Discovers provider via IoGetDeviceInterfaces + IRP_MN_QUERY_INTERFACE.
 *   - Never permits GPU MMIO (0x01800000) access before Acquire() returns
 *     STATUS_SUCCESS with State == SunxiGpuPowerReady and non-zero LeaseToken.
 *   - Registers DISPATCH_LEVEL-safe revocation callback so any unsolicited
 *     power-down immediately blocks further MMIO reads.
 */

struct SUNXI_GPU_POWER_CLIENT {
    PFILE_OBJECT FileObj;
    PDEVICE_OBJECT TargetDev;
    SUNXI_GPU_POWER_INTERFACE Iface;
    /* Interface v2 (GPU DVFS); nullptr with a v1 provider. */
    NTSTATUS (*QueryPerformance)(PVOID Context, SUNXI_GPU_PERF_INFO *Info);
    NTSTATUS (*SetPerformance)(PVOID Context, ULONGLONG LeaseToken, ULONG Level, ULONG *CoreClockHz);
    SUNXI_GPU_POWER_LEASE Lease;
    volatile LONG Revoked;
    bool Bound;
    bool NotifyRegistered;
    bool LeaseHeld;
};

NTSTATUS SunxiGpuPowerClientConnect(SUNXI_GPU_POWER_CLIENT *client);
VOID SunxiGpuPowerClientDisconnect(SUNXI_GPU_POWER_CLIENT *client);
NTSTATUS SunxiGpuPowerClientAcquire(SUNXI_GPU_POWER_CLIENT *client, SUNXI_GPU_POWER_LEASE *outLease);
VOID SunxiGpuPowerClientRelease(SUNXI_GPU_POWER_CLIENT *client);
NTSTATUS SunxiGpuPowerClientQueryStatus(SUNXI_GPU_POWER_CLIENT *client, SUNXI_GPU_POWER_LEASE *outStatus);

/*
 * End-to-end self-test triggered when Parameters\GpuLeaseSelfTest == 1:
 *   1. Discover & QueryInterface(GUID_SUNXI_GPU_POWER_INTERFACE)
 *   2. QueryStatus -> RegisterNotify -> Acquire
 *   3. Only when Acquire returns SunxiGpuPowerReady, read CR_CORE_ID__PBVNC (0x01800020)
 *   4. UnregisterNotify -> Release -> QueryStatus -> Disconnect
 * Emits TraceLogging ("GpuLeaseSelfTest") at every step.
 */
VOID SunxiGpuRunPowerLeaseSelfTest(SUNXI_GPU_BACKEND *gpu);

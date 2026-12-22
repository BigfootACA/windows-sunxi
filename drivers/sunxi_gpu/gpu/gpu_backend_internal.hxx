#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <TraceLoggingProvider.h>
#include "gpu_backend.hxx"
#include "gpu_accel_clients.hxx"
#include "gpu_thermal.hxx"
#include "../sunxi_gpu_features.h"
extern "C" {
#include "../../../lib/sunxi_common/sunxi_log.h"
#include "gpu_log.hxx"
/* Exported by ntoskrnl, declared in ntifs.h only. */
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
}

/*
 * wddm_render_ddi.cxx (its header needs dispmprt.h, which these files do not
 * include): drops the pins of scan-out BOs the screen has left.
 */
VOID SunxiGpuWddmScanoutSweep();
bool SunxiGpuWddmMpoSupported();
bool SunxiGpuWddmVidMmBoSupported();
bool SunxiGpuWddm32SchedExtSupported();
NTSTATUS SunxiGpuWddmCreateBoFromVidMm(
    SUNXI_GPU_MEM_MGR *mem,
    ULONGLONG token,
    SIZE_T sizeBytes,
    ULONG flags,
    ULONG *outHandle,
    ULONGLONG *outPhys);
VOID SunxiGpuWddmDetachVidMmBo(ULONGLONG token, ULONG boHandle);

namespace sunxi_gpu_backend {

inline bool IsLeaseValid(const SUNXI_GPU_BACKEND *gpu)
{
    return gpu && gpu->Mapped && gpu->PowerLeaseHeld && gpu->RegBase &&
           (InterlockedCompareExchange(const_cast<volatile LONG *>(&gpu->PowerClient.Revoked), 0, 0) == 0);
}

/* Defined in gpu_backend.cxx */
bool ReadCr32(const SUNXI_GPU_BACKEND *gpu, ULONG offset, ULONG *out);
bool WriteCr32(const SUNXI_GPU_BACKEND *gpu, ULONG offset, ULONG val);
bool ReadCr64(const SUNXI_GPU_BACKEND *gpu, ULONG offset, ULONGLONG *out);
VOID ServiceFlGrow(SUNXI_GPU_BACKEND *gpu);
VOID ServiceFlRecon(SUNXI_GPU_BACKEND *gpu);

/* Defined in gpu_backend_pm.cxx */
VOID StartGovernor(SUNXI_GPU_BACKEND *gpu);
VOID StopGovernor(SUNXI_GPU_BACKEND *gpu);

} // namespace sunxi_gpu_backend

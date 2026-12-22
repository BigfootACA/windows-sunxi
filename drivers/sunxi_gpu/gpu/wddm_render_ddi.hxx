#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
extern "C" {
#include <dispmprt.h>
}

/*
 * Full WDDM Render Driver DDI (gated strictly by SUNXI_GPU_FEAT_GPU_RENDER = 0x0100).
 *
 * When SUNXI_GPU_FEAT_GPU_RENDER is explicitly opted into via Parameters\FeatureMask,
 * DriverEntry calls SunxiGpuInitializeWddmRenderDriver() instead of
 * DxgkInitializeDisplayOnlyDriver(), reusing every Display/VidPN/Cursor/Escape/ISR/DPC
 * callback from KMDDOD_INITIALIZATION_DATA and adding the full WDDM render DDI table.
 */
struct Adapter;

/* Parameters\ApertureCached: aperture allocations in cached memory (wddm_render_ddi.cxx). */
extern ULONG g_SunxiApertureCached;

/* Parameters\ZeroCopy: a present blt from a zero-copy surface into a DXGKRNL
 * aperture surface (staging / shadow) is a G2D job on the destination's own
 * pages, mapped through the IOMMU (docs/bringup/zero-copy-surfaces.md).
 * Default 1; 0 = the CPU copy (debugging only). */
extern ULONG g_SunxiZeroCopy;
extern ULONG g_SunxiGpuDstWrite;   /* Parameters\GpuDstWrite (default 1): GPU-written presents, SUNXI_WDDM_SHARE_ESC_GPUDST */
extern ULONG g_SunxiScanoutIommu;  /* Parameters\ScanoutIommu (default 1): display engine scan-out through the IOMMU */
extern ULONG g_SunxiGdiAccel;      /* Parameters\GdiAccel (default 1): GDI hardware acceleration */
/* Parameters\WddmInterface24 (default 0, experimental): DDI interface 2.4 instead of 2.0 at
 * WDDM 2.0, so DXGKRNL asks the perf data (docs/gpu-perf-counters.md). Read in DriverEntry. */
extern ULONG g_SunxiWddmInterface24;
/* Parameters\WddmGpuMmu (default 0): DX12 Phase 0 GpuMmu virtual addressing.
 * 0 = WDDM 2.0 physical mode; 1 = WDDM 2.0 + GpuMmu; 2 = WDDM 2.1 + GpuMmu. */
extern ULONG g_SunxiWddmGpuMmu;
/* Parameters\WddmMpo (default 1 when WddmGpuMmu >= 2): WDDM 2.1 MPO3 on DE352. */
extern ULONG g_SunxiWddmMpo;
/* Parameters\WddmTargetVersion (default 0x3200 = WDDM 3.2 when WddmGpuMmu >= 2 & WddmMpo != 0).
 * Fallback ladder: 3.2 -> 3.1 -> 3.0 -> 2.9 -> 2.7 -> 2.6 -> 2.2 -> 2.1. */
extern ULONG g_SunxiWddmTargetVersion;
/* Parameters\SunxiHags (default 1): WDDM 2.7+/3.2 HAGS Hardware Contexts & Hardware Queues (#82). */
extern ULONG g_SunxiHags;
/* Parameters\SunxiNativeFence (default 1): WDDM 3.1+/3.2 Native GPU Fence support (#82). */
extern ULONG g_SunxiNativeFence;
bool SunxiGpuWddmMpoSupported();
bool SunxiGpuWddm32SchedExtSupported();
VOID SunxiGpuWddmMpoGetStats(ULONG *outDiag, ULONG *outChecks, ULONG *outCheckNo, ULONG *outFlips, ULONG *outMultiFlips,
                             ULONG *outRejectCode, ULONG *outRejectAux);

/* Device stop: the worker of pipelined zero-copy presents finishes and leaves (PASSIVE_LEVEL). */
VOID SunxiGpuWddmZcStop();
/* Device stop: the WDDM native VidSch async submission worker drains and exits (PASSIVE_LEVEL). */
VOID SunxiGpuWddmVidSchStop();
/* SunxiGpuEscVidSchStats (op 57, sunxi_gpu_uapi.h): read-only VidSch submission statistics. */
NTSTATUS SunxiGpuWddmQueryVidSchStats(PVOID buf, ULONG bytes);
/* SunxiGpuEscNodeStats (op 58, sunxi_gpu_uapi.h): read-only 6-node WDDM scheduling telemetry (#77). */
NTSTATUS SunxiGpuWddmQueryNodeStats(PVOID buf, ULONG bytes);
/* SunxiGpuEscSchedExtStats (op 59, sunxi_gpu_uapi.h): WDDM 3.2 / HAGS / Native GPU Fence telemetry (#82). */
NTSTATUS SunxiGpuWddmQuerySchedExtStats(PVOID buf, ULONG bytes);

NTSTATUS SunxiGpuInitializeWddmRenderDriver(
    PDRIVER_OBJECT driverObject,
    PUNICODE_STRING registryPath,
    const KMDDOD_INITIALIZATION_DATA *dodBase,
    const WCHAR *serviceRegPath,
    bool wddm2);

VOID SunxiGpuWddmStartAdapter(Adapter *a);
VOID SunxiGpuWddmStopAdapter(Adapter *a);

/* Miniport DPC (DISPATCH_LEVEL), after SunxiGpuBackendDpc: completes the DMA
 * packets that tracked GPU jobs which have now finished (SUNXI_GPU_TRACK_CMD). */
VOID SunxiGpuWddmTrackDpc(Adapter *a);

/* SUNXI_WDDM_SHARE_ESC_WRITE / _READ (sunxi_wddm_alloc_priv.h). */
NTSTATUS SunxiGpuWddmShareEscape(Adapter *a, PVOID buf, ULONG bytes);
/* SunxiGpuEscScanoutBind (sunxi_gpu_uapi.h, "Direct scan-out"). */
NTSTATUS SunxiGpuWddmScanoutEscape(Adapter *a, PVOID buf, ULONG bytes);

/* Mesa VidMm-backed BOs (SUNXI_WDDM_ALLOC_MESA_BO / SUNXI_GPU_BO_FLAG_VIDMM_TOKEN). */
bool SunxiGpuWddmVidMmBoSupported();
NTSTATUS SunxiGpuWddmCreateBoFromVidMm(
    struct SUNXI_GPU_MEM_MGR *mem,
    ULONGLONG token,
    SIZE_T sizeBytes,
    ULONG flags,
    ULONG *outHandle,
    ULONGLONG *outPhys);
VOID SunxiGpuWddmDetachVidMmBo(ULONGLONG token, ULONG boHandle);

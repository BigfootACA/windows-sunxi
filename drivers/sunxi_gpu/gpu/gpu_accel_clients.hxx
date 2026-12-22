#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "../../sunxi_g2d/sunxi_g2d_interface.h"
#include "../../sunxi_cedar_ve/sunxi_cedar_ve_interface.h"
#include "sunxi_gpu_uapi.h"
#include "../../sunxi_deinterlacer/sunxi_deinterlacer_interface.h"

struct SUNXI_GPU_MEM_MGR;

/*
 * The accelerators beside the PowerVR: the G2D (sunxi_g2d, ACPI\RADXA910)
 * and the Cedar video engine (sunxi_cedar_ve, ACPI\RADXA900). Each is its
 * own KMDF driver that owns its registers, interrupt and power, and
 * publishes a kernel interface (direct calls with physical addresses).
 * sunxi_gpu is the client: it binds an interface when its device interface
 * arrives, drops it when it goes, and lets the engines work on GPU BOs.
 *
 * Neither driver has to be present. Unbound, every call answers
 * STATUS_DEVICE_NOT_READY and nothing else in sunxi_gpu changes.
 *
 * The video engine takes physical addresses of contiguous BOs below 4 GiB,
 * and, with its interface 3 and the IOMMU, IOVAs of any BO (VE_DEC0/1
 * translate for such slices; sunxi_gpu maps the BOs, gpu_bo.hxx
 * SunxiGpuBoPinEngine).
 *
 * The file object of the provider is held while bound: that keeps its device
 * (and the context the interface points into) alive. So that the provider
 * can still be removed or updated in place, sunxi_gpu watches the device it
 * bound (target device change) and lets go when the PnP manager asks.
 */
struct SUNXI_GPU_ACCEL_CLIENTS {
    KMUTEX Lock;                    /* binding, and one engine call at a time */
    BOOLEAN Initialized;
    ULONG EnabledMask;              /* SUNXI_GPU_ACCEL_ENABLE_* */
    PDRIVER_OBJECT DriverObject;    /* for the PnP registrations made while binding */

    /* Removal watch of the bound device: its registration, and the file
     * object it was made on (compared only; not referenced after query-remove). */
    PVOID G2dTargetNotify;
    PFILE_OBJECT G2dWatchedFile;
    PVOID VeTargetNotify;
    PFILE_OBJECT VeWatchedFile;

    /* G2D provider state */
    PVOID G2dPnpNotify;
    PFILE_OBJECT G2dFileObj;
    PDEVICE_OBJECT G2dDevObj;
    SUNXI_G2D_INTERFACE G2dIface;
    /* Interface 2, when the G2D driver offers it: only its video path is used
     * (RGB <-> RGB conversion between rectangles); its own reference. */
    SUNXI_G2D_INTERFACE2 G2dIface2;
    SUNXI_G2D_CAPS G2dCaps;
    BOOLEAN G2dBound;

    /* Cedar VE provider state */
    PVOID VePnpNotify;
    PFILE_OBJECT VeFileObj;
    PDEVICE_OBJECT VeDevObj;
    SUNXI_CEDAR_VE_INTERFACE VeIface;
    /* Interface 3, when the video engine driver offers it (IOVA slices:
     * scattered BOs through the IOMMU); its own reference. */
    SUNXI_CEDAR_VE_INTERFACE3 VeIface3;
    /* Interface 4, when offered (HEVC slices); its own reference. VeCaps
     * then come from its QueryCaps, which is the one that reports HEVC. */
    SUNXI_CEDAR_VE_INTERFACE4 VeIface4;
    SUNXI_VE_CAPS VeCaps;
    BOOLEAN VeBound;

    PVOID DiPnpNotify;
    PVOID DiTargetNotify;
    PFILE_OBJECT DiWatchedFile;
    PFILE_OBJECT DiFileObj;
    SUNXI_DEINTERLACER_INTERFACE DiIface;
    SUNXI_DEINTERLACER_CAPS DiCaps;
    BOOLEAN DiBound;
    BOOLEAN DiStopping;
    LIST_ENTRY DiStreams;
    ULONGLONG DiNextStream;

    volatile LONG64 G2dJobs;        /* operations the engine completed */
    volatile LONG64 G2dFailures;    /* refused by the checks, or failed in the engine */
    volatile LONG64 VeDone;         /* completions reported through the done callback */
    volatile LONG64 VeLastFence;    /* token of the last one */
    volatile LONG VeLastStatus;
};

#define SUNXI_GPU_ACCEL_ENABLE_G2D  (1u << 0)
#define SUNXI_GPU_ACCEL_ENABLE_VE   (1u << 1)
#define SUNXI_GPU_ACCEL_ENABLE_DI   (1u << 2)
#define SUNXI_GPU_ACCEL_ENABLE_ALL  (SUNXI_GPU_ACCEL_ENABLE_G2D | SUNXI_GPU_ACCEL_ENABLE_VE | SUNXI_GPU_ACCEL_ENABLE_DI)

/* Registry Parameters\AccelClients: SUNXI_GPU_ACCEL_ENABLE_* (default: all three). */
extern ULONG g_SunxiGpuAccelClients;
/*
 * Registry Parameters\VeIommu (default 1): the video engine works on any BO
 * through the IOMMU (engine IOVA cache, gpu_bo.hxx SunxiGpuBoPinEngine)
 * when its driver offers interface 3 and both sides find the IOMMU; 0 =
 * contiguous BOs only, as before (SUNXI_GPU_ACCEL_VE_FLAG_IOMMU stays 0).
 */
extern ULONG g_SunxiGpuVeIommu;

VOID SunxiGpuAccelClientsInit(SUNXI_GPU_ACCEL_CLIENTS *c);
/* PASSIVE_LEVEL. Binds what is there already and watches for the rest. */
VOID SunxiGpuAccelClientsStart(SUNXI_GPU_ACCEL_CLIENTS *c, PDRIVER_OBJECT drvObj, ULONG enabledMask);
VOID SunxiGpuAccelClientsStop(SUNXI_GPU_ACCEL_CLIENTS *c);

BOOLEAN SunxiGpuAccelHasG2d(const SUNXI_GPU_ACCEL_CLIENTS *c);
BOOLEAN SunxiGpuAccelHasVe(const SUNXI_GPU_ACCEL_CLIENTS *c);

/*
 * Kernel callers with physical addresses of their own (PASSIVE_LEVEL; each
 * call blocks until the engine is done or timed out).
 */
NTSTATUS SunxiGpuAccelG2dFillPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_FILL_DESC *desc);
NTSTATUS SunxiGpuAccelG2dBlitPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_BLIT_DESC *desc);
NTSTATUS SunxiGpuAccelG2dBlendPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_BLEND_DESC *desc);
NTSTATUS SunxiGpuAccelG2dRotatePhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_ROT_DESC *desc);
NTSTATUS SunxiGpuAccelG2dScaleCscPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_SCALE_CSC_DESC *desc);
NTSTATUS SunxiGpuAccelG2dVideoPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_VIDEO_DESC *desc);
NTSTATUS SunxiGpuAccelVeSubmitSlicePhys(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    const SUNXI_VE_SLICE_DESC *desc,
    ULONGLONG fenceToken,
    BOOLEAN asyncCb);

/* Escapes (sunxi_gpu_uapi.h, "Accelerators"). c may be nullptr: nothing is bound then. */
VOID SunxiGpuAccelEscQuery(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_ESC_ACCEL_QUERY *out);
NTSTATUS SunxiGpuAccelEscG2d(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_MEM_MGR *mem, const SUNXI_GPU_ESC_ACCEL_G2D *r);
/* r and userDesc (desc_bytes of it) are private copies; the out fields of r are filled in. */
NTSTATUS SunxiGpuAccelEscVeH264(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_H264 *r,
    const VOID *userDesc);
/* ACCEL_VE_HEVC, likewise (STATUS_DEVICE_NOT_READY without the video engine's interface 4). */
NTSTATUS SunxiGpuAccelEscVeHevc(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_HEVC *r,
    const VOID *userDesc);
/* ACCEL_VE_MPEG12, likewise. */
NTSTATUS SunxiGpuAccelEscVeMpeg12(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_MPEG12 *r,
    const VOID *userDesc);
/* ACCEL_VE_VP8, likewise. */
NTSTATUS SunxiGpuAccelEscVeVp8(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_VP8 *r,
    const VOID *userDesc);
/* ACCEL_VE_MPEG4, likewise. */
NTSTATUS SunxiGpuAccelEscVeMpeg4(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_MPEG4 *r,
    const VOID *userDesc);
/* ACCEL_VE_JPEG, likewise. */
NTSTATUS SunxiGpuAccelEscVeJpeg(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_JPEG *r,
    const VOID *userDesc);
/* ACCEL_VE_VP9, likewise. */
NTSTATUS SunxiGpuAccelEscVeVp9(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_VP9 *r,
    const VOID *userDesc);
/* ACCEL_VE_VC1, likewise. */
NTSTATUS SunxiGpuAccelEscVeVc1(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_VC1 *r,
    const VOID *userDesc);
NTSTATUS SunxiGpuEncodeNv12(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_ESC_VE_ENCODE *req);

VOID SunxiGpuAccelDiQuery(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_ESC_ACCEL_DI_QUERY *out);
NTSTATUS SunxiGpuAccelDiOpen(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_ESC_ACCEL_DI_OPEN *r);
NTSTATUS SunxiGpuAccelDiClose(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_GPU_ESC_ACCEL_DI_CLOSE *r);
NTSTATUS SunxiGpuAccelDiProcess(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_MEM_MGR *mem, SUNXI_GPU_ESC_ACCEL_DI *r);
VOID SunxiGpuAccelDiReap(SUNXI_GPU_ACCEL_CLIENTS *c);

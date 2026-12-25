/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include "cam_ring.h"
#include "../sunxi_iommu/sunxi_iommu_interface.h"

/*
 * Frame buffer ring allocation (IOMMU scattered cached pages or contiguous
 * WDF common buffer fallback) and ARM64 cache maintenance for VIN DMA.
 */

#define CAM_MAX_FRAME_BYTES             (32u * 1024u * 1024u)
#define CAM_RING_BUFFERS                4u              /* 4-slot ring for zero-copy borrow + Ready */
#define CAM_DMA_TOTAL_BYTES             (CAM_RING_BUFFERS * CAM_MAX_FRAME_BYTES)

C_ASSERT(CAM_RING_BUFFERS <= CAM_RING_MAX_SLOTS);

typedef enum _CAM_FRAMES_KIND {
    CamFramesNone = 0,
    CamFramesIommu,             /* scattered cached pages at an IOVA */
    CamFramesContiguous         /* WDF common buffer, physical address */
} CAM_FRAMES_KIND;

/* The frame ring of the current DMA job. Changed only under Lock with the DMA stopped. */
typedef struct _CAM_FRAMES {
    CAM_FRAMES_KIND Kind;
    ULONG Slots;
    ULONG SlotBytes;            /* page multiple; slot i at Va / Dma + i * SlotBytes */
    ULONG AuxOffsetBytes;       /* byte offset to 4 KiB VIPP0 load page (0 if none) */
    PUCHAR Va;
    ULONGLONG Dma;              /* what the VIN DMA is given: IOVA or physical */
    PMDL Mdl;                   /* IOMMU path */
    ULONG IovaPages;
    BOOLEAN Translating;        /* master CSI switched to translation for these pages */
    WDFCOMMONBUFFER Common;     /* contiguous path */
} CAM_FRAMES;

/* Private ISP0 workspace allocation (0x20300 bytes, IOMMU Master 2 or 32-bit contiguous). */
typedef struct _CAM_ISP_WORKSPACE {
    CAM_FRAMES_KIND Kind;
    ULONG Bytes;
    PUCHAR Va;
    ULONGLONG Dma;
    PMDL Mdl;
    ULONG IovaPages;
    BOOLEAN Translating;        /* master ISP (2) switched to translation */
    WDFCOMMONBUFFER Common;
} CAM_ISP_WORKSPACE;

typedef struct _CAM_FRAME_MGR {
    WDFDMAENABLER DmaEnabler;
    SUNXI_IOMMU_INTERFACE Iommu;    /* valid while IommuFile is held */
    PFILE_OBJECT IommuFile;
    CAM_FRAMES Frames;
    CAM_ISP_WORKSPACE IspWs;
} CAM_FRAME_MGR;

ULONG CamReadParameter(_In_ PCWSTR ValueName, _In_ ULONG Fallback);
VOID CamCacheCleanInvalidate(_In_ const VOID *Va, _In_ SIZE_T Bytes);

NTSTATUS CamFrameMgrAlloc(_Inout_ CAM_FRAME_MGR *Mgr, _In_ ULONG FrameBytes, _In_ ULONG Slots);
NTSTATUS CamFrameMgrAllocEx(
    _Inout_ CAM_FRAME_MGR *Mgr,
    _In_ ULONG FrameBytes,
    _In_ ULONG Slots,
    _In_ BOOLEAN IncludeVippPage);
VOID CamFrameMgrFree(_Inout_ CAM_FRAME_MGR *Mgr, _In_ BOOLEAN Powered);
NTSTATUS CamFrameMgrAllocIspWorkspace(_Inout_ CAM_FRAME_MGR *Mgr, _In_ ULONG Bytes);
VOID CamFrameMgrFreeIspWorkspace(_Inout_ CAM_FRAME_MGR *Mgr, _In_ BOOLEAN Powered);
VOID CamFrameMgrDropIommu(_Inout_ CAM_FRAME_MGR *Mgr);
VOID CamFrameMgrSlotForCpu(_In_ const CAM_FRAME_MGR *Mgr, _In_ ULONG Slot, _In_ SIZE_T Bytes);

static __inline ULONGLONG CamFrameMgrSlotDma(_In_ const CAM_FRAME_MGR *Mgr, _In_ ULONG Slot)
{
    return Mgr->Frames.Dma + (ULONGLONG)Slot * Mgr->Frames.SlotBytes;
}

static __inline PUCHAR CamFrameMgrSlotVa(_In_ const CAM_FRAME_MGR *Mgr, _In_ ULONG Slot)
{
    return Mgr->Frames.Va + (SIZE_T)Slot * Mgr->Frames.SlotBytes;
}

static __inline ULONGLONG CamFrameMgrVippLoadDma(_In_ const CAM_FRAME_MGR *Mgr)
{
    return Mgr->Frames.AuxOffsetBytes ? (Mgr->Frames.Dma + (ULONGLONG)Mgr->Frames.AuxOffsetBytes) : 0ULL;
}

static __inline PUCHAR CamFrameMgrVippLoadVa(_In_ const CAM_FRAME_MGR *Mgr)
{
    return Mgr->Frames.AuxOffsetBytes ? (Mgr->Frames.Va + (SIZE_T)Mgr->Frames.AuxOffsetBytes) : NULL;
}

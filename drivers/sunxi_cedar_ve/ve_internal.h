/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ve_hw.h"
#include "sunxi_cedar_ve_ioctl.h"
#include "sunxi_cedar_ve_interface.h"
#include "sunxi_ve_clock_interface.h"
#include "../sunxi_iommu/sunxi_iommu_interface.h"

/*
 * One physically contiguous buffer below 4 GiB. The bring-up path keeps
 * several small ones (bitstream, work memory, one per frame) instead of one
 * large pool: once the desktop has run for a while there is plenty of free
 * memory but rarely 32 MiB of it in one piece.
 */
typedef struct _VE_DMA_BUF {
    WDFCOMMONBUFFER Buf;        /* a common buffer (uncached on this SoC), or */
    PVOID Cached;               /* contiguous cached memory (frames: see VeCacheCleanInvalidate), or */
    PMDL Mdl;                   /* scattered cached pages behind the IOMMU (Pa is then the IOVA) */
    ULONG IommuPages;
    BOOLEAN CacheOps;           /* CPU-cached: clean after the CPU writes, before the engine reads; and so on */
    PUCHAR Va;
    ULONGLONG Pa;               /* the address the engine uses */
    ULONG Bytes;
} VE_DMA_BUF;

typedef struct _VE_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    PUCHAR Regs;
    SIZE_T RegBytes;
    ULONGLONG Version;
    ULONG Quirks;
    BOOLEAN Active;
    BOOLEAN ClockOnline, ClockPending;
    WDFTIMER ClockTimer;
    ULONGLONG ClockRetryAt, ClockDeadline;
    PFILE_OBJECT PepFile;
    SUNXI_VE_CLOCK_INTERFACE Pep;
    SUNXI_VE_CLOCK_STATE Clock;

    KMUTEX Lock;                    /* the engine, and everything below */
    KEVENT DoneEvent;
    volatile LONG LastIrqStatus;
    volatile LONG SlicesCompleted;
    volatile LONG Faults;

    KSPIN_LOCK CbLock;
    PFN_SUNXI_VE_DONE_CALLBACK DoneCb;
    PVOID DoneCbCtx;
    ULONGLONG ActiveFenceToken;
    BOOLEAN ActiveAsyncCb;
    ULONG IfaceWidthInMbs;          /* the engine is set up for SubmitSliceChecked at this width; 0 = not */
    ULONG IfaceCodec;               /* ... and for this codec (SUNXI_VE_CODEC) */
    /* The block whose status the interrupt reads: SunxiVeCodecH264, or SunxiVeCodecHevc while an HEVC slice is set up. */
    volatile LONG ActiveCodec;
    /* What the last job of the kernel interface did, for the CedarVeJob event (VeSubmitAnyChecked). */
    BOOLEAN DiagStarted;            /* the codec's start function returned true */
    ULONG DiagMode;                 /* VE_MODE right after the start */
    ULONG DiagStatusReg;            /* the block's raw status register when the wait ended (before any reset) */
    ULONG DiagRegs[6];              /* the block's bitstream / progress registers then (VeAnyDiagRegisters) */
    UINT32 DiagTop[64];             /* VE+0x000..0x0FC when the wait ended (CedarVeRegDump, failed jobs only) */
    UINT32 DiagBlock[64];           /* the codec block's 0x100 bytes then (MPEG 0x100, H.264 0x200, H.265 0x500) */
    LONG DiagDumps;                 /* register dumps traced (the first 8 failed jobs) */
    LONG DiagJobs[8];               /* jobs traced per codec (the first 16 and every 256th) */
    /*
     * CCU VE_BGR_REG (A733 UM 4.1.6.116, CCU 0x02002000 + 0x0A8C): bit 18
     * VE_DEC_RST, bit 2 VE_DEC_GATING; bits 16/0 are VE_ENC0's and are
     * kept. A job that never finished can leave the decoder wedged beyond
     * what VE+0x004 resets (the A7Z: H.264 failed afterwards with STATUS
     * 0x410100 until a reboot), so VeResetAfterSliceLocked pulses the bus
     * reset as the BSP's IOCTL_RESET_VE does (reset_control_reset). NULL:
     * not mapped (Parameters\CcuVeReset = 0).
     */
    volatile ULONG *CcuVeBgr;
    LONG CcuResets;

    /*
     * Bring-up buffers, sized for the stream at CONFIGURE and kept while
     * the handle that configured stays open (Owner); freed at its cleanup.
     */
    VE_DMA_BUF Bitstream;
    VE_DMA_BUF Work;                /* pic info, neighbour, deblock, intra prediction */
    /*
     * Per frame three buffers, VE_PLANE_*: luma, chroma, two fields of
     * motion data. Apart, the largest piece of a 1920x1080 frame is 2 MiB
     * instead of 3.3 MiB, which fragmented memory still has long after it
     * stopped having the latter.
     */
    VE_DMA_BUF Frame[SUNXI_VE_H264_MAX_FRAMES][3];
    LONG CachedFrames;              /* -1 not decided, 0 common buffers, 1 cached memory */

    /*
     * The IOMMU (sunxi_iommu), when there is one and Parameters\UseIommu
     * is not 0: the bring-up buffers are then scattered pages at IOVAs and
     * VE_DEC0/1 translate while a bring-up slice runs. Slices from the
     * kernel interface (sunxi_gpu): SubmitSlicePhys and version 3's
     * physical slices run untranslated; version 3's IOVA slices (scattered
     * GPU BOs sunxi_gpu mapped) and version 2's SubmitSliceChecked with
     * the IOMMU present translate. Switched under Lock, with the engine
     * idle; only VE_DEC0/1, never VE_ENC (its power domain is off).
     */
    SUNXI_IOMMU_INTERFACE Iommu;
    PFILE_OBJECT IommuFile;         /* keeps the IOMMU's device object */
    BOOLEAN IommuTried;
    BOOLEAN UseIommu;
    BOOLEAN Translating;
    WDFFILEOBJECT Owner;
    BOOLEAN Configured;
    ULONG PicWidthInMbs;
    ULONG PicHeightInMapUnits;
    ULONG FrameMbsOnly;
    ULONG Frames;
    ULONG LumaBytes;
    ULONG MvColFieldBytes;
    ULONG FrameStride;              /* bytes of one frame buffer */
    ULONG PicInfoOff;               /* offsets into Work */
    ULONG NeighborOff;
    ULONG DeblockOff;
    ULONG IntraPredOff;
    SUNXI_VE_SLICE_DESC Desc;       /* the slice being set up (too large for the stack) */
} VE_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VE_DEVICE, VeDev)

/*
 * A job of any codec, for the paths all take (the pointers of Codec are
 * set, the others NULL). A new codec adds its pair here and a case to each
 * VeAny* helper.
 */
typedef struct _VE_ANY_SLICE {
    SUNXI_VE_CODEC Codec;
    const SUNXI_VE_SLICE_DESC *H264;
    const SUNXI_VE_SLICE_EXTENTS *H264Ext;
    const SUNXI_VE_HEVC_SLICE_DESC *Hevc;
    const SUNXI_VE_HEVC_SLICE_EXTENTS *HevcExt;
    const SUNXI_VE_MPEG12_DESC *Mpeg12;
    const SUNXI_VE_MPEG12_EXTENTS *Mpeg12Ext;
    const SUNXI_VE_VP8_DESC *Vp8;
    const SUNXI_VE_VP8_EXTENTS *Vp8Ext;
    const SUNXI_VE_MPEG4_DESC *Mpeg4;
    const SUNXI_VE_MPEG4_EXTENTS *Mpeg4Ext;
    const SUNXI_VE_JPEG_DESC *Jpeg;
    const SUNXI_VE_JPEG_EXTENTS *JpegExt;
    const SUNXI_VE_VP9_DESC *Vp9;
    const SUNXI_VE_VP9_EXTENTS *Vp9Ext;
    const SUNXI_VE_VC1_DESC *Vc1;
    const SUNXI_VE_VC1_EXTENTS *Vc1Ext;
} VE_ANY_SLICE;

/* ve_enc_dev.c */
NTSTATUS VeEncAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init);   /* ve_enc_dev.c: ACPI\RADXA901 */
VOID VeOpenPep(const GUID *type, SUNXI_VE_CLOCK_INTERFACE *result, PFILE_OBJECT *owner);

/* driver.c: register I/O, slice execution, parameters, IOMMU */
uint32_t VeRead32(void *ctx, uint32_t off);
void VeWrite32(void *ctx, uint32_t off, uint32_t val);
SUNXI_VE_HW_IO MakeVeIo(VE_DEVICE *d);
ULONG VeReadParameter(PCWSTR valueName, ULONG fallback);
NTSTATUS VeOpenIommu(SUNXI_IOMMU_INTERFACE *result, PFILE_OBJECT *owner);
VOID VeFindIommu(VE_DEVICE *d);
VOID VeTranslateLocked(VE_DEVICE *d, BOOLEAN translate);
uint32_t VeSliceWidth(const VE_ANY_SLICE *s);
uint32_t VeAnyStatusRegister(SUNXI_VE_CODEC codec);
NTSTATUS VeRunAnySliceLocked(
    VE_DEVICE *d, const VE_ANY_SLICE *s, ULONGLONG fenceToken, BOOLEAN asyncCallback, ULONG *irqStatus);
NTSTATUS VeRunSliceLocked(
    VE_DEVICE *d, const SUNXI_VE_SLICE_DESC *desc, ULONGLONG fenceToken, BOOLEAN asyncCallback, ULONG *irqStatus);

/* ve_ioctl.c: bring-up DMA buffer pool, IOCTLs, file cleanup */
VOID VeFreeBuffersLocked(VE_DEVICE *d);
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VeIoDeviceControl;
EVT_WDF_FILE_CLEANUP VeFileCleanup;

/* ve_iface.c: kernel interface for sunxi_gpu */
NTSTATUS VeRegisterInterfaces(_In_ WDFDEVICE device, _In_ VE_DEVICE *d);

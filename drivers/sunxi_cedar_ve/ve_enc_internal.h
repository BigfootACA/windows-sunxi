/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntifs.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ve_hw_enc.h"
#include "ve_hw_enc_hevc.h"
#include "ve_hw_enc_jpeg.h"
#include "ve_enc_rate.h"
#include "sunxi_ve_clock_interface.h"
#include "sunxi_cedar_ve_enc_ioctl.h"
#include "sunxi_ve_gpu_input.h"
#include "../sunxi_iommu/sunxi_iommu_interface.h"

NTSTATUS VeOpenIommu(SUNXI_IOMMU_INTERFACE *result, PFILE_OBJECT *owner);

#define ENC_MIN_MMIO_BYTES      0x1000u
#define ENC_IP_VERSION          (SUNXI_VE_ENC_TOP + 0xE4u)
#define ENC_DMA_MAX_BYTES       (16u * 1024u * 1024u)
#define ENC_TEST_MAX_W          1920u
#define ENC_TEST_MAX_H          1088u
#define ENC_DEFAULT_TIMEOUT_MS  3000u
#define ENC_STATUS_DONE         0x1u
#define ENC_SPARE_MS            120000u

#define EncError(...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "sunxi_ve_enc: " __VA_ARGS__)

/* Preserve page alignment of DMA bases. A +256 byte offset on A733
 * damaged the leading reconstruction guard even with a successful IRQ. */
#if DBG
#define ENC_GUARD_BYTES (64u * 1024u)
#define ENC_CHECK_BYTES ENC_GUARD_BYTES
#else
#define ENC_GUARD_BYTES PAGE_SIZE
/* Sample the adjacent cache lines on every completion. Keep the full
 * guard mapped, and check it all in checked builds. */
#define ENC_CHECK_BYTES 512u
#endif
#define ENC_GUARD_FILL  0x5Au

typedef struct _ENC_BUF {
    WDFCOMMONBUFFER Buf;
    PMDL Pages;
    PUCHAR SystemBase;
    ULONG Iova, PageCount;
    PUCHAR Va;
    ULONGLONG Pa;
    ULONG Bytes;
    ULONG Reserve;
} ENC_BUF;

enum { EncSrc, EncRec, EncSide, EncLine0, EncLine1, EncBs, EncSrcAlt, EncBsAlt, EncRef, EncRefSide, EncHevc0, EncHevc1, EncHevc2, EncHevcPrev, EncHevcControl, EncRecUv, EncRefUv, EncAvcMvInfo, EncBufCount };

enum { EncContiguous, EncScatter, EncMapOnly, EncFallback };

typedef struct { PMDL Mdl; PVOID Va; } ENC_VIEW;
typedef struct {
    ENC_VIEW Input[2], Stream[2];
    PEPROCESS Process;
    WDFFILEOBJECT File;
    ULONGLONG Id[2];
    ULONG Width, Height;
    BOOLEAN OutputOnly, Hevc, JpegOnly, Queued;
    ULONG JpegQuality;
} ENC_MAPPING;

/* A small picture may sit several MiB from the permanent pool guard.
 * Normally check up to a page. With SCAN_RESERVE check every byte
 * after the active 256-byte blocks through the end of the reserve.
 * Only private working buffers participate. Leave mapped pages untouched. */
typedef struct {
    ULONG Slot, Offset, Bytes;
} ENC_ACTIVE_GUARD;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VE_ENC_RATE, EncFileRate)

typedef struct _VE_ENC_DEVICE {
    WDFTIMER IdleTimer;
    WDFTIMER PoolTimer;
    SUNXI_VE_CLOCK_INTERFACE Pep;
    PFILE_OBJECT PepFile;
    SUNXI_VE_CLOCK_STATE Clock;
    ULONGLONG LastDone, RetryAt;
    BOOLEAN PendingIdle;
    WDFWAITLOCK MapLock;
    ENC_MAPPING Mapping;
    /* Protected by MapLock, including cleanup. Never use a different
     * handle's picture as a reference, even for identical geometry. */
    WDFFILEOBJECT ReferenceFile;
    ULONG RefWidth, RefHeight;
    BOOLEAN RefHevc;
    UCHAR RefProfile, RefNum, RefCount;
    BOOLEAN RefCabac, RefIntra;
    ULONGLONG NextId;
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    SUNXI_IOMMU_INTERFACE Iommu;
    /* Set while the pool is scattered: for one mapped pair, or for copied
     * pictures until the last stream using them closes its handle. */
    PFILE_OBJECT IommuFile;
    BOOLEAN Translated, ScatterStopped;
    PUCHAR Regs;
    SIZE_T RegBytes;
    KEVENT DoneEvent;
    volatile LONG IrqStatus;
    volatile LONG Running;
    LONG Encoded;
    LONG Faults;
    BOOLEAN Quarantined;
    UCHAR GuardPage[PAGE_SIZE];
    ULONG BufW, BufH;               /* size the buffers were made for */
    ENC_BUF Bufs[EncBufCount];
    /* A single unmapped UHD pool. No process, MDL or handle survives
     * in this cache. All ownership changes run under MapLock. */
    ENC_BUF Spare[EncBufCount];
    ULONG SpareW, SpareH;
    ULONGLONG SpareUntil;
} VE_ENC_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VE_ENC_DEVICE, VeEncDev)

static __inline ULONG Align(ULONG v, ULONG a) { return (v + a - 1u) & ~(a - 1u); }

/* ve_enc_dev.c */
uint32_t EncRead32(void *ctx, uint32_t off);
void EncWrite32(void *ctx, uint32_t off, uint32_t val);
SUNXI_VE_HW_IO EncIo(VE_ENC_DEVICE *d);
VOID VeOpenPep(const GUID *type, SUNXI_VE_CLOCK_INTERFACE *result, PFILE_OBJECT *owner);
VOID EncReport(VE_ENC_DEVICE *d, SUNXI_VE_CLOCK_EVENT event, ULONG w, ULONG h, ULONG us);
NTSTATUS EncStopTranslation(VE_ENC_DEVICE *d);

/* ve_enc_mem.c */
VOID EncDropSpare(VE_ENC_DEVICE *d, PCSTR reason);
EVT_WDF_TIMER EncPoolTimer;
VOID EncFreeBuffers(VE_ENC_DEVICE *d);
NTSTATUS EncAlloc(VE_ENC_DEVICE *d, ENC_BUF *b, ULONG bytes);
BOOLEAN EncGuardsIntact(VE_ENC_DEVICE *d, BOOLEAN full);
BOOLEAN EncActiveGuards(VE_ENC_DEVICE *d, ENC_ACTIVE_GUARD *guards, ULONG count,
                        BOOLEAN prepare, BOOLEAN deep, ULONG *checked);
VOID EncTakePool(VE_ENC_DEVICE *d, ULONG w, ULONG h);
NTSTATUS EncEnsureBuffers(VE_ENC_DEVICE *d, ULONG width, ULONG height, BOOLEAN needSource, BOOLEAN jpegOnly);
VOID EncCloseScatter(VE_ENC_DEVICE *d);
BOOLEAN EncOpenScatter(VE_ENC_DEVICE *d);
VOID EncUnmapLocked(VE_ENC_DEVICE *d);
EVT_WDF_IO_IN_CALLER_CONTEXT EncInCaller;
EVT_WDF_FILE_CLEANUP EncFileCleanup;

/* ve_enc_pic.c */
NTSTATUS EncPicture(VE_ENC_DEVICE *d, WDFFILEOBJECT file, ULONG flags, const SUNXI_VE_ENC_TEST_IDR_IN *in,
                    const UCHAR *pixels, ULONG pitch, ULONG bytes, BOOLEAN high, BOOLEAN mapped, BOOLEAN alt,
                    SUNXI_VE_ENC_TEST_IDR_OUT *out, PUCHAR outData, size_t outDataBytes,
                    ULONGLONG gpuSource, BOOLEAN gpuIova, ULONG streamOffset);

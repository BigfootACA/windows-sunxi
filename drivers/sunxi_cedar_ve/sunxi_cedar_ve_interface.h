/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include "ve_hw.h"
#include "ve_hw_vp9.h"

/*
 * Direct kernel-mode zero-copy interface exposed by sunxi_cedar_ve (ACPI\RADXA900)
 * for sunxi_gpu (WDDM Video Decode node / D3D11 Video) via IRP_MN_QUERY_INTERFACE.
 *
 * {554E5849-5645-4401-9A00-53554E584902}
 *
 * Version 2 added SubmitSliceChecked (at the end, so the layout of version 1
 * is a prefix of it). A caller asks for the version it was built for and
 * gets nothing from a provider of another. Version 3 (IOVA slices) is a
 * second GUID beside this one, below: this one stays at version 2.
 */
DEFINE_GUID(GUID_SUNXI_CEDAR_VE_INTERFACE,
    0x554e5849, 0x5645, 0x4401, 0x9a, 0x00, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x02);

#define SUNXI_CEDAR_VE_INTERFACE_VERSION 2u

typedef struct _SUNXI_VE_CAPS {
    ULONG Size;
    ULONG Version;
    ULONG IpVersion;
    ULONG SupportedCodecs; /* bit 0 = H.264, bit 1 = HEVC */
    ULONG MaxWidth;
    ULONG MaxHeight;
} SUNXI_VE_CAPS;

/* Invoked at DISPATCH_LEVEL from VE DPC immediately when a slice completes or faults. */
typedef VOID (*PFN_SUNXI_VE_DONE_CALLBACK)(
    _In_ PVOID CallbackCtx,
    _In_ ULONGLONG FenceToken,
    _In_ NTSTATUS CompletionStatus,
    _In_ ULONG RawIrqStatus);

typedef NTSTATUS (*PFN_SUNXI_VE_QUERY_CAPS)(
    _In_ PVOID Context,
    _Out_ SUNXI_VE_CAPS *OutCaps);

typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_SLICE_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_SLICE_DESC *Desc,
    _In_ ULONGLONG FenceToken,
    _In_ BOOLEAN AsyncCallback);

typedef NTSTATUS (*PFN_SUNXI_VE_SOFT_RESET)(
    _In_ PVOID Context);

typedef NTSTATUS (*PFN_SUNXI_VE_REGISTER_DONE_CB)(
    _In_ PVOID Context,
    _In_opt_ PFN_SUNXI_VE_DONE_CALLBACK Callback,
    _In_opt_ PVOID CallbackCtx);

/* What SubmitSliceChecked found, beside its status. */
typedef struct _SUNXI_VE_SLICE_RESULT {
    ULONG Check;        /* SUNXI_VE_SLICE_CHECK */
    ULONG Fits;         /* 0: a buffer is too small for this stream (nothing was started) */
    ULONG IrqStatus;    /* the engine's status register when it stopped */
    ULONG DecodedMbs;   /* macroblocks the engine counted for the picture so far */
} SUNXI_VE_SLICE_RESULT;

/*
 * For a caller that hands out memory it does not own the layout of (GPU
 * BOs named by user mode): the slice is checked (SunxiVeHwCheckSlice), then
 * every buffer against the bytes the caller says follow its address
 * (SunxiVeHwSliceFits), and only then started. PASSIVE_LEVEL; returns when
 * the engine is done or timed out. The caller keeps the memory in place
 * until then. STATUS_SUCCESS with Check != 0 or Fits == 0: refused, the
 * reason is in the result.
 */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_SLICE_DESC *Desc,
    _In_ const SUNXI_VE_SLICE_EXTENTS *Extents,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

typedef struct _SUNXI_CEDAR_VE_INTERFACE {
    INTERFACE Header;
    PFN_SUNXI_VE_QUERY_CAPS QueryCaps;
    PFN_SUNXI_VE_SUBMIT_SLICE_PHYS SubmitSlicePhys;
    PFN_SUNXI_VE_SOFT_RESET SoftReset;
    PFN_SUNXI_VE_REGISTER_DONE_CB RegisterDoneCallback;
    PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED SubmitSliceChecked;   /* version 2 */
} SUNXI_CEDAR_VE_INTERFACE;

/*
 * Version 3: the IOMMU for kernel-interface slices. Its own GUID, as the
 * G2D's interface 2, so that a client of version 2 binds a new provider
 * unchanged and a client of version 3 still finds version 2 on an old one:
 * a client binds GUID_SUNXI_CEDAR_VE_INTERFACE as before and asks for this
 * one beside it (optional; its own reference).
 *
 * {554E5849-5645-4403-9A00-53554E584903}
 *
 * The addresses of a slice are in one of two spaces:
 *  - physical (DRAM, at and above SUNXI_IOMMU_IDENTITY_BASE): VE_DEC0/1
 *    bypass the IOMMU, or translate with these addresses mapped at
 *    themselves;
 *  - IOVAs (below SUNXI_IOMMU_IDENTITY_BASE, sunxi_iommu_interface.h): pages
 *    the caller mapped with MapPages of the one page table every master
 *    shares; VE_DEC0/1 must translate.
 * Version 2's SubmitSliceChecked translates whenever the IOMMU is there
 * (and names IOVAs only then); SubmitSliceCheckedEx says which it is.
 */
DEFINE_GUID(GUID_SUNXI_CEDAR_VE_INTERFACE3,
    0x554e5849, 0x5645, 0x4403, 0x9a, 0x00, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x03);

#define SUNXI_CEDAR_VE_INTERFACE3_VERSION 3u

/* QueryIommu: VE_DEC0/1 translate through sunxi_iommu when asked (the provider found it, it is enabled). */
#define SUNXI_VE_IOMMU_TRANSLATES   0x1u

/*
 * PASSIVE_LEVEL (it may look sunxi_iommu up, once). *Flags: SUNXI_VE_IOMMU_*.
 * A provider that answers 0 runs a slice with SUNXI_VE_SLICE_IOVA as
 * STATUS_NOT_SUPPORTED.
 */
typedef NTSTATUS (*PFN_SUNXI_VE_QUERY_IOMMU)(
    _In_ PVOID Context,
    _Out_ ULONG *Flags);

/* SubmitSliceCheckedEx flags. */
#define SUNXI_VE_SLICE_IOVA         0x1u    /* addresses below DRAM are IOVAs: translate (DRAM ones mapped at themselves) */

/*
 * SubmitSliceChecked with the address space said:
 *  - 0: every address is physical. Translation is switched off for the
 *    slice; one that names an address below DRAM is refused (Fits = 0).
 *  - SUNXI_VE_SLICE_IOVA: VE_DEC0/1 translate for the slice. Physical
 *    addresses in it are mapped at themselves first. STATUS_NOT_SUPPORTED
 *    (nothing started) if translation cannot be had.
 * Otherwise as SubmitSliceChecked: checked, fitted against Extents (which
 * count the bytes behind each address in its own space), then run and
 * waited for. Translation is switched under the engine's lock with the
 * engine idle; VE_ENC is never touched.
 */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED_EX)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_SLICE_DESC *Desc,
    _In_ const SUNXI_VE_SLICE_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

typedef struct _SUNXI_CEDAR_VE_INTERFACE3 {
    INTERFACE Header;
    PFN_SUNXI_VE_QUERY_CAPS QueryCaps;
    PFN_SUNXI_VE_SUBMIT_SLICE_PHYS SubmitSlicePhys;
    PFN_SUNXI_VE_SOFT_RESET SoftReset;
    PFN_SUNXI_VE_REGISTER_DONE_CB RegisterDoneCallback;
    PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED SubmitSliceChecked;
    PFN_SUNXI_VE_QUERY_IOMMU QueryIommu;
    PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED_EX SubmitSliceCheckedEx;
} SUNXI_CEDAR_VE_INTERFACE3;

/*
 * Version 4: HEVC slices. Its own GUID again, beside versions 2 and 3
 * (unchanged), for the same reasons: a client of version 2 or 3 binds a new
 * provider as before, a client of version 4 still finds 2 and 3 on an old
 * one. Version 4 is a superset of version 3 (same members, same order)
 * with an HEVC submit at the end.
 *
 * {554E5849-5645-4404-9A00-53554E584904}
 *
 * Why not a codec field in version 3's SUNXI_VE_SLICE_DESC: that structure
 * carries SUNXI_VE_H264_PARAMS by value and its size is part of the ABI
 * sunxi_gpu and this driver agree on (SUNXI_VE_SLICE_DESC_ABI, checked by
 * the escape); a union with an HEVC member would grow it and break every
 * mix of an old and a new driver, and the HEVC buffers (entry point table,
 * per-picture motion data, no deblock / intra prediction buffers) do not
 * fit SUNXI_VE_SLICE_EXTENTS either. So HEVC has its own descriptor,
 * extents and submit.
 *
 * Capabilities: QueryCaps of version 4 reports SupportedCodecs bit 1 (HEVC)
 * besides bit 0; version 2's and 3's QueryCaps keep reporting H.264 only,
 * so a sunxi_gpu that knows only those never offers HEVC to user mode.
 */
DEFINE_GUID(GUID_SUNXI_CEDAR_VE_INTERFACE4,
    0x554e5849, 0x5645, 0x4404, 0x9a, 0x00, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x04);

#define SUNXI_CEDAR_VE_INTERFACE4_VERSION 4u

#define SUNXI_VE_CODEC_BIT_H264     0x1u
#define SUNXI_VE_CODEC_BIT_HEVC     0x2u
#define SUNXI_VE_CODEC_BIT_MPEG12   0x4u    /* MPEG-1 and MPEG-2 (SubmitMpeg12Picture) */
#define SUNXI_VE_CODEC_BIT_VP8      0x8u    /* VP8 (SubmitVp8Frame) */
#define SUNXI_VE_CODEC_BIT_MPEG4    0x10u   /* MPEG-4 Part 2, H.263, Sorenson Spark (SubmitMpeg4Packet) */
#define SUNXI_VE_CODEC_BIT_JPEG     0x20u   /* baseline JPEG / MJPEG (SubmitJpegPicture) */
#define SUNXI_VE_CODEC_BIT_VP9      0x40u   /* VP9 Profile 0 (SubmitVp9Frame) */
/*
 * SubmitHevcSlice takes SUNXI_VE_HEVC_SLICE_DESC of ABI 0x48560002 (Main 10:
 * 2-bit plane, secondary P010 output; 2026-12-14). Interface 4 has no size
 * or ABI argument: a sunxi_gpu built with that descriptor submits HEVC only
 * to a provider reporting this bit, an older provider read it at the wrong
 * offsets. Not a codec of its own; user mode never sees it.
 */
#define SUNXI_VE_CODEC_BIT_HEVC_DESC2 0x80u
#define SUNXI_VE_CODEC_BIT_VC1     0x100u  /* VC-1 / WMV9 (SubmitVc1Picture; VE 22.0.0.33+) */

/*
 * One HEVC slice segment (ve_hw.h, SUNXI_VE_HEVC_SLICE_DESC), as
 * SubmitSliceCheckedEx does an H.264 slice: checked
 * (SunxiVeHwHevcCheckSlice), fitted against Extents
 * (SunxiVeHwHevcSliceFits), run with translation as Flags say
 * (SUNXI_VE_SLICE_IOVA or 0) and waited for. PASSIVE_LEVEL. Result as for
 * H.264, DecodedMbs = the CTBs the engine counted for the picture so far.
 */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_HEVC_SLICE)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_HEVC_SLICE_DESC *Desc,
    _In_ const SUNXI_VE_HEVC_SLICE_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

/*
 * One MPEG-1/2 picture (ve_hw.h, SUNXI_VE_MPEG12_DESC: all its slices in
 * one run), as SubmitHevcSlice. DecodedMbs = the macroblocks the engine
 * counted.
 *
 * Members appended to interface 4 before it was installed anywhere
 * (2026-12-13); once it ships, a new member means a new version and GUID,
 * or a client built with the smaller structure meets a larger provider.
 */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_MPEG12_PICTURE)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_MPEG12_DESC *Desc,
    _In_ const SUNXI_VE_MPEG12_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

/* One VP8 frame (ve_hw.h, SUNXI_VE_VP8_DESC), as SubmitHevcSlice; DecodedMbs = macroblocks. */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_VP8_FRAME)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_VP8_DESC *Desc,
    _In_ const SUNXI_VE_VP8_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

/* One MPEG-4 video packet / H.263 GOB / whole VOP (ve_hw.h, SUNXI_VE_MPEG4_DESC), as SubmitHevcSlice; DecodedMbs = macroblocks. */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_MPEG4_PACKET)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_MPEG4_DESC *Desc,
    _In_ const SUNXI_VE_MPEG4_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

/* One JPEG picture (ve_hw.h, SUNXI_VE_JPEG_DESC), as SubmitHevcSlice; DecodedMbs = 0 (no counter known). */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_JPEG_PICTURE)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_JPEG_DESC *Desc,
    _In_ const SUNXI_VE_JPEG_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

/* One VP9 frame (ve_hw_vp9.h, SUNXI_VE_VP9_DESC: all tiles in one run), as SubmitHevcSlice; DecodedMbs = the H.265 block's count. */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_VP9_FRAME)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_VP9_DESC *Desc,
    _In_ const SUNXI_VE_VP9_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

/* One VC-1 picture or field (ve_hw.h, SUNXI_VE_VC1_DESC), as SubmitHevcSlice; DecodedMbs = 0. */
typedef NTSTATUS (*PFN_SUNXI_VE_SUBMIT_VC1_PICTURE)(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_VC1_DESC *Desc,
    _In_ const SUNXI_VE_VC1_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result);

typedef struct _SUNXI_CEDAR_VE_INTERFACE4 {
    INTERFACE Header;
    PFN_SUNXI_VE_QUERY_CAPS QueryCaps;                      /* SupportedCodecs with SUNXI_VE_CODEC_BIT_HEVC */
    PFN_SUNXI_VE_SUBMIT_SLICE_PHYS SubmitSlicePhys;
    PFN_SUNXI_VE_SOFT_RESET SoftReset;
    PFN_SUNXI_VE_REGISTER_DONE_CB RegisterDoneCallback;
    PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED SubmitSliceChecked;
    PFN_SUNXI_VE_QUERY_IOMMU QueryIommu;
    PFN_SUNXI_VE_SUBMIT_SLICE_CHECKED_EX SubmitSliceCheckedEx;
    PFN_SUNXI_VE_SUBMIT_HEVC_SLICE SubmitHevcSlice;          /* version 4 */
    PFN_SUNXI_VE_SUBMIT_MPEG12_PICTURE SubmitMpeg12Picture;  /* version 4, appended before release */
    PFN_SUNXI_VE_SUBMIT_VP8_FRAME SubmitVp8Frame;            /* version 4, appended before release */
    PFN_SUNXI_VE_SUBMIT_MPEG4_PACKET SubmitMpeg4Packet;      /* version 4, appended before release */
    PFN_SUNXI_VE_SUBMIT_JPEG_PICTURE SubmitJpegPicture;      /* version 4, appended before release */
    PFN_SUNXI_VE_SUBMIT_VP9_FRAME SubmitVp9Frame;            /* version 4, appended before release */
    PFN_SUNXI_VE_SUBMIT_VC1_PICTURE SubmitVc1Picture;        /* version 4, appended: present when Header.Size covers it and SUNXI_VE_CODEC_BIT_VC1 is reported */
} SUNXI_CEDAR_VE_INTERFACE4;

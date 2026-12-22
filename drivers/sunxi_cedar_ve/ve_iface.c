/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_internal.h"

/*
 * Kernel interface for sunxi_gpu (versions 2, 3 and 4): per-codec
 * validation, IOMMU identity mapping / IOVA checking, and slice submission.
 */

static bool VeAnyValid(const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecH264: return s->H264 && s->H264Ext;
    case SunxiVeCodecHevc: return s->Hevc && s->HevcExt;
    case SunxiVeCodecMpeg12: return s->Mpeg12 && s->Mpeg12Ext;
    case SunxiVeCodecVp8: return s->Vp8 && s->Vp8Ext;
    case SunxiVeCodecMpeg4: return s->Mpeg4 && s->Mpeg4Ext;
    case SunxiVeCodecJpeg: return s->Jpeg && s->JpegExt;
    case SunxiVeCodecVp9: return s->Vp9 && s->Vp9Ext;
    case SunxiVeCodecVc1: return s->Vc1 && s->Vc1Ext;
    default: return false;
    }
}

static SUNXI_VE_SLICE_CHECK VeAnyCheck(const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return SunxiVeHwHevcCheckSlice(s->Hevc);
    case SunxiVeCodecMpeg12: return SunxiVeHwMpeg12CheckPicture(s->Mpeg12);
    case SunxiVeCodecVp8: return SunxiVeHwVp8CheckFrame(s->Vp8);
    case SunxiVeCodecMpeg4: return SunxiVeHwMpeg4CheckPacket(s->Mpeg4);
    case SunxiVeCodecJpeg: return SunxiVeHwJpegCheckPicture(s->Jpeg);
    case SunxiVeCodecVp9: return SunxiVeHwVp9CheckFrame(s->Vp9);
    case SunxiVeCodecVc1: return SunxiVeHwVc1CheckPicture(s->Vc1);
    default: return SunxiVeHwCheckSlice(s->H264);
    }
}

static bool VeAnyFits(const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return SunxiVeHwHevcSliceFits(s->Hevc, s->HevcExt);
    case SunxiVeCodecMpeg12: return SunxiVeHwMpeg12PictureFits(s->Mpeg12, s->Mpeg12Ext);
    case SunxiVeCodecVp8: return SunxiVeHwVp8FrameFits(s->Vp8, s->Vp8Ext);
    case SunxiVeCodecMpeg4: return SunxiVeHwMpeg4PacketFits(s->Mpeg4, s->Mpeg4Ext);
    case SunxiVeCodecJpeg: return SunxiVeHwJpegPictureFits(s->Jpeg, s->JpegExt);
    case SunxiVeCodecVp9: return SunxiVeHwVp9FrameFits(s->Vp9, s->Vp9Ext);
    case SunxiVeCodecVc1: return SunxiVeHwVc1PictureFits(s->Vc1, s->Vc1Ext);
    default: return SunxiVeHwSliceFits(s->H264, s->H264Ext);
    }
}

static uint32_t VeAnyDecoded(const SUNXI_VE_HW_IO *io, SUNXI_VE_CODEC codec)
{
    switch (codec) {
    case SunxiVeCodecHevc:
    case SunxiVeCodecVp9: return SunxiVeHwHevcDecodedCtbs(io);
    case SunxiVeCodecMpeg12:
    case SunxiVeCodecMpeg4: return SunxiVeHwMpeg12DecodedMbs(io);
    case SunxiVeCodecJpeg:
    case SunxiVeCodecVc1: return 0u;   /* no macroblock counter is known (vc1 notes §4) */
    default: return SunxiVeHwDecodedMbs(io);
    }
}

/* VE_MODE[3:0] of the block a codec runs on (notes h264 §5: 1 H.264/VP8, 4 H.265/VP9, 0 MPEG/JPEG). */
static uint32_t VeAnyEngine(SUNXI_VE_CODEC codec)
{
    switch (codec) {
    case SunxiVeCodecHevc:
    case SunxiVeCodecVp9: return SUNXI_VE_MODE_ENGINE_HEVC;
    case SunxiVeCodecMpeg12:
    case SunxiVeCodecMpeg4:
    case SunxiVeCodecJpeg: return SUNXI_VE_MODE_ENGINE_MPEG;
    case SunxiVeCodecVc1: return SUNXI_VE_MODE_ENGINE_VC1;
    default: return SUNXI_VE_MODE_ENGINE_H264;
    }
}

/*
 * Lock held. The caller's addresses for a translated slice: DRAM addresses
 * (physical, from contiguous buffers) are mapped at themselves, addresses
 * below DRAM are IOVAs its buffers already have. FALSE if a mapping cannot
 * be made: the slice then runs untranslated, as before the IOMMU.
 */
static BOOLEAN VeIdentityMapOne(VE_DEVICE *d, ULONGLONG addr, ULONGLONG bytes)
{
    if (addr == 0u || bytes == 0u || addr < SUNXI_IOMMU_IDENTITY_BASE) return TRUE;
    return NT_SUCCESS(d->Iommu.MapIdentity(d->Iommu.Header.Context, addr, bytes));
}

static BOOLEAN VeIdentityMapSliceLocked(VE_DEVICE *d, const SUNXI_VE_SLICE_DESC *desc,
                                        const SUNXI_VE_SLICE_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) &&
                 VeIdentityMapOne(d, desc->PicInfoPhys, ext->PicInfo) &&
                 VeIdentityMapOne(d, desc->NeighborPhys, ext->Neighbor) &&
                 VeIdentityMapOne(d, desc->DeblockPhys, ext->Deblock) &&
                 VeIdentityMapOne(d, desc->IntraPredPhys, ext->IntraPred);
    for (ULONG i = 0u; ok && i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        const SUNXI_VE_H264_FRAME *f = &desc->H264.Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma) &&
             VeIdentityMapOne(d, f->MvColPhys, ext->Frames[i].MvCol);
    }
    return ok;
}

/* Any address below DRAM: an IOVA, which only a translating engine may be given. */
static BOOLEAN VeSliceNamesIova(const SUNXI_VE_SLICE_DESC *desc)
{
    const ULONGLONG a[5] = { desc->BitstreamPhys, desc->PicInfoPhys, desc->NeighborPhys, desc->DeblockPhys,
                             desc->IntraPredPhys };
    for (ULONG i = 0u; i < 5u; ++i) {
        if (a[i] != 0u && a[i] < SUNXI_IOMMU_IDENTITY_BASE) return TRUE;
    }
    for (ULONG i = 0u; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        const SUNXI_VE_H264_FRAME *f = &desc->H264.Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (f->LumaPhys < SUNXI_IOMMU_IDENTITY_BASE || (f->ChromaPhys && f->ChromaPhys < SUNXI_IOMMU_IDENTITY_BASE) ||
            (f->MvColPhys && f->MvColPhys < SUNXI_IOMMU_IDENTITY_BASE)) {
            return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS VeIfaceQueryCaps(_In_ PVOID Context, _Out_ SUNXI_VE_CAPS *OutCaps)
{
    VE_DEVICE *d = (VE_DEVICE *)Context;
    if (!d || !OutCaps) return STATUS_INVALID_PARAMETER;
    if (!d->Active) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    OutCaps->Size = sizeof(*OutCaps);
    OutCaps->Version = SUNXI_CEDAR_VE_INTERFACE_VERSION;
    /* New parts: the decoder's IP version; old parts: the chip id. */
    OutCaps->IpVersion = (d->Version >> 32) ? (ULONG)(d->Version >> 32) : (ULONG)d->Version;
    OutCaps->SupportedCodecs = 0x1u;    /* H.264 */
    OutCaps->MaxWidth = 4096u;
    OutCaps->MaxHeight = 4096u;
    return STATUS_SUCCESS;
}

static NTSTATUS VeIfaceSoftReset(_In_ PVOID Context)
{
    VE_DEVICE *d = (VE_DEVICE *)Context;
    if (!d || !d->Active) return STATUS_DEVICE_NOT_READY;
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    SUNXI_VE_HW_IO io = MakeVeIo(d);
    SunxiVeHwReset(&io, d->Quirks, 0u);
    d->IfaceWidthInMbs = 0u;
    InterlockedExchange(&d->ActiveCodec, (LONG)SunxiVeCodecH264);
    KeReleaseMutex(&d->Lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS VeIfaceRegisterDoneCb(
    _In_ PVOID Context,
    _In_opt_ PFN_SUNXI_VE_DONE_CALLBACK Callback,
    _In_opt_ PVOID CallbackCtx)
{
    VE_DEVICE *d = (VE_DEVICE *)Context;
    if (!d) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&d->CbLock, &oldIrql);
    d->DoneCb = Callback;
    d->DoneCbCtx = CallbackCtx;
    if (!Callback) d->ActiveAsyncCb = FALSE;
    KeReleaseSpinLock(&d->CbLock, oldIrql);
    return STATUS_SUCCESS;
}

/*
 * The caller vouches for the memory: that every address is the start of a
 * buffer of its own that is large enough for this stream (ve_hw.h says how
 * large) and stays in place until the slice is done. What can be checked
 * without knowing the buffers is checked here.
 */
static NTSTATUS VeIfaceSubmitSlicePhys(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_SLICE_DESC *Desc,
    _In_ ULONGLONG FenceToken,
    _In_ BOOLEAN AsyncCallback)
{
    VE_DEVICE *d = (VE_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->Active) return STATUS_DEVICE_NOT_READY;
    switch (SunxiVeHwCheckSlice(Desc)) {
    case SunxiVeSliceOk: break;
    case SunxiVeSliceUnsupported: return STATUS_NOT_SUPPORTED;
    default: return STATUS_INVALID_PARAMETER;
    }

    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    VeTranslateLocked(d, FALSE);       /* the caller's addresses are physical */
    if (VeSliceNamesIova(Desc)) {
        KeReleaseMutex(&d->Lock, FALSE);
        return STATUS_INVALID_PARAMETER;
    }
    const NTSTATUS status = VeRunSliceLocked(d, Desc, FenceToken, AsyncCallback, NULL);
    KeReleaseMutex(&d->Lock, FALSE);
    return status;
}

/* Address space of a checked kernel-interface slice. */
typedef enum {
    VeSpaceAuto,        /* version 2: translate when the IOMMU is there, IOVAs allowed only then */
    VeSpacePhysical,    /* SubmitSliceCheckedEx without SUNXI_VE_SLICE_IOVA */
    VeSpaceIova         /* SubmitSliceCheckedEx with SUNXI_VE_SLICE_IOVA: translation required */
} VE_ADDRESS_SPACE;

/* Lock held. HEVC: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapHevcSliceLocked(VE_DEVICE *d, const SUNXI_VE_HEVC_SLICE_DESC *desc,
                                            const SUNXI_VE_HEVC_SLICE_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) &&
                 VeIdentityMapOne(d, desc->NeighborPhys, ext->Neighbor) &&
                 VeIdentityMapOne(d, desc->EntryPointsPhys, ext->EntryPoints);
    for (ULONG i = 0u; ok && i < SUNXI_VE_HEVC_MAX_FRAMES; ++i) {
        const SUNXI_VE_HEVC_FRAME *f = &desc->Hevc.Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma) &&
             VeIdentityMapOne(d, f->MvColPhys, ext->Frames[i].MvCol);
    }
    if (ok && desc->SecondaryFormat != SUNXI_VE_HEVC_SECONDARY_NONE) {
        ok = VeIdentityMapOne(d, desc->SecondaryLumaPhys, ext->SecondaryLuma) &&
             VeIdentityMapOne(d, desc->SecondaryChromaPhys, ext->SecondaryChroma);
    }
    return ok;
}

/* HEVC: as VeSliceNamesIova. */
static BOOLEAN VeHevcSliceNamesIova(const SUNXI_VE_HEVC_SLICE_DESC *desc)
{
    const ULONGLONG a[3] = { desc->BitstreamPhys, desc->NeighborPhys, desc->EntryPointsPhys };
    for (ULONG i = 0u; i < 3u; ++i) {
        if (a[i] != 0u && a[i] < SUNXI_IOMMU_IDENTITY_BASE) return TRUE;
    }
    for (ULONG i = 0u; i < SUNXI_VE_HEVC_MAX_FRAMES; ++i) {
        const SUNXI_VE_HEVC_FRAME *f = &desc->Hevc.Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (f->LumaPhys < SUNXI_IOMMU_IDENTITY_BASE || (f->ChromaPhys && f->ChromaPhys < SUNXI_IOMMU_IDENTITY_BASE) ||
            (f->MvColPhys && f->MvColPhys < SUNXI_IOMMU_IDENTITY_BASE)) {
            return TRUE;
        }
    }
    if (desc->SecondaryFormat != SUNXI_VE_HEVC_SECONDARY_NONE &&
        ((desc->SecondaryLumaPhys && desc->SecondaryLumaPhys < SUNXI_IOMMU_IDENTITY_BASE) ||
         (desc->SecondaryChromaPhys && desc->SecondaryChromaPhys < SUNXI_IOMMU_IDENTITY_BASE))) {
        return TRUE;
    }
    return FALSE;
}

/* Lock held. MPEG-1/2: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapMpeg12Locked(VE_DEVICE *d, const SUNXI_VE_MPEG12_DESC *desc,
                                         const SUNXI_VE_MPEG12_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream);
    for (ULONG i = 0u; ok && i < SUNXI_VE_MPEG_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &desc->Mpeg.Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma);
    }
    return ok;
}

static BOOLEAN VeMpeg12NamesIova(const SUNXI_VE_MPEG12_DESC *desc)
{
    if (desc->BitstreamPhys != 0u && desc->BitstreamPhys < SUNXI_IOMMU_IDENTITY_BASE) return TRUE;
    for (ULONG i = 0u; i < SUNXI_VE_MPEG_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &desc->Mpeg.Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (f->LumaPhys < SUNXI_IOMMU_IDENTITY_BASE || (f->ChromaPhys && f->ChromaPhys < SUNXI_IOMMU_IDENTITY_BASE)) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Lock held. VP8: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapVp8Locked(VE_DEVICE *d, const SUNXI_VE_VP8_DESC *desc, const SUNXI_VE_VP8_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) &&
                 VeIdentityMapOne(d, desc->EntropyPhys, ext->Entropy);
    for (ULONG i = 0u; ok && i < SUNXI_VE_VP8_FRAMES; ++i) {
        const SUNXI_VE_VP8_FRAME *f = &desc->Vp8.Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma);
    }
    return ok;
}

static BOOLEAN VeVp8NamesIova(const SUNXI_VE_VP8_DESC *desc)
{
    if ((desc->BitstreamPhys != 0u && desc->BitstreamPhys < SUNXI_IOMMU_IDENTITY_BASE) ||
        (desc->EntropyPhys != 0u && desc->EntropyPhys < SUNXI_IOMMU_IDENTITY_BASE)) {
        return TRUE;
    }
    for (ULONG i = 0u; i < SUNXI_VE_VP8_FRAMES; ++i) {
        const SUNXI_VE_VP8_FRAME *f = &desc->Vp8.Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (f->LumaPhys < SUNXI_IOMMU_IDENTITY_BASE || (f->ChromaPhys && f->ChromaPhys < SUNXI_IOMMU_IDENTITY_BASE)) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Lock held. MPEG-4: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapMpeg4Locked(VE_DEVICE *d, const SUNXI_VE_MPEG4_DESC *desc, const SUNXI_VE_MPEG4_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    const SUNXI_VE_MPEG4_PARAMS *p = &desc->Mpeg4;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) &&
                 VeIdentityMapOne(d, p->MbInfoPhys, ext->MbInfo) && VeIdentityMapOne(d, p->DcAcPhys, ext->DcAc) &&
                 VeIdentityMapOne(d, p->NotCodedPhys, ext->NotCoded);
    for (ULONG i = 0u; ok && i < SUNXI_VE_MPEG4_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma);
    }
    return ok;
}

static BOOLEAN VeBelowIdentity(ULONGLONG addr)
{
    return addr != 0u && addr < SUNXI_IOMMU_IDENTITY_BASE;
}

static BOOLEAN VeMpeg4NamesIova(const SUNXI_VE_MPEG4_DESC *desc)
{
    const SUNXI_VE_MPEG4_PARAMS *p = &desc->Mpeg4;
    if (VeBelowIdentity(desc->BitstreamPhys) || VeBelowIdentity(p->MbInfoPhys) || VeBelowIdentity(p->DcAcPhys) ||
        VeBelowIdentity(p->NotCodedPhys)) {
        return TRUE;
    }
    for (ULONG i = 0u; i < SUNXI_VE_MPEG4_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (VeBelowIdentity(f->LumaPhys) || VeBelowIdentity(f->ChromaPhys)) return TRUE;
    }
    return FALSE;
}

/* Lock held. VC-1: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapVc1Locked(VE_DEVICE *d, const SUNXI_VE_VC1_DESC *desc, const SUNXI_VE_VC1_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    const SUNXI_VE_VC1_PARAMS *p = &desc->Vc1;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) && VeIdentityMapOne(d, p->AuxPhys, ext->Aux);
    for (ULONG i = 0u; ok && i < SUNXI_VE_VC1_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma);
    }
    return ok;
}

static BOOLEAN VeVc1NamesIova(const SUNXI_VE_VC1_DESC *desc)
{
    const SUNXI_VE_VC1_PARAMS *p = &desc->Vc1;
    if (VeBelowIdentity(desc->BitstreamPhys) || VeBelowIdentity(p->AuxPhys)) return TRUE;
    for (ULONG i = 0u; i < SUNXI_VE_VC1_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (VeBelowIdentity(f->LumaPhys) || VeBelowIdentity(f->ChromaPhys)) return TRUE;
    }
    return FALSE;
}

/* Lock held. JPEG: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapJpegLocked(VE_DEVICE *d, const SUNXI_VE_JPEG_DESC *desc, const SUNXI_VE_JPEG_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    return VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) &&
           VeIdentityMapOne(d, desc->Jpeg.Output.LumaPhys, ext->Luma) &&
           VeIdentityMapOne(d, desc->Jpeg.Output.ChromaPhys, ext->Chroma);
}

static BOOLEAN VeJpegNamesIova(const SUNXI_VE_JPEG_DESC *desc)
{
    return VeBelowIdentity(desc->BitstreamPhys) || VeBelowIdentity(desc->Jpeg.Output.LumaPhys) ||
           VeBelowIdentity(desc->Jpeg.Output.ChromaPhys);
}

/* Lock held. VP9: as VeIdentityMapSliceLocked. */
static BOOLEAN VeIdentityMapVp9Locked(VE_DEVICE *d, const SUNXI_VE_VP9_DESC *desc, const SUNXI_VE_VP9_EXTENTS *ext)
{
    if (!d->Iommu.MapIdentity) return FALSE;
    BOOLEAN ok = VeIdentityMapOne(d, desc->BitstreamPhys, ext->Bitstream) &&
                 VeIdentityMapOne(d, desc->TablePhys, ext->Table) &&
                 VeIdentityMapOne(d, desc->NeighbourPhys, ext->Neighbour) &&
                 VeIdentityMapOne(d, desc->ColMvPhys, ext->ColMv);
    for (ULONG i = 0u; ok && i < SUNXI_VE_VP9_FRAMES; ++i) {
        const SUNXI_VE_VP9_FRAME *f = &desc->Vp9.Frames[i];
        if (f->LumaPhys == 0u) continue;
        ok = VeIdentityMapOne(d, f->LumaPhys, ext->Frames[i].Luma) &&
             VeIdentityMapOne(d, f->ChromaPhys, ext->Frames[i].Chroma);
    }
    return ok;
}

static BOOLEAN VeVp9NamesIova(const SUNXI_VE_VP9_DESC *desc)
{
    if (VeBelowIdentity(desc->BitstreamPhys) || VeBelowIdentity(desc->TablePhys) ||
        VeBelowIdentity(desc->NeighbourPhys) || VeBelowIdentity(desc->ColMvPhys)) {
        return TRUE;
    }
    for (ULONG i = 0u; i < SUNXI_VE_VP9_FRAMES; ++i) {
        const SUNXI_VE_VP9_FRAME *f = &desc->Vp9.Frames[i];
        if (f->LumaPhys == 0u) continue;
        if (VeBelowIdentity(f->LumaPhys) || VeBelowIdentity(f->ChromaPhys)) return TRUE;
    }
    return FALSE;
}

static BOOLEAN VeAnyIdentityMapLocked(VE_DEVICE *d, const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return VeIdentityMapHevcSliceLocked(d, s->Hevc, s->HevcExt);
    case SunxiVeCodecMpeg12: return VeIdentityMapMpeg12Locked(d, s->Mpeg12, s->Mpeg12Ext);
    case SunxiVeCodecVp8: return VeIdentityMapVp8Locked(d, s->Vp8, s->Vp8Ext);
    case SunxiVeCodecMpeg4: return VeIdentityMapMpeg4Locked(d, s->Mpeg4, s->Mpeg4Ext);
    case SunxiVeCodecJpeg: return VeIdentityMapJpegLocked(d, s->Jpeg, s->JpegExt);
    case SunxiVeCodecVp9: return VeIdentityMapVp9Locked(d, s->Vp9, s->Vp9Ext);
    case SunxiVeCodecVc1: return VeIdentityMapVc1Locked(d, s->Vc1, s->Vc1Ext);
    default: return VeIdentityMapSliceLocked(d, s->H264, s->H264Ext);
    }
}

static BOOLEAN VeAnyNamesIova(const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return VeHevcSliceNamesIova(s->Hevc);
    case SunxiVeCodecMpeg12: return VeMpeg12NamesIova(s->Mpeg12);
    case SunxiVeCodecVp8: return VeVp8NamesIova(s->Vp8);
    case SunxiVeCodecMpeg4: return VeMpeg4NamesIova(s->Mpeg4);
    case SunxiVeCodecJpeg: return VeJpegNamesIova(s->Jpeg);
    case SunxiVeCodecVp9: return VeVp9NamesIova(s->Vp9);
    case SunxiVeCodecVc1: return VeVc1NamesIova(s->Vc1);
    default: return VeSliceNamesIova(s->H264);
    }
}

/*
 * The caller does not vouch for the sizes: it says how much memory follows
 * each address, and the slice is started only if the engine stays inside.
 * A slice that fails in the engine is still STATUS_SUCCESS here: what
 * happened is in the result, as for the bring-up IOCTL.
 */
static NTSTATUS VeSubmitAnyChecked(
    VE_DEVICE *d,
    const VE_ANY_SLICE *s,
    VE_ADDRESS_SPACE space,
    SUNXI_VE_SLICE_RESULT *Result)
{
    if (!d || !s || !Result) return STATUS_INVALID_PARAMETER;
    if (!VeAnyValid(s)) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Result, sizeof(*Result));
    if (!d->Active) return STATUS_DEVICE_NOT_READY;

    Result->Check = (ULONG)VeAnyCheck(s);
    if (Result->Check != SunxiVeSliceOk) return STATUS_SUCCESS;
    if (!VeAnyFits(s)) return STATUS_SUCCESS;
    Result->Fits = 1u;

    if (space != VeSpacePhysical) VeFindIommu(d);   /* passive, outside Lock */
    if (space == VeSpaceIova && !d->Iommu.MapPages) {
        Result->Fits = 0u;
        return STATUS_NOT_SUPPORTED;
    }
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    /*
     * The bring-up IOCTLs reset the engine for the width of their stream;
     * so does a caller whose stream has another width or codec than the
     * last slice.
     */
    const ULONG widthInMbs = (VeSliceWidth(s) + 15u) / 16u;
    if (d->IfaceWidthInMbs != widthInMbs || d->IfaceCodec != (ULONG)s->Codec || d->Configured) {
        SUNXI_VE_HW_IO io = MakeVeIo(d);
        /* The reset leaves the codec's own block selected (the start functions write the same VE_MODE). */
        SunxiVeHwResetEngine(&io, d->Quirks, VeSliceWidth(s), VeAnyEngine(s->Codec));
        InterlockedExchange(&d->ActiveCodec, (LONG)SunxiVeCodecH264);
        d->IfaceWidthInMbs = widthInMbs;
        d->IfaceCodec = (ULONG)s->Codec;
        d->Configured = FALSE;      /* the pool's stream is no longer set up */
    }
    /*
     * With the IOMMU, the caller may name IOVAs (scattered BOs it mapped)
     * next to physical addresses: translate, with the physical ones mapped
     * at themselves. Physical slices of version 3 and 4 run untranslated.
     * The engine is idle here (one slice at a time, under Lock).
     */
    switch (space) {
    case VeSpacePhysical:
        VeTranslateLocked(d, FALSE);
        break;
    case VeSpaceIova:
        VeTranslateLocked(d, VeAnyIdentityMapLocked(d, s));
        if (!d->Translating) {
            Result->Fits = 0u;
            KeReleaseMutex(&d->Lock, FALSE);
            TraceLoggingWrite(SunxiTrace, "CedarVeIovaSliceRefused",
                TraceLoggingString("translation could not be switched on", "Reason"),
                TraceLoggingUInt32((UINT32)s->Codec, "Codec"));
            return STATUS_NOT_SUPPORTED;
        }
        break;
    default:
        /* Version 2's SubmitSliceChecked (H.264 only). */
        VeTranslateLocked(d, d->Iommu.MapPages != NULL && s->Codec == SunxiVeCodecH264 &&
                                 VeIdentityMapSliceLocked(d, s->H264, s->H264Ext));
        break;
    }
    if (!d->Translating && VeAnyNamesIova(s)) {
        /* An IOVA on physical addresses would be a register block: not started. */
        Result->Fits = 0u;
        KeReleaseMutex(&d->Lock, FALSE);
        return STATUS_SUCCESS;
    }
    const NTSTATUS run = VeRunAnySliceLocked(d, s, 0ULL, FALSE, &Result->IrqStatus);
    {
        SUNXI_VE_HW_IO io = MakeVeIo(d);
        Result->DecodedMbs = VeAnyDecoded(&io, s->Codec);
    }
    /* Every failed job, and the first 16 / every 256th good one of each codec. */
    const ULONG ci = (ULONG)s->Codec < 8u ? (ULONG)s->Codec : 0u;
    const LONG n = InterlockedIncrement(&d->DiagJobs[ci]);
    if (!NT_SUCCESS(run) || n <= 16 || (n & 255) == 0) {
        TraceLoggingWrite(SunxiTrace, "CedarVeJob",
            TraceLoggingUInt32((UINT32)s->Codec, "Codec"),
            TraceLoggingInt32(n, "Job"),
            TraceLoggingHexInt32(run, "Run"),   /* NTSTATUS: 0, 0xC00000B5 IO_TIMEOUT, 0xC0000185 IO_DEVICE_ERROR */
            TraceLoggingBoolean(d->DiagStarted, "Started"),
            TraceLoggingHexUInt32(d->DiagMode, "VeMode"),
            TraceLoggingHexUInt32(d->DiagStatusReg, "BlockStatus"),
            TraceLoggingHexUInt32(Result->IrqStatus, "IrqStatus"),
            TraceLoggingUInt32(Result->DecodedMbs, "Decoded"),
            TraceLoggingBoolean(d->Translating, "Translating"),
            TraceLoggingUInt32(VeSliceWidth(s), "Width"),
            TraceLoggingHexUInt32(d->DiagRegs[0], "BitsAddr"),
            TraceLoggingHexUInt32(d->DiagRegs[1], "BitsOffset"),
            TraceLoggingHexUInt32(d->DiagRegs[2], "BitsLen"),
            TraceLoggingHexUInt32(d->DiagRegs[3], "BitsEnd"),
            TraceLoggingHexUInt32(d->DiagRegs[4], "Progress"),
            TraceLoggingHexUInt32(d->DiagRegs[5], "Ctrl"));
    }
    if (!NT_SUCCESS(run) && d->DiagStarted && InterlockedIncrement(&d->DiagDumps) <= 8) {
        /* Which address register points nowhere: VE top 0x000-0x0FC and the block's 0x100 bytes, as left by the job. */
        TraceLoggingWrite(SunxiTrace, "CedarVeRegDump",
            TraceLoggingUInt32((UINT32)s->Codec, "Codec"),
            TraceLoggingHexUInt32(VeAnyStatusRegister(s->Codec) & ~0xFFu, "BlockBase"),
            TraceLoggingHexUInt32Array(d->DiagTop, 64, "Top"),
            TraceLoggingHexUInt32Array(d->DiagBlock, 64, "Block"));
    }
    KeReleaseMutex(&d->Lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS VeSubmitChecked(
    VE_DEVICE *d,
    const SUNXI_VE_SLICE_DESC *Desc,
    const SUNXI_VE_SLICE_EXTENTS *Extents,
    VE_ADDRESS_SPACE space,
    SUNXI_VE_SLICE_RESULT *Result)
{
    if (!d || !Desc || !Extents || !Result) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecH264, Desc, Extents, NULL, NULL, NULL, NULL, NULL, NULL };
    return VeSubmitAnyChecked(d, &s, space, Result);
}

static NTSTATUS VeIfaceSubmitSliceChecked(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_SLICE_DESC *Desc,
    _In_ const SUNXI_VE_SLICE_EXTENTS *Extents,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    return VeSubmitChecked((VE_DEVICE *)Context, Desc, Extents, VeSpaceAuto, Result);
}

/* Version 3. */
static NTSTATUS VeIfaceSubmitSliceCheckedEx(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_SLICE_DESC *Desc,
    _In_ const SUNXI_VE_SLICE_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if ((Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    return VeSubmitChecked((VE_DEVICE *)Context, Desc, Extents,
                           (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4: version 3's capabilities with HEVC, whose limits are the larger ones. */
static NTSTATUS VeIface4QueryCaps(_In_ PVOID Context, _Out_ SUNXI_VE_CAPS *OutCaps)
{
    const NTSTATUS status = VeIfaceQueryCaps(Context, OutCaps);
    if (!NT_SUCCESS(status)) return status;
    OutCaps->Version = SUNXI_CEDAR_VE_INTERFACE4_VERSION;
    OutCaps->SupportedCodecs = SUNXI_VE_CODEC_BIT_H264 | SUNXI_VE_CODEC_BIT_HEVC | SUNXI_VE_CODEC_BIT_MPEG12 |
                               SUNXI_VE_CODEC_BIT_VP8 | SUNXI_VE_CODEC_BIT_MPEG4 | SUNXI_VE_CODEC_BIT_JPEG |
                               SUNXI_VE_CODEC_BIT_VP9 | SUNXI_VE_CODEC_BIT_HEVC_DESC2 | SUNXI_VE_CODEC_BIT_VC1;
    OutCaps->MaxWidth = SUNXI_VE_HEVC_MAX_WIDTH;    /* each codec checks its own limits as well */
    OutCaps->MaxHeight = 4096u > SUNXI_VE_HEVC_MAX_HEIGHT ? 4096u : SUNXI_VE_HEVC_MAX_HEIGHT;
    return STATUS_SUCCESS;
}

/* Version 4: one HEVC slice segment, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitHevcSlice(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_HEVC_SLICE_DESC *Desc,
    _In_ const SUNXI_VE_HEVC_SLICE_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecHevc, NULL, NULL, Desc, Extents, NULL, NULL, NULL, NULL };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4: one MPEG-1/2 picture, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitMpeg12Picture(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_MPEG12_DESC *Desc,
    _In_ const SUNXI_VE_MPEG12_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecMpeg12, NULL, NULL, NULL, NULL, Desc, Extents, NULL, NULL };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4: one VP8 frame, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitVp8Frame(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_VP8_DESC *Desc,
    _In_ const SUNXI_VE_VP8_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecVp8, NULL, NULL, NULL, NULL, NULL, NULL, Desc, Extents };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4: one MPEG-4 packet / H.263 GOB, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitMpeg4Packet(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_MPEG4_DESC *Desc,
    _In_ const SUNXI_VE_MPEG4_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecMpeg4, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, Desc, Extents, NULL, NULL };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4: one JPEG picture, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitJpegPicture(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_JPEG_DESC *Desc,
    _In_ const SUNXI_VE_JPEG_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecJpeg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, Desc, Extents };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4: one VP9 frame, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitVp9Frame(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_VP9_DESC *Desc,
    _In_ const SUNXI_VE_VP9_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecVp9, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                       Desc, Extents };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 4 (VE 22.0.0.33): one VC-1 picture or field, physical (Flags 0) or IOVA (SUNXI_VE_SLICE_IOVA). */
static NTSTATUS VeIfaceSubmitVc1Picture(
    _In_ PVOID Context,
    _In_ const SUNXI_VE_VC1_DESC *Desc,
    _In_ const SUNXI_VE_VC1_EXTENTS *Extents,
    _In_ ULONG Flags,
    _Out_ SUNXI_VE_SLICE_RESULT *Result)
{
    if (Result) RtlZeroMemory(Result, sizeof(*Result));
    if (!Desc || !Extents || !Result || (Flags & ~SUNXI_VE_SLICE_IOVA) != 0u) return STATUS_INVALID_PARAMETER;
    VE_ANY_SLICE s = { SunxiVeCodecVc1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                       NULL, NULL, Desc, Extents };
    return VeSubmitAnyChecked((VE_DEVICE *)Context, &s,
                              (Flags & SUNXI_VE_SLICE_IOVA) ? VeSpaceIova : VeSpacePhysical, Result);
}

/* Version 3: whether IOVA slices can run (looks sunxi_iommu up once, as the first slice would). */
static NTSTATUS VeIfaceQueryIommu(_In_ PVOID Context, _Out_ ULONG *Flags)
{
    VE_DEVICE *d = (VE_DEVICE *)Context;
    if (Flags) *Flags = 0u;
    if (!d || !Flags) return STATUS_INVALID_PARAMETER;
    if (!d->Active) return STATUS_DEVICE_NOT_READY;
    VeFindIommu(d);
    if (d->Iommu.MapPages && d->Iommu.SetTranslation && d->Iommu.MapIdentity) *Flags = SUNXI_VE_IOMMU_TRANSLATES;
    return STATUS_SUCCESS;
}

NTSTATUS VeRegisterInterfaces(_In_ WDFDEVICE device, _In_ VE_DEVICE *d)
{
    SUNXI_CEDAR_VE_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = SUNXI_CEDAR_VE_INTERFACE_VERSION;
    iface.Header.Context = d;
    iface.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface.QueryCaps = VeIfaceQueryCaps;
    iface.SubmitSlicePhys = VeIfaceSubmitSlicePhys;
    iface.SoftReset = VeIfaceSoftReset;
    iface.RegisterDoneCallback = VeIfaceRegisterDoneCb;
    iface.SubmitSliceChecked = VeIfaceSubmitSliceChecked;

    WDF_QUERY_INTERFACE_CONFIG qiCfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface, &GUID_SUNXI_CEDAR_VE_INTERFACE, NULL);
    NTSTATUS status = WdfDeviceAddQueryInterface(device, &qiCfg);
    if (!NT_SUCCESS(status)) return status;

    /* Version 3 (IOVA slices) under its own GUID; clients find it through the version 2 device interface. */
    SUNXI_CEDAR_VE_INTERFACE3 iface3;
    RtlZeroMemory(&iface3, sizeof(iface3));
    iface3.Header.Size = sizeof(iface3);
    iface3.Header.Version = SUNXI_CEDAR_VE_INTERFACE3_VERSION;
    iface3.Header.Context = d;
    iface3.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface3.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface3.QueryCaps = VeIfaceQueryCaps;
    iface3.SubmitSlicePhys = VeIfaceSubmitSlicePhys;
    iface3.SoftReset = VeIfaceSoftReset;
    iface3.RegisterDoneCallback = VeIfaceRegisterDoneCb;
    iface3.SubmitSliceChecked = VeIfaceSubmitSliceChecked;
    iface3.QueryIommu = VeIfaceQueryIommu;
    iface3.SubmitSliceCheckedEx = VeIfaceSubmitSliceCheckedEx;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface3, &GUID_SUNXI_CEDAR_VE_INTERFACE3, NULL);
    status = WdfDeviceAddQueryInterface(device, &qiCfg);
    if (!NT_SUCCESS(status)) return status;

    /* Version 4 (HEVC) under its own GUID, a superset of version 3. */
    SUNXI_CEDAR_VE_INTERFACE4 iface4;
    RtlZeroMemory(&iface4, sizeof(iface4));
    iface4.Header.Size = sizeof(iface4);
    iface4.Header.Version = SUNXI_CEDAR_VE_INTERFACE4_VERSION;
    iface4.Header.Context = d;
    iface4.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface4.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface4.QueryCaps = VeIface4QueryCaps;
    iface4.SubmitSlicePhys = VeIfaceSubmitSlicePhys;
    iface4.SoftReset = VeIfaceSoftReset;
    iface4.RegisterDoneCallback = VeIfaceRegisterDoneCb;
    iface4.SubmitSliceChecked = VeIfaceSubmitSliceChecked;
    iface4.QueryIommu = VeIfaceQueryIommu;
    iface4.SubmitSliceCheckedEx = VeIfaceSubmitSliceCheckedEx;
    iface4.SubmitHevcSlice = VeIfaceSubmitHevcSlice;
    iface4.SubmitMpeg12Picture = VeIfaceSubmitMpeg12Picture;
    iface4.SubmitVp8Frame = VeIfaceSubmitVp8Frame;
    iface4.SubmitMpeg4Packet = VeIfaceSubmitMpeg4Packet;
    iface4.SubmitJpegPicture = VeIfaceSubmitJpegPicture;
    iface4.SubmitVp9Frame = VeIfaceSubmitVp9Frame;
    iface4.SubmitVc1Picture = VeIfaceSubmitVc1Picture;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface4, &GUID_SUNXI_CEDAR_VE_INTERFACE4, NULL);
    status = WdfDeviceAddQueryInterface(device, &qiCfg);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_SUNXI_CEDAR_VE_INTERFACE, NULL);
}

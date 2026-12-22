/* SPDX-License-Identifier: GPL-2.0-or-later */
// Stage B adapter boundary. Call after acquiring the pinned source and target
// mode records. Publication of a new VidPn is allowed only after applied.
#include <ntddk.h>
#include <dispmprt.h>
#include "transaction.h"
NTSTATUS ModeCommitPinned(const D3DKMDT_VIDPN_SOURCE_MODE *source,const D3DKMDT_VIDPN_TARGET_MODE *target,
    const struct timing *old,const struct timing *candidate,uint64_t generation,
    const struct scanout *oldfb,const struct scanout *newfb,const struct authority *authority,
    const struct transaction_io *io)
{
    if(!source||!target||!old||!candidate||!oldfb||source->Type!=D3DKMDT_RMT_GRAPHICS)return STATUS_INVALID_PARAMETER;
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *format=&source->Format.Graphics;
    const D3DKMDT_VIDEO_SIGNAL_INFO *signal=&target->VideoSignalInfo;
    const uint64_t ht=(uint64_t)candidate->width+candidate->hfront+candidate->hsync+candidate->hback;
    const uint64_t vt=(uint64_t)candidate->height+candidate->vfront+candidate->vsync+candidate->vback;
    if(!ht||ht>MAXULONG||!vt||vt>MAXULONG || ht*vt>MAXULONG ||
        format->PrimSurfSize.cx!=candidate->width || format->PrimSurfSize.cy!=candidate->height ||
        format->VisibleRegionSize.cx!=candidate->width || format->VisibleRegionSize.cy!=candidate->height ||
        format->PixelFormat!=D3DDDIFMT_A8R8G8B8 || format->PixelValueAccessMode!=D3DKMDT_PVAM_DIRECT ||
        format->Stride<(uint64_t)candidate->width*4 || signal->ActiveSize.cx!=candidate->width ||
        signal->ActiveSize.cy!=candidate->height || signal->PixelRate!=candidate->hz ||
        signal->TotalSize.cx!=ht || signal->TotalSize.cy!=vt || signal->ScanLineOrdering!=D3DDDI_VSSLO_PROGRESSIVE ||
        !signal->VSyncFreq.Denominator || !signal->HSyncFreq.Denominator ||
        (uint64_t)signal->VSyncFreq.Numerator*ht*vt!=(uint64_t)candidate->hz*signal->VSyncFreq.Denominator ||
        (uint64_t)signal->HSyncFreq.Numerator*ht!=(uint64_t)candidate->hz*signal->HSyncFreq.Denominator)
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    switch(transact(authority,io,generation,old,candidate,oldfb,newfb)){
    case unchanged:case applied:return STATUS_SUCCESS;
    case refused:return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    case restored:return STATUS_UNSUCCESSFUL;
    default:return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

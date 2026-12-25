/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_cmdlist_copy.cpp - Command list copy, tile copy, MSAA resolve,
 * bundle/indirect execution, present, query, predication, and misc DDIs.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

VOID APIENTRY ClCopyTexRegion(
    D3D12DDI_HCOMMANDLIST hCl,
    CONST D3D12DDIARG_BUFFER_PLACEMENT *pDst,
    D3D12DDIARG_PLACED_RESOURCE dstPlaced,
    UINT dstX, UINT dstY, UINT dstZ,
    CONST D3D12DDIARG_BUFFER_PLACEMENT *pSrc,
    D3D12DDIARG_PLACED_RESOURCE srcPlaced,
    CONST D3D12DDI_BOX *pSrcBox)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !pDst || !pSrc) return;
    auto *dst = static_cast<GpuUmdResource *>(pDst->BaseAddress.UMD.hResource.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(pSrc->BaseAddress.UMD.hResource.pDrvPrivate);
    if (!dst || !src) return;

    auto *opPtr = AllocRecordedOp(cl);
    if (!opPtr) return;
    auto &op = *opPtr;
    op.Kind = GpuUmdRecordedOp::OpCopyTex2D;
    op.Dst = dst;
    op.Src = src;
    op.DstIsBuf = (dst->Type == D3D12DDI_RT_BUFFER);
    op.SrcIsBuf = (src->Type == D3D12DDI_RT_BUFFER);
    op.DstOffset = pDst->BaseAddress.UMD.Offset;
    op.SrcOffset = pSrc->BaseAddress.UMD.Offset;
    op.DstX = dstX;
    op.DstY = dstY;
    op.DstZ = dstZ;
    op.SrcX = pSrcBox ? static_cast<UINT>(pSrcBox->Left) : 0u;
    op.SrcY = pSrcBox ? static_cast<UINT>(pSrcBox->Top) : 0u;
    op.SrcZ = pSrcBox ? static_cast<UINT>(pSrcBox->Front) : 0u;
    const DXGI_FORMAT copyFmt = op.SrcIsBuf ? dst->Format : src->Format;
    const bool copyIsBc = IsBlockCompressedFormat(copyFmt);
    auto extractPitchAndSize = [copyIsBc](const D3D12DDIARG_PLACED_RESOURCE &pr, UINT &pitch, UINT &slicePitch,
                                          UINT &w, UINT &h, UINT &d) {
        if (!pr.pLayout) return;
        if (pr.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED) {
            const auto *l = static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(pr.pLayout);
            pitch = l->Pitch; slicePitch = l->SlicePitch;
            w = copyIsBc ? (l->PhysicalWidth * 4u) : l->PhysicalWidth;
            h = copyIsBc ? (l->PhysicalHeight * 4u) : l->PhysicalHeight;
            d = l->PhysicalDepth ? l->PhysicalDepth : 1u;
        } else if (pr.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
            const auto *l = static_cast<const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *>(pr.pLayout);
            pitch = l->Pitch; slicePitch = l->SlicePitch;
            w = l->VirtualWidth; h = l->VirtualHeight; d = l->VirtualDepth ? l->VirtualDepth : 1u;
        }
    };
    UINT dstW = dst->Width, dstH = (dst->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : dst->Height;
    UINT dstD = (dst->Type == D3D12DDI_RT_TEXTURE3D && dst->DepthOrArraySize) ? dst->DepthOrArraySize : 1u;
    UINT srcW = src->Width, srcH = (src->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : src->Height;
    UINT srcD = (src->Type == D3D12DDI_RT_TEXTURE3D && src->DepthOrArraySize) ? src->DepthOrArraySize : 1u;
    op.DstPitch = dst->RowPitch;
    op.SrcPitch = src->RowPitch;
    const UINT dstBlockRows = copyIsBc ? ((dstH + 3u) / 4u) : (dstH ? dstH : 1u);
    const UINT srcBlockRows = copyIsBc ? ((srcH + 3u) / 4u) : (srcH ? srcH : 1u);
    op.DstSlicePitch = dst->RowPitch * dstBlockRows;
    op.SrcSlicePitch = src->RowPitch * srcBlockRows;
    if (op.DstIsBuf) {
        extractPitchAndSize(dstPlaced, op.DstPitch, op.DstSlicePitch, dstW, dstH, dstD);
        if (!op.DstSlicePitch) op.DstSlicePitch = op.DstPitch * (copyIsBc ? ((dstH + 3u) / 4u) : (dstH ? dstH : 1u));
    } else if (dstPlaced.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        op.DstSubres = static_cast<UINT>(pDst->BaseAddress.UMD.Offset);
        GpuSubresLayout sl = CalcResourceSubresLayout(dst, op.DstSubres);
        op.DstOffset = sl.Offset;
        op.DstPitch = sl.RowPitch;
        op.DstSlicePitch = static_cast<UINT>(sl.SlicePitch);
        dstW = sl.Width; dstH = sl.Height; dstD = sl.Depth;
    }
    if (op.SrcIsBuf) {
        extractPitchAndSize(srcPlaced, op.SrcPitch, op.SrcSlicePitch, srcW, srcH, srcD);
        if (!op.SrcSlicePitch) op.SrcSlicePitch = op.SrcPitch * (copyIsBc ? ((srcH + 3u) / 4u) : (srcH ? srcH : 1u));
    } else if (srcPlaced.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        op.SrcSubres = static_cast<UINT>(pSrc->BaseAddress.UMD.Offset);
        GpuSubresLayout sl = CalcResourceSubresLayout(src, op.SrcSubres);
        op.SrcOffset = sl.Offset;
        op.SrcPitch = sl.RowPitch;
        op.SrcSlicePitch = static_cast<UINT>(sl.SlicePitch);
        srcW = sl.Width; srcH = sl.Height; srcD = sl.Depth;
    }
    op.Width = pSrcBox ? static_cast<UINT>(pSrcBox->Right - pSrcBox->Left) : srcW;
    op.Height = pSrcBox ? static_cast<UINT>(pSrcBox->Bottom - pSrcBox->Top) : srcH;
    op.Depth = pSrcBox ? static_cast<UINT>(pSrcBox->Back - pSrcBox->Front) : srcD;
    if (!op.Depth) op.Depth = 1u;
}

VOID APIENTRY ClResourceCopy(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hDst, D3D12DDI_HRESOURCE hSrc)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!cl || !dst || !src) return;
    if (dst->Type == D3D12DDI_RT_BUFFER || src->Type == D3D12DDI_RT_BUFFER) {
        auto *op = AllocRecordedOp(cl);
        if (!op) return;
        op->Kind = GpuUmdRecordedOp::OpCopyBuffer;
        op->Dst = dst;
        op->Src = src;
        op->SizeBytes = (dst->LogicalBytes < src->LogicalBytes) ? dst->LogicalBytes : src->LogicalBytes;
        return;
    }
    const bool planar = src->Format == DXGI_FORMAT_NV12 || src->Format == DXGI_FORMAT_P010;
    const UINT mips = src->MipLevels ? src->MipLevels : 1u;
    const UINT layers = (src->Type == D3D12DDI_RT_TEXTURE3D || !src->DepthOrArraySize) ? 1u : src->DepthOrArraySize;
    for (UINT s = 0u; s < mips * layers * (planar ? 2u : 1u); ++s) {
        auto *op = AllocRecordedOp(cl);
        if (!op) return;
        const GpuSubresLayout sl = CalcResourceSubresLayout(src, s), dl = CalcResourceSubresLayout(dst, s);
        op->Kind = GpuUmdRecordedOp::OpCopyTex2D;
        op->Dst = dst;
        op->Src = src;
        op->DstSubres = op->SrcSubres = s;
        op->DstOffset = dl.Offset;
        op->SrcOffset = sl.Offset;
        op->DstPitch = dl.RowPitch;
        op->SrcPitch = sl.RowPitch;
        op->DstSlicePitch = static_cast<UINT>(dl.SlicePitch);
        op->SrcSlicePitch = static_cast<UINT>(sl.SlicePitch);
        op->Width = sl.Width;
        op->Height = sl.Height;
        op->Depth = sl.Depth;
    }
}

VOID APIENTRY ClCopyTiles(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HRESOURCE hRes,
    CONST D3D12DDI_TILED_RESOURCE_COORDINATE *pStartCoord,
    CONST D3D12DDI_TILE_REGION_SIZE *pRegionSize,
    D3D12DDI_HRESOURCE hBuf,
    UINT64 bufOffset,
    D3D12DDI_TILE_COPY_FLAGS flags)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *res = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    auto *buf = static_cast<GpuUmdResource *>(hBuf.pDrvPrivate);
    if (!cl || !res || !buf || !pStartCoord) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpCopyTiles;
    op->Dst = res;
    op->Src = buf;
    op->SrcOffset = bufOffset;
    op->TileCoord = *pStartCoord;
    if (pRegionSize) {
        op->TileRegion = *pRegionSize;
    } else {
        op->TileRegion = { 1u, FALSE, 1u, 1u, 1u };
    }
    op->TileCopyFlags = flags;
}

VOID APIENTRY ClCopyBufferRegion(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDIARG_BUFFER_PLACEMENT dstPlace,
    D3D12DDIARG_BUFFER_PLACEMENT srcPlace,
    UINT64 numBytes)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(dstPlace.BaseAddress.UMD.hResource.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(srcPlace.BaseAddress.UMD.hResource.pDrvPrivate);
    if (!cl || !dst || !src || !numBytes) return;
    auto *opPtr = AllocRecordedOp(cl);
    if (!opPtr) return;
    auto &op = *opPtr;
    op.Kind = GpuUmdRecordedOp::OpCopyBuffer;
    op.Dst = dst;
    op.Src = src;
    op.DstOffset = dstPlace.BaseAddress.UMD.Offset;
    op.SrcOffset = srcPlace.BaseAddress.UMD.Offset;
    op.SizeBytes = numBytes;
}

VOID APIENTRY ClResolveSubres(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hDst, UINT dstSub, D3D12DDI_HRESOURCE hSrc, UINT srcSub, DXGI_FORMAT fmt)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!cl || !dst || !src) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpResolveMsaa;
    op->Dst = dst;
    op->Src = src;
    op->ClearFmt = fmt;
    op->DstSubres = dstSub;
    op->SrcSubres = srcSub;
    const GpuSubresLayout sl = CalcResourceSubresLayout(src, srcSub), dl = CalcResourceSubresLayout(dst, dstSub);
    op->Width = (sl.Width < dl.Width) ? sl.Width : dl.Width;
    op->Height = (sl.Height < dl.Height) ? sl.Height : dl.Height;
    op->SrcPitch = src->RowPitch;
    op->DstPitch = dst->RowPitch;
}

VOID APIENTRY ClResolveSubresRegion(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hDst, UINT dstSub, UINT dstX, UINT dstY,
    D3D12DDI_HRESOURCE hSrc, UINT srcSub, D3D12DDI_RECT *pSrcRect, DXGI_FORMAT fmt, D3D12DDI_RESOLVE_MODE)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!cl || !dst || !src) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpResolveMsaa;
    op->Dst = dst;
    op->Src = src;
    op->ClearFmt = fmt;
    op->DstSubres = dstSub;
    op->SrcSubres = srcSub;
    op->DstX = dstX;
    op->DstY = dstY;
    if (pSrcRect && pSrcRect->right > pSrcRect->left && pSrcRect->bottom > pSrcRect->top) {
        op->SrcX = static_cast<UINT>(pSrcRect->left);
        op->SrcY = static_cast<UINT>(pSrcRect->top);
        op->Width = static_cast<UINT>(pSrcRect->right - pSrcRect->left);
        op->Height = static_cast<UINT>(pSrcRect->bottom - pSrcRect->top);
    } else {
        const GpuSubresLayout sl = CalcResourceSubresLayout(src, srcSub), dl = CalcResourceSubresLayout(dst, dstSub);
        op->Width = (sl.Width < dl.Width) ? sl.Width : dl.Width;
        op->Height = (sl.Height < dl.Height) ? sl.Height : dl.Height;
    }
    op->SrcPitch = src->RowPitch;
    op->DstPitch = dst->RowPitch;
}

/* What a bundle did not set itself it inherits from the list that executes it. */
static void InheritRootArgs(GpuUmdRootArgState *args, const GpuUmdRootArgState *from)
{
    for (UINT i = 0u; i < kMaxRootParams; ++i) {
        if (args[i].Kind == GpuUmdRootArgState::ArgNone) {
            args[i] = from[i];
        } else if (args[i].Kind == GpuUmdRootArgState::ArgConstants && from[i].Kind == GpuUmdRootArgState::ArgConstants) {
            for (UINT d = 0u; d < kMaxRootConstDwords; ++d) {
                if (!(args[i].SetConsts >> d & 1ULL)) args[i].Consts[d] = from[i].Consts[d];
            }
            args[i].SetConsts |= from[i].SetConsts;
            if (from[i].NumConsts > args[i].NumConsts) args[i].NumConsts = from[i].NumConsts;
        }
    }
}

VOID APIENTRY ClExecuteBundle(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HCOMMANDLIST hBundle)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *bundle = static_cast<GpuUmdCommandList *>(hBundle.pDrvPrivate);
    if (!cl || !bundle) return;
    for (UINT i = 0u; i < bundle->OpCount; ++i) {
        const GpuUmdRecordedOp &from = bundle->Ops[i];
        auto *op = AllocRecordedOp(cl);
        if (!op) return;
        *op = from;
        op->Rects = nullptr; /* owned by the bundle */
        const bool dispatch = from.Kind == GpuUmdRecordedOp::OpDispatch ||
                              (from.Kind == GpuUmdRecordedOp::OpExecuteIndirect && from.IndirectDispatch);
        if (dispatch) {
            if (!op->RootSig) op->RootSig = cl->ComputeRootSig;
            InheritRootArgs(op->RootArgs, cl->ComputeArgs);
        } else if (from.Kind == GpuUmdRecordedOp::OpDraw || from.Kind == GpuUmdRecordedOp::OpExecuteIndirect) {
            /* All the state of the list, but what bundles set themselves. */
            SnapshotGraphics(op, cl);
            op->Pso = from.Pso;
            op->Topology = from.Topology;
            op->StripCut = from.StripCut;
            if (from.RootSig) op->RootSig = from.RootSig;
            memcpy(op->RootArgs, from.RootArgs, sizeof(op->RootArgs));
            InheritRootArgs(op->RootArgs, cl->GraphicsArgs);
            if (from.NumVbs) {
                op->NumVbs = from.NumVbs;
                memcpy(op->Vbs, from.Vbs, sizeof(op->Vbs));
            }
            if (from.HasIb) {
                op->HasIb = true;
                op->Ib = from.Ib;
            }
        }
    }
    /* What it set stays set. */
    if (bundle->CurPso) cl->CurPso = bundle->CurPso;
    if (bundle->GraphicsRootSig) cl->GraphicsRootSig = bundle->GraphicsRootSig;
    if (bundle->ComputeRootSig) cl->ComputeRootSig = bundle->ComputeRootSig;
    GpuUmdRootArgState args[kMaxRootParams];
    memcpy(args, bundle->GraphicsArgs, sizeof(args));
    InheritRootArgs(args, cl->GraphicsArgs);
    memcpy(cl->GraphicsArgs, args, sizeof(args));
    memcpy(args, bundle->ComputeArgs, sizeof(args));
    InheritRootArgs(args, cl->ComputeArgs);
    memcpy(cl->ComputeArgs, args, sizeof(args));
    if (bundle->NumVbs) {
        cl->NumVbs = bundle->NumVbs;
        memcpy(cl->Vbs, bundle->Vbs, sizeof(cl->Vbs));
    }
    if (bundle->HasIb) {
        cl->HasIb = true;
        cl->Ib = bundle->Ib;
    }
}

VOID APIENTRY ClExecuteIndirect(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HCOMMANDSIGNATURE hSig, UINT maxCount,
    D3D12DDIARG_BUFFER_PLACEMENT argPlace, D3D12DDIARG_BUFFER_PLACEMENT countPlace)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *sig = static_cast<GpuUmdCommandSignature *>(hSig.pDrvPrivate);
    auto *argBuf = static_cast<GpuUmdResource *>(argPlace.BaseAddress.UMD.hResource.pDrvPrivate);
    auto *cntBuf = static_cast<GpuUmdResource *>(countPlace.BaseAddress.UMD.hResource.pDrvPrivate);
    if (!cl || !sig || !argBuf || !maxCount) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpExecuteIndirect;
    op->CmdSig = sig;
    op->MaxIndirectCount = maxCount;
    op->Src = argBuf;
    op->SrcOffset = argPlace.BaseAddress.UMD.Offset;
    op->CountBuf = cntBuf;
    op->CountOffset = countPlace.BaseAddress.UMD.Offset;
    for (UINT a = 0u; a < sig->NumArgs; ++a) {
        if (sig->Args[a].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH) op->IndirectDispatch = true;
    }
    SnapshotGraphics(op, cl);
    if (op->IndirectDispatch) {
        op->RootSig = cl->ComputeRootSig;
        memcpy(op->RootArgs, cl->ComputeArgs, sizeof(op->RootArgs));
    }
}

VOID APIENTRY ClResourceBarrier(D3D12DDI_HCOMMANDLIST hCl, UINT num, CONST D3D12DDIARG_RESOURCE_BARRIER_0022 *)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !num) return;
    /* One is enough: it makes everything written so far visible. */
    if (cl->OpCount && cl->Ops[cl->OpCount - 1u].Kind == GpuUmdRecordedOp::OpBarrier) return;
    auto *op = AllocRecordedOp(cl);
    if (op) op->Kind = GpuUmdRecordedOp::OpBarrier;
}
VOID APIENTRY ClBlt(D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_BLT *) {}

VOID APIENTRY ClPresent(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HCOMMANDQUEUE hQueue,
    CONST D3D12DDIARG_PRESENT_0001 *pArgs, D3D12DDI_PRESENT_0051 *pPresent,
    D3D12DDI_PRESENT_CONTEXTS_0051 *pContexts, D3D12DDI_PRESENT_HWQUEUES_0051 *)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (pContexts && q) {
        pContexts->hContext = q->KmtContext;
        pContexts->BroadcastContextCount = 0u;
    }
    if (!pArgs || !pPresent) return;
    SettleQueue(q);
    GpuUmdResource *src = (pArgs->SurfacesToPresent > 0u && pArgs->phSurfacesToPresent)
        ? static_cast<GpuUmdResource *>(pArgs->phSurfacesToPresent[0].hSurface.pDrvPrivate) : nullptr;
    GpuUmdResource *dst = static_cast<GpuUmdResource *>(pArgs->hDstResource.pDrvPrivate);
    if (src) {
        src->SeenPresent = true;
        pPresent->BroadcastSrcAllocation[0] = src->KmtAlloc;
        if (src->ShareToken && src->CpuBase && src->Width && src->Height && q && q->Device &&
            q->Device->KTCallbacks.pfnEscapeCb) {
            bool zcDone = false;
            if (q->Device->PvrCtx && q->Device->PvrBridge.Present) {
                uint64_t seq = 0ULL;
                const int prc = q->Device->PvrBridge.Present(
                    q->Device->PvrCtx, src->CpuBase, src->ShareToken,
                    src->Width, src->Height, src->RowPitch, static_cast<UINT32>(src->Format),
                    0u, &seq);
                if (prc == 1 || prc == 2) {
                    SUNXI_WDDM_SHARE_ESC esc = {};
                    esc.magic = SUNXI_WDDM_SHARE_ESC_MAGIC;
                    esc.version = SUNXI_WDDM_SHARE_ESC_VERSION;
                    esc.op = SUNXI_WDDM_SHARE_ESC_QUERY;
                    esc.payload_bytes = static_cast<uint32_t>(sizeof(esc) - 6u * sizeof(uint32_t));
                    esc.share_token = src->ShareToken;
                    esc.user_ptr = (prc == 1) ? seq : 0ULL;
                    esc.pitch = (prc == 1) ? 3u : 0u; /* pitch=3: flip-model async PublishSeq */
                    D3DDDICB_ESCAPE ecb = {};
                    ecb.pPrivateDriverData = &esc;
                    ecb.PrivateDriverDataSize = sizeof(esc);
                    if (SUCCEEDED(q->Device->KTCallbacks.pfnEscapeCb(q->Device->hRTDevice.handle, &ecb)) &&
                        esc.status == 0u) {
                        if (prc == 1 && (esc.reserved & SUNXI_WDDM_SHARE_REPLY_MPO_SCANOUT)) {
                            uint64_t dummy = 0ULL;
                            q->Device->PvrBridge.Present(
                                q->Device->PvrCtx, src->CpuBase, src->ShareToken,
                                src->Width, src->Height, src->RowPitch, static_cast<UINT32>(src->Format),
                                1u, &dummy);
                        }
                        zcDone = true;
                    }
                }
            }
            if (!zcDone) {
                if (q->Device->PvrCtx && q->Device->PvrBridge.SyncCpu) {
                    q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, src->CpuBase, 0u);
                }
                SUNXI_WDDM_SHARE_ESC esc = {};
                esc.magic = SUNXI_WDDM_SHARE_ESC_MAGIC;
                esc.version = SUNXI_WDDM_SHARE_ESC_VERSION;
                esc.op = SUNXI_WDDM_SHARE_ESC_WRITE;
                esc.share_token = src->ShareToken;
                esc.user_ptr = reinterpret_cast<UINT64>(src->CpuBase);
                esc.pitch = src->RowPitch;
                esc.height = src->Height;
                esc.row_bytes = src->Width * (src->Bpp ? src->Bpp : 4u);
                D3DDDICB_ESCAPE ecb = {};
                ecb.pPrivateDriverData = &esc;
                ecb.PrivateDriverDataSize = sizeof(esc);
                q->Device->KTCallbacks.pfnEscapeCb(q->Device->hRTDevice.handle, &ecb);
            }
        }
    }
    if (dst) pPresent->BroadcastDstAllocation[0] = dst->KmtAlloc;
    TraceFmt(L"sunxi_gpu_d3d12: ClPresent src=%p(kmt=0x%x) dst=%p(kmt=0x%x)",
             src, src ? src->KmtAlloc : 0u, dst, dst ? dst->KmtAlloc : 0u);
    if (cl && src && dst && src->CpuBase && dst->CpuBase) {
        auto *op = AllocRecordedOp(cl);
        if (op) {
            op->Kind = GpuUmdRecordedOp::OpCopyTex2D;
            op->Dst = dst;
            op->Src = src;
            op->Width = (src->Width < dst->Width) ? src->Width : dst->Width;
            op->Height = (src->Height < dst->Height) ? src->Height : dst->Height;
            op->SrcPitch = src->RowPitch;
            op->DstPitch = dst->RowPitch;
            pPresent->AddedGpuWork = TRUE;
        }
    }
}

VOID APIENTRY ClBeginQuery(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HQUERYHEAP hQh, D3D12DDI_QUERY_TYPE qType, UINT idx)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *qh = static_cast<GpuUmdQueryHeap *>(hQh.pDrvPrivate);
    if (!cl || !qh || idx >= qh->Count) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpBeginQuery;
    op->QueryHeap = qh;
    op->QueryType = qType;
    op->QueryStart = idx;
}

VOID APIENTRY ClEndQuery(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HQUERYHEAP hQh, D3D12DDI_QUERY_TYPE qType, UINT idx)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *qh = static_cast<GpuUmdQueryHeap *>(hQh.pDrvPrivate);
    if (!cl || !qh || idx >= qh->Count) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpEndQuery;
    op->QueryHeap = qh;
    op->QueryType = qType;
    op->QueryStart = idx;
}

VOID APIENTRY ClResolveQuery(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HQUERYHEAP hQh, D3D12DDI_QUERY_TYPE qType,
    UINT startEl, UINT elCount, D3D12DDI_HRESOURCE hDstBuf, UINT64 dstOffset)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *qh = static_cast<GpuUmdQueryHeap *>(hQh.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDstBuf.pDrvPrivate);
    if (!cl || !qh || !dst || !elCount) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpResolveQuery;
    op->QueryHeap = qh;
    op->QueryType = qType;
    op->QueryStart = startEl;
    op->QueryCount = elCount;
    op->Dst = dst;
    op->DstOffset = dstOffset;
}

VOID APIENTRY ClSetPredication(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hBuf, UINT64 offset, D3D12DDI_PREDICATION_OP predOp)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpSetPredication;
    op->Src = static_cast<GpuUmdResource *>(hBuf.pDrvPrivate);
    op->SrcOffset = offset;
    op->PredOp = predOp;
}

VOID APIENTRY ClSetProtSession(D3D12DDI_HCOMMANDLIST, D3D12DDI_HPROTECTEDRESOURCESESSION_0030) {}

VOID APIENTRY ClWriteBufferImm(
    D3D12DDI_HCOMMANDLIST hCl, UINT count,
    CONST D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *pParams,
    CONST D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !pParams || !count) return;
    for (UINT i = 0u; i < count; ++i) {
        auto *op = AllocRecordedOp(cl);
        if (!op) return;
        op->Kind = GpuUmdRecordedOp::OpWriteImm;
        op->ImmDstVa = pParams[i].Dst;
        op->ImmVal = pParams[i].Value;
    }
}

VOID APIENTRY ClSetViewInstanceMask(D3D12DDI_HCOMMANDLIST, UINT) {}
VOID APIENTRY ClInitializeMetaCommand(D3D12DDI_HCOMMANDLIST, D3D12DDI_HMETACOMMAND_0052, CONST void *, SIZE_T) {}
VOID APIENTRY ClExecuteMetaCommand(D3D12DDI_HCOMMANDLIST, D3D12DDI_HMETACOMMAND_0052, CONST void *, SIZE_T) {}

} // namespace sunxi_d3d12

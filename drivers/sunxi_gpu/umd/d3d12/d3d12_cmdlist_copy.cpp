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
    auto *opPtr = AllocRecordedOp(cl);
    if (!opPtr) return;
    auto &op = *opPtr;
    if (dst->Type == D3D12DDI_RT_TEXTURE2D && src->Type == D3D12DDI_RT_TEXTURE2D &&
        dst->Width == src->Width && dst->Height == src->Height &&
        dst->MipLevels <= 1u && src->MipLevels <= 1u &&
        dst->DepthOrArraySize <= 1u && src->DepthOrArraySize <= 1u &&
        dst->SampleCount <= 1u && src->SampleCount <= 1u &&
        dst->Format != DXGI_FORMAT_NV12 && dst->Format != DXGI_FORMAT_P010) {
        op.Kind = GpuUmdRecordedOp::OpCopyTex2D;
        op.Dst = dst;
        op.Src = src;
        op.Width = dst->Width;
        op.Height = dst->Height;
        op.Depth = 1u;
        op.SrcPitch = src->RowPitch;
        op.DstPitch = dst->RowPitch;
        return;
    }
    op.Kind = GpuUmdRecordedOp::OpCopyBuffer;
    op.Dst = dst;
    op.Src = src;
    op.SizeBytes = MinSize(static_cast<size_t>(dst->LogicalBytes), static_cast<size_t>(src->LogicalBytes));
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
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hDst, UINT, D3D12DDI_HRESOURCE hSrc, UINT, DXGI_FORMAT fmt)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!cl || !dst || !src) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = (src->SampleCount > 1u) ? GpuUmdRecordedOp::OpResolveMsaa : GpuUmdRecordedOp::OpCopyTex2D;
    op->Dst = dst;
    op->Src = src;
    op->ClearFmt = fmt;
    op->Width = (src->Width < dst->Width) ? src->Width : dst->Width;
    op->Height = (src->Height < dst->Height) ? src->Height : dst->Height;
    op->SrcPitch = src->RowPitch;
    op->DstPitch = dst->RowPitch;
}

VOID APIENTRY ClResolveSubresRegion(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hDst, UINT, UINT dstX, UINT dstY,
    D3D12DDI_HRESOURCE hSrc, UINT, D3D12DDI_RECT *pSrcRect, DXGI_FORMAT fmt, D3D12DDI_RESOLVE_MODE)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!cl || !dst || !src) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = (src->SampleCount > 1u) ? GpuUmdRecordedOp::OpResolveMsaa : GpuUmdRecordedOp::OpCopyTex2D;
    op->Dst = dst;
    op->Src = src;
    op->ClearFmt = fmt;
    op->DstX = dstX;
    op->DstY = dstY;
    if (pSrcRect && pSrcRect->right > pSrcRect->left && pSrcRect->bottom > pSrcRect->top) {
        op->SrcX = static_cast<UINT>(pSrcRect->left);
        op->SrcY = static_cast<UINT>(pSrcRect->top);
        op->Width = static_cast<UINT>(pSrcRect->right - pSrcRect->left);
        op->Height = static_cast<UINT>(pSrcRect->bottom - pSrcRect->top);
    } else {
        op->Width = (src->Width < dst->Width) ? src->Width : dst->Width;
        op->Height = (src->Height < dst->Height) ? src->Height : dst->Height;
    }
    op->SrcPitch = src->RowPitch;
    op->DstPitch = dst->RowPitch;
}

VOID APIENTRY ClExecuteBundle(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HCOMMANDLIST hBundle)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *bundle = static_cast<GpuUmdCommandList *>(hBundle.pDrvPrivate);
    if (!cl || !bundle) return;
    for (UINT i = 0u; i < bundle->OpCount; ++i) {
        auto *op = AllocRecordedOp(cl);
        if (!op) return;
        *op = bundle->Ops[i];
        /* Bundles inherit direct command list OM/RS state (RTVs, DSV, viewport, scissor, blend factor, stencil ref). */
        if (op->Kind == GpuUmdRecordedOp::OpDraw || op->Kind == GpuUmdRecordedOp::OpExecuteIndirect) {
            op->NumRtvs = cl->NumRtvs;
            for (UINT r = 0u; r < cl->NumRtvs && r < SUNXI_D12_MAX_RTVS; ++r) {
                op->Rtvs[r] = cl->Rtvs[r];
                op->RtvFmts[r] = cl->RtvFmts[r];
            }
            op->Dst = (cl->NumRtvs > 0u) ? cl->Rtvs[0] : nullptr;
            op->Dsv = cl->Dsv;
            op->DsvFmt = cl->DsvFmt;
            memcpy(op->BlendFactor, cl->BlendFactor, sizeof(op->BlendFactor));
            op->StencilRef = cl->StencilRef;
            op->Viewport = cl->Viewport;
            op->HasViewport = cl->HasViewport;
            op->Scissor = cl->Scissor;
            op->HasScissor = cl->HasScissor;
        }
    }
    /* Per D3D12 spec, PSO set in bundle persists on the direct command list after ExecuteBundle. */
    if (bundle->CurPso) cl->CurPso = bundle->CurPso;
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
    op->Pso = cl->CurPso;
    bool isDispatch = false;
    for (UINT a = 0u; a < sig->NumArgs; ++a) {
        if (sig->Args[a].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
            isDispatch = true;
            break;
        }
    }
    if (isDispatch) {
        op->RootSig = cl->ComputeRootSig ? cl->ComputeRootSig : (cl->CurPso ? cl->CurPso->RootSig : nullptr);
        memcpy(op->RootArgs, cl->ComputeArgs, sizeof(op->RootArgs));
    } else {
        op->RootSig = cl->GraphicsRootSig ? cl->GraphicsRootSig : (cl->CurPso ? cl->CurPso->RootSig : nullptr);
        memcpy(op->RootArgs, cl->GraphicsArgs, sizeof(op->RootArgs));
    }
    op->NumRtvs = cl->NumRtvs;
    for (UINT i = 0u; i < cl->NumRtvs && i < SUNXI_D12_MAX_RTVS; ++i) {
        op->Rtvs[i] = cl->Rtvs[i];
        op->RtvFmts[i] = cl->RtvFmts[i];
        op->RtvMipSlices[i] = cl->RtvMipSlices[i];
        op->RtvArraySlices[i] = cl->RtvArraySlices[i];
    }
    op->Dst = (cl->NumRtvs > 0u) ? cl->Rtvs[0] : nullptr;
    op->Dsv = cl->Dsv;
    op->DsvFmt = cl->DsvFmt;
    op->DsvMipSlice = cl->DsvMipSlice;
    op->DsvArraySlice = cl->DsvArraySlice;
    memcpy(op->BlendFactor, cl->BlendFactor, sizeof(op->BlendFactor));
    op->StencilRef = cl->StencilRef;
    op->HasDynDepthBias = cl->HasDynDepthBias;
    op->DynDepthBias = cl->DynDepthBias;
    op->DynDepthBiasClamp = cl->DynDepthBiasClamp;
    op->DynSlopeScaledDepthBias = cl->DynSlopeScaledDepthBias;
    op->Topology = cl->Topology;
    op->NumVbs = cl->NumVbs;
    memcpy(op->Vbs, cl->Vbs, sizeof(op->Vbs));
    op->Ib = cl->Ib;
    op->HasIb = cl->HasIb;
    op->Viewport = cl->Viewport;
    op->HasViewport = cl->HasViewport;
    op->Scissor = cl->Scissor;
    op->HasScissor = cl->HasScissor;
}

VOID APIENTRY ClResourceBarrier(D3D12DDI_HCOMMANDLIST, UINT, CONST D3D12DDIARG_RESOURCE_BARRIER_0022 *) {}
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

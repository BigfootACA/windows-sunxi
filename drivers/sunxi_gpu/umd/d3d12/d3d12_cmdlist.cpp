/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_cmdlist.cpp - Command list recording DDIs (0052/0053/0074/0099)
 * including draw/dispatch, clears, render passes, barriers, and pipeline/root state.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

/* ---------- DDI 0054..0099 Command List Extensions ---------- */

VOID APIENTRY ClBuildRtAs0054(D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054 *) {}
VOID APIENTRY ClEmitRtPostbuildInfo0054(
    D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_0054 *) {}
VOID APIENTRY ClCopyRtAs0054(D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_COPY_RAYTRACING_ACCELERATION_STRUCTURE_0054 *) {}
VOID APIENTRY ClSetPipelineState1_0054(D3D12DDI_HCOMMANDLIST, D3D12DDI_HSTATEOBJECT_0054) {}
VOID APIENTRY ClDispatchRays0054(D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_DISPATCH_RAYS_0054 *) {}
VOID APIENTRY ClRsSetShadingRate0062(
    D3D12DDI_HCOMMANDLIST, D3D12DDI_SHADING_RATE_0062, CONST D3D12DDI_SHADING_RATE_COMBINER_0062 *) {}
VOID APIENTRY ClRsSetShadingRateImage0062(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE) {}
VOID APIENTRY ClDispatchMesh0074(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT) {}
VOID APIENTRY ClBarrier0094(D3D12DDI_HCOMMANDLIST hCl, UINT32 numGroups, CONST D3D12DDIARG_BARRIER_0094 *pGroups)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !numGroups || !pGroups) return;
    auto *op = AllocRecordedOp(cl);
    if (op) op->Kind = GpuUmdRecordedOp::OpBarrier;
}
VOID APIENTRY ClOmSetAlphaBlendFactor0092(D3D12DDI_HCOMMANDLIST hCl, FLOAT alpha)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) cl->BlendFactor[3] = alpha;
}
VOID APIENTRY ClOmSetFrontAndBackStencilRef0095(D3D12DDI_HCOMMANDLIST hCl, UINT frontRef, UINT backRef)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    cl->StencilRef = frontRef;
    cl->StencilRefBack = backRef;
}
VOID APIENTRY ClRsSetDepthBias0099(D3D12DDI_HCOMMANDLIST hCl, FLOAT bias, FLOAT clamp, FLOAT slope)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    cl->HasDynDepthBias = true;
    cl->DynDepthBias = bias;
    cl->DynDepthBiasClamp = clamp;
    cl->DynSlopeScaledDepthBias = slope;
}
VOID APIENTRY ClIaSetIbStripCut0099(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE cut)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    cl->HasDynStripCut = true;
    cl->IbStripCut = (cut == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF) ? 0xFFFFu
        : (cut == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF) ? 0xFFFFFFFFu : 0u;
}

/* ---------- Command List DDI (0052) ---------- */

GpuUmdRecordedOp *AllocRecordedOp(GpuUmdCommandList *cl)
{
    if (!cl || !cl->Ops) return nullptr;
    if (cl->OpCount >= cl->OpCap) {
        if (cl->OpCap >= 65536u) return nullptr;
        UINT newCap = cl->OpCap * 2u;
        if (newCap > 65536u) newCap = 65536u;
        auto *grown = static_cast<GpuUmdRecordedOp *>(realloc(cl->Ops, static_cast<SIZE_T>(newCap) * sizeof(GpuUmdRecordedOp)));
        if (!grown) return nullptr;
        cl->Ops = grown;
        cl->OpCap = newCap;
    }
    auto *op = &cl->Ops[cl->OpCount++];
    memset(op, 0, sizeof(*op));
    return op;
}

VOID APIENTRY ClClose(D3D12DDI_HCOMMANDLIST) {}
VOID APIENTRY ClReset(D3D12DDI_HCOMMANDLIST hCl, CONST D3D12DDIARG_RESETCOMMANDLIST_0040 *)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    const bool own = ReleaseOps(cl);
    /* Everything but the memory for the operations. */
    GpuUmdDevice *const dev = cl->Device;
    GpuUmdCommandPool *const pool = cl->Pool;
    GpuUmdRecordedOp *const ops = own ? cl->Ops : static_cast<GpuUmdRecordedOp *>(calloc(kMaxCmdListOps, sizeof(GpuUmdRecordedOp)));
    const UINT cap = own ? cl->OpCap : ops ? kMaxCmdListOps : 0u;
    memset(cl, 0, sizeof(*cl));
    cl->Device = dev;
    cl->Pool = pool;
    cl->Ops = ops;
    cl->OpCap = cap;
    cl->Topology = 4u; /* TRIANGLELIST */
    for (FLOAT &f : cl->BlendFactor) f = 1.0f;
}

/* What a draw of this list uses. */
void SnapshotGraphics(GpuUmdRecordedOp *op, const GpuUmdCommandList *cl)
{
    op->Pso = cl->CurPso;
    op->RootSig = cl->GraphicsRootSig;
    memcpy(op->RootArgs, cl->GraphicsArgs, sizeof(op->RootArgs));
    op->NumRtvs = cl->NumRtvs;
    memcpy(op->Rtvs, cl->Rtvs, sizeof(op->Rtvs));
    memcpy(op->RtvFmts, cl->RtvFmts, sizeof(op->RtvFmts));
    memcpy(op->RtvMipSlices, cl->RtvMipSlices, sizeof(op->RtvMipSlices));
    memcpy(op->RtvArraySlices, cl->RtvArraySlices, sizeof(op->RtvArraySlices));
    memcpy(op->RtvArraySizes, cl->RtvArraySizes, sizeof(op->RtvArraySizes));
    op->Dst = cl->NumRtvs ? cl->Rtvs[0] : nullptr;
    op->Dsv = cl->Dsv;
    op->DsvFmt = cl->DsvFmt;
    op->DsvMipSlice = cl->DsvMipSlice;
    op->DsvArraySlice = cl->DsvArraySlice;
    op->DsvArraySize = cl->DsvArraySize;
    memcpy(op->BlendFactor, cl->BlendFactor, sizeof(op->BlendFactor));
    op->StencilRef = cl->StencilRef;
    op->StencilRefBack = cl->StencilRefBack;
    op->HasDynDepthBias = cl->HasDynDepthBias;
    op->DynDepthBias = cl->DynDepthBias;
    op->DynDepthBiasClamp = cl->DynDepthBiasClamp;
    op->DynSlopeScaledDepthBias = cl->DynSlopeScaledDepthBias;
    op->Topology = cl->Topology;
    op->StripCut = cl->HasDynStripCut ? cl->IbStripCut : cl->CurPso ? cl->CurPso->StripCut : 0u;
    op->NumVbs = cl->NumVbs;
    memcpy(op->Vbs, cl->Vbs, sizeof(op->Vbs));
    op->Ib = cl->Ib;
    op->HasIb = cl->HasIb;
    op->NumViewports = cl->NumViewports;
    memcpy(op->Viewports, cl->Viewports, sizeof(op->Viewports));
    op->NumScissors = cl->NumScissors;
    memcpy(op->Scissors, cl->Scissors, sizeof(op->Scissors));
    op->NumSo = cl->NumSo;
    memcpy(op->So, cl->So, sizeof(op->So));
}

static VOID RecordDrawOp(GpuUmdCommandList *cl, bool indexed, UINT count, UINT instCount,
                         UINT start, INT baseVtx, UINT startInst)
{
    if (!cl || !count || !instCount) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpDraw;
    SnapshotGraphics(op, cl);
    op->Indexed = indexed;
    op->Count = count;
    op->InstanceCount = instCount;
    op->Start = start;
    op->BaseVertex = baseVtx;
    op->StartInstance = startInst;
}

VOID APIENTRY ClDrawInstanced(
    D3D12DDI_HCOMMANDLIST hCl, UINT vtxCount, UINT instCount, UINT startVtx, UINT startInst)
{
    RecordDrawOp(static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate), false, vtxCount, instCount, startVtx, 0, startInst);
}

VOID APIENTRY ClDrawIndexedInstanced(
    D3D12DDI_HCOMMANDLIST hCl, UINT idxCount, UINT instCount, UINT startIdx, INT baseVtx, UINT startInst)
{
    RecordDrawOp(static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate), true, idxCount, instCount, startIdx, baseVtx, startInst);
}

VOID APIENTRY ClDispatch(D3D12DDI_HCOMMANDLIST hCl, UINT gx, UINT gy, UINT gz)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !gx || !gy || !gz) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpDispatch;
    op->Pso = cl->CurPso;
    op->RootSig = cl->ComputeRootSig;
    memcpy(op->RootArgs, cl->ComputeArgs, sizeof(op->RootArgs));
    op->Gx = gx;
    op->Gy = gy;
    op->Gz = gz;
}

/* The rectangles of a clear, kept with the operation. */
static bool KeepRects(GpuUmdRecordedOp *op, UINT num, const D3D12DDI_RECT *rects)
{
    if (!num || !rects) return true;
    op->Rects = static_cast<SunxiD12Rect *>(malloc(sizeof(SunxiD12Rect) * num));
    if (!op->Rects) return false;
    for (UINT i = 0u; i < num; ++i) {
        op->Rects[i] = { static_cast<int32_t>(rects[i].left), static_cast<int32_t>(rects[i].top),
                         static_cast<int32_t>(rects[i].right), static_cast<int32_t>(rects[i].bottom) };
    }
    op->NumRects = num;
    return true;
}

static VOID RecordClearUavOp(
    GpuUmdCommandList *cl, bool isFloat,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpuDesc, D3D12DDI_HRESOURCE hRes,
    const UINT *uVals, const FLOAT *fVals, UINT numRects, const D3D12DDI_RECT *pRects)
{
    if (!cl || !cpuDesc.ptr) return;
    const auto *desc = reinterpret_cast<const GpuUmdDescriptor *>(cpuDesc.ptr);
    auto *res = desc->Res ? desc->Res : static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    if (!res) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = isFloat ? GpuUmdRecordedOp::OpClearUavFloat : GpuUmdRecordedOp::OpClearUavUint;
    op->Dst = res;
    op->ClearView = *desc;
    op->ClearView.Res = res;
    memcpy(op->ClearUint, isFloat ? static_cast<const void *>(fVals) : static_cast<const void *>(uVals), sizeof(op->ClearUint));
    if (!KeepRects(op, numRects, pRects)) op->Kind = GpuUmdRecordedOp::OpNone;
}

VOID APIENTRY ClClearUavUint(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_GPU_DESCRIPTOR_HANDLE,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpuDesc, D3D12DDI_HRESOURCE hRes,
    CONST UINT values[4], UINT numRects, CONST D3D12DDI_RECT *pRects)
{
    RecordClearUavOp(static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate), false,
                     cpuDesc, hRes, values, nullptr, numRects, pRects);
}

VOID APIENTRY ClClearUavFloat(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_GPU_DESCRIPTOR_HANDLE,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpuDesc, D3D12DDI_HRESOURCE hRes,
    CONST FLOAT values[4], UINT numRects, CONST D3D12DDI_RECT *pRects)
{
    RecordClearUavOp(static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate), true,
                     cpuDesc, hRes, nullptr, values, numRects, pRects);
}

VOID APIENTRY ClClearRtv(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_CPU_DESCRIPTOR_HANDLE rtv,
                         CONST FLOAT color[4], UINT numRects, CONST D3D12DDI_RECT *pRects)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !rtv.ptr || !color) return;
    const auto *desc = reinterpret_cast<const GpuUmdDescriptor *>(rtv.ptr);
    if (!desc->Res) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpClearRtv;
    op->Dst = desc->Res;
    op->ClearFmt = desc->Format;
    op->ClearMipSlice = desc->MostDetailedMip;
    op->ClearArraySlice = desc->FirstArraySlice;
    op->ClearArraySize = desc->ArraySize;
    for (int i = 0; i < 4; ++i) op->Color[i] = color[i];
    if (!KeepRects(op, numRects, pRects)) op->Kind = GpuUmdRecordedOp::OpNone;
}

VOID APIENTRY ClClearDsv(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_CPU_DESCRIPTOR_HANDLE dsv, UINT clearFlags,
    FLOAT depth, UINT8 stencil, UINT numRects, CONST D3D12DDI_RECT *pRects)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !dsv.ptr) return;
    const auto *desc = reinterpret_cast<const GpuUmdDescriptor *>(dsv.ptr);
    if (!desc->Res) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpClearDsv;
    op->Dst = desc->Res;
    op->ClearFmt = desc->Format;
    op->ClearMipSlice = desc->MostDetailedMip;
    op->ClearArraySlice = desc->FirstArraySlice;
    op->ClearArraySize = desc->ArraySize;
    op->ClearFlags = clearFlags;
    op->ClearDepth = depth;
    op->ClearStencil = stencil;
    if (!KeepRects(op, numRects, pRects)) op->Kind = GpuUmdRecordedOp::OpNone;
}
static VOID RecordDiscardOp(GpuUmdCommandList *cl, GpuUmdResource *res)
{
    if (!cl || !res) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) return;
    op->Kind = GpuUmdRecordedOp::OpDiscardRes;
    op->Dst = res;
}

VOID APIENTRY ClDiscardRes(
    D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hRes, CONST D3D12DDIARG_DISCARD_RESOURCE_0003 *)
{
    RecordDiscardOp(
        static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate),
        static_cast<GpuUmdResource *>(hRes.pDrvPrivate));
}

VOID APIENTRY ClBeginRenderPass0053(
    D3D12DDI_HCOMMANDLIST hCl,
    UINT numRenderTargets,
    CONST D3D12DDIARG_RENDER_PASS_RENDER_TARGET_DESC_0053 *pRenderTargets,
    CONST D3D12DDIARG_RENDER_PASS_DEPTH_STENCIL_DESC_0053 *pDepthStencil,
    D3D12DDIARG_RENDER_PASS_FLAGS_0053 flags)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    const bool resuming = (flags & D3D12DDI_RENDER_PASS_FLAG_0053_RESUMING_PASS) != 0;

    memset(&cl->RenderPass, 0, sizeof(cl->RenderPass));
    cl->RenderPass.Active = true;
    cl->RenderPass.Flags = flags;
    TraceFmt(L"sunxi_gpu_d3d12: BeginRenderPass0053 nRtv=%u hasDsv=%u flags=0x%x",
             numRenderTargets, pDepthStencil ? 1u : 0u, static_cast<UINT>(flags));

    /* Bind RTVs and handle BeginningAccess */
    cl->NumRtvs = 0u;
    memset(cl->Rtvs, 0, sizeof(cl->Rtvs));
    memset(cl->RtvFmts, 0, sizeof(cl->RtvFmts));
    memset(cl->RtvMipSlices, 0, sizeof(cl->RtvMipSlices));
    memset(cl->RtvArraySlices, 0, sizeof(cl->RtvArraySlices));
    memset(cl->RtvArraySizes, 0, sizeof(cl->RtvArraySizes));

    const UINT nRtv = (pRenderTargets && numRenderTargets > 0u)
        ? ((numRenderTargets < SUNXI_D12_MAX_RTVS) ? numRenderTargets : SUNXI_D12_MAX_RTVS)
        : 0u;
    cl->NumRtvs = nRtv;
    cl->RenderPass.NumRtvs = nRtv;
    for (UINT i = 0u; i < nRtv; ++i) {
        const auto &rt = pRenderTargets[i];
        auto &endRec = cl->RenderPass.Rtvs[i];
        endRec.EndType = rt.EndingAccess.Type;
        if (rt.cpuDescriptor.ptr) {
            const auto *d = reinterpret_cast<const GpuUmdDescriptor *>(rt.cpuDescriptor.ptr);
            cl->Rtvs[i] = d->Res;
            cl->RtvFmts[i] = d->Format;
            cl->RtvMipSlices[i] = d->MostDetailedMip;
            cl->RtvArraySlices[i] = d->FirstArraySlice;
            cl->RtvArraySizes[i] = d->ArraySize;
            endRec.Res = d->Res;
            if (!resuming && d->Res) {
                if (rt.BeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR) {
                    ClClearRtv(hCl, rt.cpuDescriptor, rt.BeginningAccess.Clear.ClearValue.Color, 0u, nullptr);
                } else if (rt.BeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_DISCARD) {
                    RecordDiscardOp(cl, d->Res);
                }
            }
        }
        if (rt.EndingAccess.Type == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE) {
            const auto &rp = rt.EndingAccess.Resolve;
            endRec.ResolveSrc = static_cast<GpuUmdResource *>(rp.hSrcResource.pDrvPrivate);
            endRec.ResolveDst = static_cast<GpuUmdResource *>(rp.hDstResource.pDrvPrivate);
            endRec.ResolveFmt = rp.Format;
            endRec.PreserveResolveSource = rp.PreserveResolveSource;
            const UINT sc = (rp.SubresourceCount < _countof(endRec.ResolveSubs))
                ? rp.SubresourceCount : static_cast<UINT>(_countof(endRec.ResolveSubs));
            endRec.ResolveSubCount = sc;
            for (UINT s = 0u; s < sc && rp.pSubresourceParameters; ++s) {
                endRec.ResolveSubs[s].SrcSubresource = rp.pSubresourceParameters[s].SrcSubresource;
                endRec.ResolveSubs[s].DstSubresource = rp.pSubresourceParameters[s].DstSubresource;
                endRec.ResolveSubs[s].DstX = rp.pSubresourceParameters[s].DstX;
                endRec.ResolveSubs[s].DstY = rp.pSubresourceParameters[s].DstY;
                endRec.ResolveSubs[s].SrcRect = rp.pSubresourceParameters[s].SrcRect;
            }
        }
    }

    /* Bind DSV and handle Depth/Stencil BeginningAccess */
    cl->Dsv = nullptr;
    cl->DsvFmt = DXGI_FORMAT_UNKNOWN;
    cl->DsvMipSlice = 0u;
    cl->DsvArraySlice = 0u;
    if (pDepthStencil && pDepthStencil->cpuDescriptor.ptr) {
        const auto *d = reinterpret_cast<const GpuUmdDescriptor *>(pDepthStencil->cpuDescriptor.ptr);
        cl->Dsv = d->Res;
        cl->DsvFmt = d->Format;
        cl->DsvMipSlice = d->MostDetailedMip;
        cl->DsvArraySlice = d->FirstArraySlice;
        cl->DsvArraySize = d->ArraySize;
        cl->RenderPass.Dsv = d->Res;
        cl->RenderPass.DepthEndType = pDepthStencil->DepthEndingAccess.Type;
        cl->RenderPass.StencilEndType = pDepthStencil->StencilEndingAccess.Type;
        if (pDepthStencil->DepthEndingAccess.Type == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE) {
            const auto &rp = pDepthStencil->DepthEndingAccess.Resolve;
            cl->RenderPass.DepthResolveSrc = static_cast<GpuUmdResource *>(rp.hSrcResource.pDrvPrivate);
            cl->RenderPass.DepthResolveDst = static_cast<GpuUmdResource *>(rp.hDstResource.pDrvPrivate);
            cl->RenderPass.DepthResolveFmt = rp.Format;
            cl->RenderPass.DepthPreserveResolveSource = rp.PreserveResolveSource;
        }
        if (!resuming && d->Res) {
            UINT clearFlags = 0u;
            FLOAT clearDepth = 1.0f;
            UINT8 clearStencil = 0u;
            if (pDepthStencil->DepthBeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR) {
                clearFlags |= 0x1u; /* Depth */
                clearDepth = pDepthStencil->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth;
            }
            if (pDepthStencil->StencilBeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR) {
                clearFlags |= 0x2u; /* Stencil */
                clearStencil = pDepthStencil->StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil;
            }
            if (clearFlags != 0u) {
                ClClearDsv(hCl, pDepthStencil->cpuDescriptor, clearFlags, clearDepth, clearStencil, 0u, nullptr);
            } else if (pDepthStencil->DepthBeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_DISCARD &&
                       (pDepthStencil->StencilBeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_DISCARD ||
                        pDepthStencil->StencilBeginningAccess.Type == D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_NO_ACCESS)) {
                RecordDiscardOp(cl, d->Res);
            }
        }
    }
}

VOID APIENTRY ClEndRenderPass0053(D3D12DDI_HCOMMANDLIST hCl)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    if (cl->RenderPass.Active) {
        const bool suspending = (cl->RenderPass.Flags & D3D12DDI_RENDER_PASS_FLAG_0053_SUSPENDING_PASS) != 0;
        if (!suspending) {
            for (UINT i = 0u; i < cl->RenderPass.NumRtvs; ++i) {
                const auto &rt = cl->RenderPass.Rtvs[i];
                if (rt.EndType == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE &&
                    rt.ResolveSrc && rt.ResolveDst) {
                    const UINT sc = rt.ResolveSubCount ? rt.ResolveSubCount : 1u;
                    for (UINT s = 0u; s < sc; ++s) {
                        auto *op = AllocRecordedOp(cl);
                        if (!op) break;
                        op->Kind = (rt.ResolveSrc->SampleCount > 1u)
                            ? GpuUmdRecordedOp::OpResolveMsaa : GpuUmdRecordedOp::OpCopyTex2D;
                        op->Dst = rt.ResolveDst;
                        op->Src = rt.ResolveSrc;
                        op->ClearFmt = rt.ResolveFmt;
                        UINT w = (rt.ResolveSrc->Width < rt.ResolveDst->Width) ? rt.ResolveSrc->Width : rt.ResolveDst->Width;
                        UINT h = (rt.ResolveSrc->Height < rt.ResolveDst->Height) ? rt.ResolveSrc->Height : rt.ResolveDst->Height;
                        UINT sx = 0u, sy = 0u, dx = 0u, dy = 0u;
                        if (rt.ResolveSubCount > 0u) {
                            const auto &sr = rt.ResolveSubs[s];
                            op->SrcSubres = sr.SrcSubresource;
                            op->DstSubres = sr.DstSubresource;
                            dx = sr.DstX;
                            dy = sr.DstY;
                            if (sr.SrcRect.right > sr.SrcRect.left && sr.SrcRect.bottom > sr.SrcRect.top) {
                                sx = static_cast<UINT>(sr.SrcRect.left);
                                sy = static_cast<UINT>(sr.SrcRect.top);
                                w = static_cast<UINT>(sr.SrcRect.right - sr.SrcRect.left);
                                h = static_cast<UINT>(sr.SrcRect.bottom - sr.SrcRect.top);
                            }
                        }
                        op->SrcX = sx; op->SrcY = sy;
                        op->DstX = dx; op->DstY = dy;
                        op->Width = w; op->Height = h; op->Depth = 1u;
                        op->SrcPitch = rt.ResolveSrc->RowPitch;
                        op->DstPitch = rt.ResolveDst->RowPitch;
                    }
                    if (!rt.PreserveResolveSource) {
                        RecordDiscardOp(cl, rt.ResolveSrc);
                    }
                } else if (rt.EndType == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_DISCARD && rt.Res) {
                    RecordDiscardOp(cl, rt.Res);
                }
            }
            if (cl->RenderPass.Dsv) {
                if (cl->RenderPass.DepthEndType == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE &&
                    cl->RenderPass.DepthResolveSrc && cl->RenderPass.DepthResolveDst) {
                    auto *op = AllocRecordedOp(cl);
                    if (op) {
                        op->Kind = (cl->RenderPass.DepthResolveSrc->SampleCount > 1u)
                            ? GpuUmdRecordedOp::OpResolveMsaa : GpuUmdRecordedOp::OpCopyTex2D;
                        op->Dst = cl->RenderPass.DepthResolveDst;
                        op->Src = cl->RenderPass.DepthResolveSrc;
                        op->ClearFmt = cl->RenderPass.DepthResolveFmt;
                        op->Width = (op->Src->Width < op->Dst->Width) ? op->Src->Width : op->Dst->Width;
                        op->Height = (op->Src->Height < op->Dst->Height) ? op->Src->Height : op->Dst->Height;
                        op->Depth = 1u;
                        op->SrcPitch = op->Src->RowPitch;
                        op->DstPitch = op->Dst->RowPitch;
                    }
                    if (!cl->RenderPass.DepthPreserveResolveSource) {
                        RecordDiscardOp(cl, cl->RenderPass.DepthResolveSrc);
                    }
                } else if (cl->RenderPass.DepthEndType == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_DISCARD &&
                           (cl->RenderPass.StencilEndType == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_DISCARD ||
                            cl->RenderPass.StencilEndType == D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_NO_ACCESS)) {
                    RecordDiscardOp(cl, cl->RenderPass.Dsv);
                }
            }
        }
    }
    memset(&cl->RenderPass, 0, sizeof(cl->RenderPass));
    /* Per D3D12 spec, RTVs and DSV are unbound after EndRenderPass. */
    cl->NumRtvs = 0u;
    memset(cl->Rtvs, 0, sizeof(cl->Rtvs));
    memset(cl->RtvFmts, 0, sizeof(cl->RtvFmts));
    cl->Dsv = nullptr;
    cl->DsvFmt = DXGI_FORMAT_UNKNOWN;
}

VOID APIENTRY ClIaSetTopology(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_PRIMITIVE_TOPOLOGY topo)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) cl->Topology = static_cast<UINT32>(topo);
}
VOID APIENTRY ClRsSetViewports(D3D12DDI_HCOMMANDLIST hCl, UINT num, CONST D3D12DDI_VIEWPORT *pVp)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || (num && !pVp)) return;
    cl->NumViewports = (num < SUNXI_D12_MAX_VIEWPORTS) ? num : SUNXI_D12_MAX_VIEWPORTS;
    for (UINT i = 0u; i < cl->NumViewports; ++i) {
        cl->Viewports[i] = { pVp[i].TopLeftX, pVp[i].TopLeftY, pVp[i].Width, pVp[i].Height, pVp[i].MinDepth, pVp[i].MaxDepth };
    }
}
VOID APIENTRY ClRsSetScissor(D3D12DDI_HCOMMANDLIST hCl, UINT num, CONST D3D12DDI_RECT *pRect)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || (num && !pRect)) return;
    cl->NumScissors = (num < SUNXI_D12_MAX_VIEWPORTS) ? num : SUNXI_D12_MAX_VIEWPORTS;
    for (UINT i = 0u; i < cl->NumScissors; ++i) {
        cl->Scissors[i] = { static_cast<int32_t>(pRect[i].left), static_cast<int32_t>(pRect[i].top),
                            static_cast<int32_t>(pRect[i].right), static_cast<int32_t>(pRect[i].bottom) };
    }
}
VOID APIENTRY ClOmSetBlendFactor(D3D12DDI_HCOMMANDLIST hCl, CONST FLOAT factor[4])
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl && factor) {
        for (int i = 0; i < 4; ++i) cl->BlendFactor[i] = factor[i];
    }
}
VOID APIENTRY ClOmSetStencilRef(D3D12DDI_HCOMMANDLIST hCl, UINT ref)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) cl->StencilRef = cl->StencilRefBack = ref;
}
VOID APIENTRY ClSetPso(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HPIPELINESTATE hPso)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) cl->CurPso = static_cast<GpuUmdPso *>(hPso.pDrvPrivate);
}
VOID APIENTRY ClSetDescHeaps(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_HDESCRIPTORHEAP *) {}

VOID APIENTRY ClSetComputeRootSig(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HROOTSIGNATURE hRs)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) {
        cl->ComputeRootSig = static_cast<GpuUmdRootSig *>(hRs.pDrvPrivate);
        memset(cl->ComputeArgs, 0, sizeof(cl->ComputeArgs));
    }
}
VOID APIENTRY ClSetGraphicsRootSig(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HROOTSIGNATURE hRs)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) {
        cl->GraphicsRootSig = static_cast<GpuUmdRootSig *>(hRs.pDrvPrivate);
        memset(cl->GraphicsArgs, 0, sizeof(cl->GraphicsArgs));
    }
}
static VOID SetRootTableCommon(GpuUmdRootArgState *args, UINT idx, D3D12DDI_GPU_DESCRIPTOR_HANDLE h)
{
    if (!args || idx >= kMaxRootParams) return;
    args[idx].Kind = GpuUmdRootArgState::ArgTable;
    args[idx].PtrOrVa = h.ptr;
}
static VOID SetRootConstCommon(GpuUmdRootArgState *args, UINT idx, UINT val, UINT destOff)
{
    if (!args || idx >= kMaxRootParams || destOff >= kMaxRootConstDwords) return;
    args[idx].Kind = GpuUmdRootArgState::ArgConstants;
    args[idx].Consts[destOff] = val;
    args[idx].SetConsts |= 1ULL << destOff;
    if (destOff + 1u > args[idx].NumConsts) args[idx].NumConsts = destOff + 1u;
}
static VOID SetRootConstsCommon(GpuUmdRootArgState *args, UINT idx, UINT numVals, CONST VOID *pSrc, UINT destOff)
{
    if (!args || idx >= kMaxRootParams || !pSrc || destOff >= kMaxRootConstDwords) return;
    args[idx].Kind = GpuUmdRootArgState::ArgConstants;
    const auto *src = static_cast<const UINT32 *>(pSrc);
    for (UINT i = 0u; i < numVals && (destOff + i) < kMaxRootConstDwords; ++i) {
        args[idx].Consts[destOff + i] = src[i];
        args[idx].SetConsts |= 1ULL << (destOff + i);
        if (destOff + i + 1u > args[idx].NumConsts) args[idx].NumConsts = destOff + i + 1u;
    }
}
static VOID SetRootBufViewCommon(GpuUmdRootArgState *args, UINT idx, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
    if (!args || idx >= kMaxRootParams) return;
    args[idx].Kind = GpuUmdRootArgState::ArgGpuVa;
    args[idx].PtrOrVa = va;
}
VOID APIENTRY ClSetComputeRootTable(D3D12DDI_HCOMMANDLIST hCl, UINT idx, D3D12DDI_GPU_DESCRIPTOR_HANDLE h)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootTableCommon(cl->ComputeArgs, idx, h);
}
VOID APIENTRY ClSetGraphicsRootTable(D3D12DDI_HCOMMANDLIST hCl, UINT idx, D3D12DDI_GPU_DESCRIPTOR_HANDLE h)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootTableCommon(cl->GraphicsArgs, idx, h);
}
VOID APIENTRY ClSetComputeRootConst(D3D12DDI_HCOMMANDLIST hCl, UINT idx, UINT val, UINT destOff)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootConstCommon(cl->ComputeArgs, idx, val, destOff);
}
VOID APIENTRY ClSetGraphicsRootConst(D3D12DDI_HCOMMANDLIST hCl, UINT idx, UINT val, UINT destOff)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootConstCommon(cl->GraphicsArgs, idx, val, destOff);
}
VOID APIENTRY ClSetComputeRootConsts(D3D12DDI_HCOMMANDLIST hCl, UINT idx, UINT numVals, CONST VOID *pSrc, UINT destOff)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootConstsCommon(cl->ComputeArgs, idx, numVals, pSrc, destOff);
}
VOID APIENTRY ClSetGraphicsRootConsts(D3D12DDI_HCOMMANDLIST hCl, UINT idx, UINT numVals, CONST VOID *pSrc, UINT destOff)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootConstsCommon(cl->GraphicsArgs, idx, numVals, pSrc, destOff);
}
VOID APIENTRY ClSetComputeRootBufView(D3D12DDI_HCOMMANDLIST hCl, UINT idx, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootBufViewCommon(cl->ComputeArgs, idx, va);
}
VOID APIENTRY ClSetGraphicsRootBufView(D3D12DDI_HCOMMANDLIST hCl, UINT idx, D3D12DDI_GPU_VIRTUAL_ADDRESS va)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) SetRootBufViewCommon(cl->GraphicsArgs, idx, va);
}
VOID APIENTRY ClIaSetIb(D3D12DDI_HCOMMANDLIST hCl, CONST D3D12DDI_INDEX_BUFFER_VIEW *pIb)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    if (pIb && pIb->BufferLocation && pIb->SizeInBytes) {
        cl->Ib = *pIb;
        cl->HasIb = true;
    } else {
        cl->HasIb = false;
    }
}
VOID APIENTRY ClIaSetVb(D3D12DDI_HCOMMANDLIST hCl, UINT startSlot, UINT numViews, CONST D3D12DDI_VERTEX_BUFFER_VIEW *pViews)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !pViews) return;
    for (UINT i = 0u; i < numViews && (startSlot + i) < SUNXI_D12_MAX_VBS; ++i) {
        cl->Vbs[startSlot + i] = pViews[i];
        if (startSlot + i + 1u > cl->NumVbs) cl->NumVbs = startSlot + i + 1u;
    }
}
VOID APIENTRY ClSoSetTargets(D3D12DDI_HCOMMANDLIST hCl, UINT start, UINT num, CONST D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *pViews)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    for (UINT i = 0u; i < num && start + i < SUNXI_D12_MAX_SO; ++i) {
        cl->So[start + i] = pViews ? pViews[i] : D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW{};
    }
    cl->NumSo = 0u;
    for (UINT i = 0u; i < SUNXI_D12_MAX_SO; ++i) {
        if (cl->So[i].BufferLocation) cl->NumSo = i + 1u;
    }
}
VOID APIENTRY ClOmSetRenderTargets(
    D3D12DDI_HCOMMANDLIST hCl, UINT numRtvs, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pRtvs,
    BOOL rtsSingleHandleToDescRange, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pDsv)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    cl->NumRtvs = 0u;
    memset(cl->Rtvs, 0, sizeof(cl->Rtvs));
    memset(cl->RtvFmts, 0, sizeof(cl->RtvFmts));
    memset(cl->RtvMipSlices, 0, sizeof(cl->RtvMipSlices));
    memset(cl->RtvArraySlices, 0, sizeof(cl->RtvArraySlices));
    memset(cl->RtvArraySizes, 0, sizeof(cl->RtvArraySizes));
    if (numRtvs > 0u && pRtvs) {
        const UINT n = (numRtvs < SUNXI_D12_MAX_RTVS) ? numRtvs : SUNXI_D12_MAX_RTVS;
        for (UINT i = 0u; i < n; ++i) {
            SIZE_T ptr = rtsSingleHandleToDescRange
                ? (pRtvs[0].ptr ? (pRtvs[0].ptr + static_cast<SIZE_T>(i) * kDescriptorSizeBytes) : 0u)
                : pRtvs[i].ptr;
            if (ptr) {
                const auto *d = reinterpret_cast<const GpuUmdDescriptor *>(ptr);
                cl->Rtvs[i] = d->Res;
                cl->RtvFmts[i] = d->Format;
                cl->RtvMipSlices[i] = d->MostDetailedMip;
                cl->RtvArraySlices[i] = d->FirstArraySlice;
                cl->RtvArraySizes[i] = d->ArraySize;
            }
        }
        cl->NumRtvs = n;
    }
    cl->Dsv = nullptr;
    cl->DsvFmt = DXGI_FORMAT_UNKNOWN;
    cl->DsvMipSlice = 0u;
    cl->DsvArraySlice = 0u;
    if (pDsv && pDsv->ptr) {
        const auto *d = reinterpret_cast<const GpuUmdDescriptor *>(pDsv->ptr);
        cl->Dsv = d->Res;
        cl->DsvFmt = d->Format;
        cl->DsvMipSlice = d->MostDetailedMip;
        cl->DsvArraySlice = d->FirstArraySlice;
        cl->DsvArraySize = d->ArraySize;
    }
}
VOID APIENTRY ClSetMarker(D3D12DDI_HCOMMANDLIST, UINT64) {}
VOID APIENTRY ClClearRootArgs(D3D12DDI_HCOMMANDLIST) {}
VOID APIENTRY ClOmSetDepthBounds(D3D12DDI_HCOMMANDLIST, FLOAT, FLOAT) {}
VOID APIENTRY ClSetSamplePos(D3D12DDI_HCOMMANDLIST, UINT, UINT, D3D12DDI_SAMPLE_POSITION *) {}

} // namespace sunxi_d3d12

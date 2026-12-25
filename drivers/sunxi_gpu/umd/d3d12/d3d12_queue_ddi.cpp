/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_queue_ddi.cpp - Command queue DDI entrypoints: ExecuteCommandLists,
 * SignalFence, and WaitForFence.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

/* State that goes from one operation to the next. */
struct ExecState {
    bool                                    Predicated;      /* skip draws, dispatches, clears and copies */
    UINT64                                  Draws;
    UINT64                                  Threads;         /* of compute shaders, while Statistics */
    UINT64                                  Vertices;
    UINT64                                  Primitives;
    bool                                    Statistics;      /* a query of them has begun */
    D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS StatsBegin;
    GpuUmdResource                         *Shared[8];       /* drawn to, and shown by other processes */
    UINT                                    NumShared;
};

static void NoteShared(ExecState *s, GpuUmdResource *r)
{
    if (!r || !r->ShareToken || r->SeenPresent || !r->CpuBase || r->Type != D3D12DDI_RT_TEXTURE2D) return;
    for (UINT i = 0u; i < s->NumShared; ++i) {
        if (s->Shared[i] == r) return;
    }
    if (s->NumShared < _countof(s->Shared)) s->Shared[s->NumShared++] = r;
}

static void NoteTargets(ExecState *s, const GpuUmdRecordedOp &op)
{
    for (UINT i = 0u; i < op.NumRtvs; ++i) NoteShared(s, op.Rtvs[i]);
}

static UINT32 GpuQueryType(D3D12DDI_QUERY_TYPE t)
{
    return (t == D3D12DDI_QUERY_TYPE_OCCLUSION) ? SUNXI_D12_QUERY_OCCLUSION :
           (t == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION) ? SUNXI_D12_QUERY_BINARY_OCCLUSION : SUNXI_D12_QUERY_STREAM_OUT;
}

/* Without restarts of strips. */
static UINT PrimitivesOf(UINT32 topology, UINT vertices)
{
    switch (topology) {
    case 1u: return vertices;                               /* points */
    case 2u: return vertices / 2u;                          /* lines */
    case 3u: return vertices > 1u ? vertices - 1u : 0u;
    case 5u: return vertices > 2u ? vertices - 2u : 0u;     /* strip of triangles */
    case 10u: return vertices / 4u;                         /* with neighbours */
    case 11u: return vertices > 3u ? vertices - 3u : 0u;
    case 12u: return vertices / 6u;
    case 13u: return vertices > 5u ? (vertices - 4u) / 2u : 0u;
    default: return topology >= 33u ? vertices / (topology - 32u) : vertices / 3u;
    }
}

static void BeginQueryOp(GpuUmdDevice *dev, ExecState *s, const GpuUmdRecordedOp &op)
{
    GpuUmdQueryHeap *h = op.QueryHeap;
    if (op.QueryType == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS) {
        s->StatsBegin.IAVertices = s->StatsBegin.VSInvocations = s->Vertices;
        s->StatsBegin.IAPrimitives = s->Primitives;
        s->StatsBegin.CSInvocations = s->Threads;
        s->Statistics = true;
    } else if (h->Queries) {
        void *&q = h->Queries[op.QueryStart];
        if (!q) q = dev->PvrBridge.QueryCreate(dev->PvrCtx, GpuQueryType(op.QueryType));
        dev->PvrBridge.QueryBegin(dev->PvrCtx, q);
    }
}

static void EndQueryOp(GpuUmdDevice *dev, ExecState *s, const GpuUmdRecordedOp &op)
{
    GpuUmdQueryHeap *h = op.QueryHeap;
    if (op.QueryType == D3D12DDI_QUERY_TYPE_TIMESTAMP && h->Values) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        h->Values[op.QueryStart] = static_cast<UINT64>(t.QuadPart);
    } else if (op.QueryType == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS && h->PipeStats) {
        /* What is known here: the other counters stay 0. */
        auto &st = h->PipeStats[op.QueryStart];
        memset(&st, 0, sizeof(st));
        st.IAVertices = s->Vertices - s->StatsBegin.IAVertices;
        st.IAPrimitives = s->Primitives - s->StatsBegin.IAPrimitives;
        st.VSInvocations = s->Vertices - s->StatsBegin.VSInvocations;
        st.CInvocations = st.CPrimitives = st.IAPrimitives;
        st.CSInvocations = s->Threads - s->StatsBegin.CSInvocations;
    } else if (h->Queries && h->Queries[op.QueryStart]) {
        dev->PvrBridge.QueryEnd(dev->PvrCtx, h->Queries[op.QueryStart]);
    }
}

static void ResolveQueryOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    const GpuUmdQueryHeap *h = op.QueryHeap;
    if (op.QueryStart >= h->Count) return;
    const UINT left = h->Count - op.QueryStart, count = (op.QueryCount < left) ? op.QueryCount : left;
    const UINT size = (op.QueryType == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS) ? sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS)
        : (h->Type == D3D12DDI_QUERY_HEAP_TYPE_SO_STATISTICS) ? 16u : 8u;
    for (UINT i = 0u; i < count; ++i) {
        const UINT n = op.QueryStart + i;
        UINT64 v[2] = {};
        const void *data = v;
        if (h->PipeStats) {
            data = &h->PipeStats[n];
        } else if (h->Queries) {
            if (h->Queries[n]) dev->PvrBridge.QueryResult(dev->PvrCtx, h->Queries[n], v);
            if (op.QueryType == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION) v[0] = v[0] ? 1u : 0u;
        } else if (h->Values) {
            v[0] = h->Values[n];
        }
        WriteBuffer(dev, BufferRange(op.Dst, op.DstOffset + static_cast<UINT64>(i) * size, size), data, size);
    }
}

static void RunOp(GpuUmdDevice *dev, ExecState *s, const GpuUmdRecordedOp &op, bool *bridgeWork)
{
    const PvrD12Bridge &b = dev->PvrBridge;
    switch (op.Kind) {
    case GpuUmdRecordedOp::OpBarrier:
        ClearEmptyTiles(dev);
        b.Barrier(dev->PvrCtx);
        return;
    case GpuUmdRecordedOp::OpSetPredication: {
        /* The value counts at this point of the list, not later. */
        s->Predicated = false;
        UINT64 v = 0u;
        if (op.Src && ReadBuffer(dev, op.Src, op.SrcOffset, &v, sizeof(v))) {
            s->Predicated = (op.PredOp == D3D12DDI_PREDICATION_OP_EQUAL_ZERO) ? v == 0u : v != 0u;
        }
        return;
    }
    case GpuUmdRecordedOp::OpWriteImm:
        WriteBuffer(dev, BufferAt(dev, op.ImmDstVa, 4u), &op.ImmVal, 4u);
        return;
    case GpuUmdRecordedOp::OpBeginQuery:
        BeginQueryOp(dev, s, op);
        return;
    case GpuUmdRecordedOp::OpEndQuery:
        EndQueryOp(dev, s, op);
        return;
    case GpuUmdRecordedOp::OpResolveQuery:
        ResolveQueryOp(dev, op);
        return;
    case GpuUmdRecordedOp::OpDiscardRes:
        if (op.Dst && op.Dst->CpuBase) b.InvalidateTex(dev->PvrCtx, op.Dst->CpuBase);
        return;
    default:
        break;
    }
    if (s->Predicated) return;

    switch (op.Kind) {
    case GpuUmdRecordedOp::OpDraw:
        ExecuteDrawOp(dev, op);
        NoteTargets(s, op);
        ++s->Draws;
        s->Vertices += static_cast<UINT64>(op.Count) * op.InstanceCount;
        s->Primitives += static_cast<UINT64>(PrimitivesOf(op.Topology, op.Count)) * op.InstanceCount;
        break;
    case GpuUmdRecordedOp::OpDispatch:
        ExecuteDispatchOp(dev, op, nullptr);
        if (s->Statistics && op.Pso && op.Pso->Cs && op.Pso->Cs->PvrShader) {
            SunxiD12Used u;
            b.ShaderUsed(op.Pso->Cs->PvrShader, &u);
            s->Threads += static_cast<UINT64>(op.Gx) * op.Gy * op.Gz * u.threads;
        }
        break;
    case GpuUmdRecordedOp::OpExecuteIndirect:
        ExecuteIndirectOp(dev, op);
        if (op.IndirectDispatch) break;
        NoteTargets(s, op);
        break;
    case GpuUmdRecordedOp::OpClearRtv:
        NoteShared(s, op.Dst);
        ExecuteClearOp(dev, op);
        break;
    case GpuUmdRecordedOp::OpClearDsv:
    case GpuUmdRecordedOp::OpClearUavUint:
    case GpuUmdRecordedOp::OpClearUavFloat:
        ExecuteClearOp(dev, op);
        break;
    case GpuUmdRecordedOp::OpCopyBuffer:
        ExecuteCopyBufferOp(dev, op);
        break;
    case GpuUmdRecordedOp::OpCopyTex2D:
        if (op.Dst && op.Src && op.Dst->CpuBase && op.Src->CpuBase && op.Width && op.Height) {
            ExecuteCopyTex2DOp(dev, op);
            NoteShared(s, op.Dst);
        }
        break;
    case GpuUmdRecordedOp::OpCopyTiles:
        if (op.Dst && op.Src && op.Dst->CpuBase && op.Src->CpuBase) ExecuteCopyTilesOp(dev, op);
        break;
    case GpuUmdRecordedOp::OpResolveMsaa:
        ExecuteResolveOp(dev, op);
        NoteShared(s, op.Dst);
        break;
    case GpuUmdRecordedOp::OpVideoEncode:
    case GpuUmdRecordedOp::OpVideoResolveEncMeta:
        /* The video engine works on the CPU memory. */
        if (op.Src && op.Src->CpuBase) b.SyncCpu(dev->PvrCtx, op.Src->CpuBase, 0u);
        if (op.CountBuf && op.CountBuf->CpuBase) b.SyncCpu(dev->PvrCtx, op.CountBuf->CpuBase, op.Kind == GpuUmdRecordedOp::OpVideoEncode ? 1u : 0u);
        if (op.Dst && op.Dst->CpuBase) b.SyncCpu(dev->PvrCtx, op.Dst->CpuBase, 1u);
        if (op.Kind == GpuUmdRecordedOp::OpVideoEncode) ExecuteVideoEncodeOp(op);
        else ExecuteVideoResolveEncMetaOp(op);
        return;
    case GpuUmdRecordedOp::OpVideoDecode:
        ExecuteVideoDecodeOp(dev, op);
        return;
    case GpuUmdRecordedOp::OpVideoProcess:
        ExecuteVideoProcessOp(dev, op);
        NoteShared(s, op.Dst);
        return;
    default:
        return;
    }
    *bridgeWork = true;
}

/* marker: also submit to the context of the queue. Not for lists that had to wait: the
 * context may be behind the next Wait already. */
void RunCommandLists(GpuUmdCommandQueue *q, UINT count, CONST D3D12DDI_HCOMMANDLIST *pCmdLists, bool marker)
{
    GpuUmdDevice *dev = q->Device;
    if (TryExecuteAsyncQueueFastPath(q, count, pCmdLists, marker)) return;

    UINT totalOps = 0u;
    bool bridgeWork = false;
    if (dev->PvrCtx) {
        /* All queues of the device share one context of the GPU driver. */
        EnterCriticalSection(&dev->ExecLock);
        for (UINT i = 0u; i < count; ++i) {
            const auto *cl = static_cast<const GpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
            if (!cl) continue;
            ExecState state = {};
            for (UINT k = 0u; k < cl->OpCount; ++k) RunOp(dev, &state, cl->Ops[k], &bridgeWork);
            totalOps += cl->OpCount;
            /* Surfaces of other processes that are not presented: complete before a fence tells them. */
            for (UINT s = 0u; s < state.NumShared; ++s) {
                const GpuUmdResource *r = state.Shared[s];
                uint64_t seq = 0u;
                dev->PvrBridge.Present(dev->PvrCtx, r->CpuBase, r->ShareToken, r->Width, r->Height, r->RowPitch,
                                       static_cast<UINT32>(r->Format), 1u, &seq);
            }
        }
        ClearEmptyTiles(dev);
        dev->PvrBridge.EndExecute(dev->PvrCtx);
        LeaveCriticalSection(&dev->ExecLock);
    }

    /* Submit a WDDM virtual marker when no PowerVR bridge work ran OR on dedicated
     * non-3D/Compute nodes (Copy=2, VideoDecode=3, VideoProcess=4, VideoEncode=5)
     * so WDDM VidSch & Task Manager accurately reflect per-engine node activity (#77). */
    if (marker && (!bridgeWork || q->NodeOrdinal >= 2u)) {
        HRESULT hr = SubmitVirtualMarker(q, totalOps);
        if (FAILED(hr)) {
            TraceFmt(L"sunxi_gpu_d3d12: SubmitVirtualMarker failed 0x%08lx", hr);
            q->Failed = true;
            dev->UMCallbacks.pfnSetErrorCb(dev->hRTDevice, hr);
        }
    }
}

VOID APIENTRY CqExecuteCommandLists(
    D3D12DDI_HCOMMANDQUEUE hQueue,
    UINT count,
    CONST D3D12DDI_HCOMMANDLIST *pCmdLists)
{
    auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!q || !q->Device || !pCmdLists || q->Failed) return;
    if (DeferCommandLists(q, count, pCmdLists)) return;
    RunCommandLists(q, count, pCmdLists, true);
}

VOID APIENTRY CqSignalFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    const auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!pOp) return;
    pOp->PhysicalAdapterMask = 0u;
    if (!q || q->Failed) return;
    auto *f = static_cast<GpuUmdFence *>(pOp->Fence.pDrvPrivate);
    if (!f || f->Device != q->Device) return;
    InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&f->Value), static_cast<LONG64>(pOp->Value));
    pOp->PhysicalAdapterMask = 1u;
}

VOID APIENTRY CqWaitForFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    const auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!pOp) return;
    pOp->PhysicalAdapterMask = 0u;
    if (!q || q->Failed) return;
    auto *f = static_cast<GpuUmdFence *>(pOp->Fence.pDrvPrivate);
    if (!f || f->Device != q->Device) return;
    pOp->PhysicalAdapterMask = 1u;
}

} // namespace sunxi_d3d12

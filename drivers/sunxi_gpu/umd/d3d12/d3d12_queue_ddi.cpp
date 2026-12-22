/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_queue_ddi.cpp - Command queue DDI entrypoints: ExecuteCommandLists,
 * SignalFence, and WaitForFence.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

VOID APIENTRY CqExecuteCommandLists(
    D3D12DDI_HCOMMANDQUEUE hQueue,
    UINT count,
    CONST D3D12DDI_HCOMMANDLIST *pCmdLists)
{
    auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!q || !q->Device || !pCmdLists || q->Failed) return;

    const bool gpuResidentPipeline = (q->Device->PvrCtx != nullptr && q->Device->PvrBridge.SyncCpu != nullptr);

    if (TryExecuteAsyncQueueFastPath(q, count, pCmdLists, gpuResidentPipeline)) {
        return;
    }

    UINT totalOps = 0u;
    bool didBridgeWork = false;

    /* Serialize multi-queue (DIRECT / COMPUTE / mixed) access to the device-shared
     * PowerVR Gallium bridge context, releasing the lock BEFORE SubmitVirtualMarker (#78). */
    {
    struct ScopedExecLock {
        CRITICAL_SECTION *Cs;
        explicit ScopedExecLock(CRITICAL_SECTION *cs) : Cs(cs) { EnterCriticalSection(Cs); }
        ~ScopedExecLock() { LeaveCriticalSection(Cs); }
    } execGuard(&q->Device->ExecLock);

    GpuUmdResource *pendingClearRtv = nullptr;
    UINT pendingClearRtvMip = 0u;
    UINT pendingClearRtvSlice = 0u;
    FLOAT pendingClearColor[4] = {};
    GpuUmdResource *pendingClearDsv = nullptr;
    UINT pendingClearDsvMip = 0u;
    UINT pendingClearDsvSlice = 0u;
    FLOAT pendingClearDepth = 1.0f;
    UINT32 pendingClearStencil = 0u;
    GpuUmdResource *predRes = nullptr;
    UINT64 predOffset = 0ULL;
    D3D12DDI_PREDICATION_OP predOp = D3D12DDI_PREDICATION_OP_EQUAL_ZERO;
    UINT64 executedDraws = 0ULL;
    UINT64 executedDispatches = 0ULL;
    UINT64 executedVertices = 0ULL;
    UINT64 activeOccBeginDraws = 0ULL;
    D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS activeStatsBegin = {};

    bool uavDirty = false;
    GpuUmdResource *sharedRendered[8] = {};
    UINT numSharedRendered = 0u;

    auto trackSharedRendered = [&](GpuUmdResource *r) {
        if (!r || !r->ShareToken || r->SeenPresent || !r->CpuBase) return;
        for (UINT s = 0u; s < numSharedRendered; ++s) {
            if (sharedRendered[s] == r) return;
        }
        if (numSharedRendered < 8u) sharedRendered[numSharedRendered++] = r;
    };

    auto syncCpu = [&](void *ptr, bool invalidateAfter) {
        if (q->Device->PvrCtx && q->Device->PvrBridge.SyncCpu) {
            q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, ptr, invalidateAfter ? 1u : 0u);
        }
    };

    auto flushDirtyUavs = [&]() {
        if (uavDirty && q->Device->PvrCtx && q->Device->PvrBridge.Dispatch) {
            SunxiPvrD12DispatchDesc fd = {};
            fd.flags = SUNXI_D12_DISPATCH_FLAG_FLUSH_DIRTY;
            q->Device->PvrBridge.Dispatch(q->Device->PvrCtx, &fd);
            uavDirty = false;
        }
    };

    auto isPredicatedOut = [&]() -> bool {
        if (!predRes || !predRes->CpuBase || predOffset + sizeof(UINT64) > predRes->AllocBytes) return false;
        flushDirtyUavs();
        syncCpu(predRes->CpuBase, false);
        UINT64 val = 0ULL;
        memcpy(&val, static_cast<const BYTE *>(predRes->CpuBase) + predOffset, sizeof(val));
        return (predOp == D3D12DDI_PREDICATION_OP_EQUAL_ZERO) ? (val == 0ULL) : (val != 0ULL);
    };

    auto flushPendingRtv = [&]() {
        if (!pendingClearRtv) return;
        if (gpuResidentPipeline && q->Device->PvrBridge.Draw &&
            !IsIntegerDxgiFormat(pendingClearRtv->Format) &&
            pendingClearRtv->Type == D3D12DDI_RT_TEXTURE2D &&
            pendingClearRtv->Width && pendingClearRtv->Height) {
            SunxiPvrD12DrawDesc cd = {};
            cd.flags = SUNXI_D12_DRAW_FLAG_CLEAR_ONLY | SUNXI_D12_DRAW_FLAG_CLEAR_RTV0 |
                       SUNXI_D12_DRAW_FLAG_DEFER_READBACK;
            memcpy(cd.clear_color, pendingClearColor, sizeof(cd.clear_color));
            cd.sample_count = pendingClearRtv->SampleCount > 1u ? pendingClearRtv->SampleCount : 1u;
            cd.num_rtvs = 1u;
            const GpuSubresLayout sl = CalcResourceSubresLayout(
                pendingClearRtv, pendingClearRtvSlice * (pendingClearRtv->MipLevels ? pendingClearRtv->MipLevels : 1u) + pendingClearRtvMip);
            auto &rb = cd.rtvs[0];
            rb.cpu_ptr = pendingClearRtv->CpuBase;
            rb.width = sl.Width;
            rb.height = sl.Height;
            rb.row_pitch = sl.RowPitch;
            rb.dxgi_format = static_cast<UINT32>(pendingClearRtv->Format);
            rb.mip_slice = pendingClearRtvMip;
            rb.first_array_slice = pendingClearRtvSlice;
            rb.res_width = pendingClearRtv->Width;
            rb.res_height = pendingClearRtv->Height;
            rb.res_depth_or_array = pendingClearRtv->DepthOrArraySize ? pendingClearRtv->DepthOrArraySize : 1u;
            rb.res_mip_levels = pendingClearRtv->MipLevels ? pendingClearRtv->MipLevels : 1u;
            rb.subres_offset = sl.Offset;
            rb.alloc_bytes = pendingClearRtv->AllocBytes;
            if (q->Device->PvrBridge.Draw(q->Device->PvrCtx, &cd) == 0) {
                trackSharedRendered(pendingClearRtv);
                didBridgeWork = true;
                pendingClearRtv = nullptr;
                return;
            }
        }
        if (pendingClearRtv->SampleCount <= 1u) {
            syncCpu(pendingClearRtv->CpuBase, true);
            CpuClearRtvResource(pendingClearRtv, pendingClearColor,
                                pendingClearRtvMip, pendingClearRtvSlice);
        }
        pendingClearRtv = nullptr;
    };
    for (UINT i = 0u; i < count; ++i) {
        auto *cl = static_cast<GpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
        if (!cl) continue;
        bool rtResident = false;
        bool dsvResident = false;
        for (UINT k = 0u; k < cl->OpCount; ++k) {
            const auto &op = cl->Ops[k];
            ++totalOps;
            if (op.Kind == GpuUmdRecordedOp::OpSetPredication) {
                predRes = op.Src;
                predOffset = op.SrcOffset;
                predOp = op.PredOp;
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpWriteImm) {
                flushDirtyUavs();
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                void *cpuPtr = nullptr;
                UINT64 avail = 0ULL;
                if (ResolveGpuVa(q->Device, op.ImmDstVa, &cpuPtr, &avail) && avail >= sizeof(UINT32)) {
                    syncCpu(cpuPtr, true);
                    memcpy(cpuPtr, &op.ImmVal, sizeof(UINT32));
                }
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpBeginQuery) {
                if (op.QueryType == D3D12DDI_QUERY_TYPE_OCCLUSION ||
                    op.QueryType == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION) {
                    activeOccBeginDraws = executedDraws;
                } else if (op.QueryType == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS) {
                    memset(&activeStatsBegin, 0, sizeof(activeStatsBegin));
                    activeStatsBegin.IAVertices = executedVertices;
                    activeStatsBegin.VSInvocations = executedVertices;
                    activeStatsBegin.CSInvocations = executedDispatches;
                }
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpEndQuery && op.QueryHeap && op.QueryStart < op.QueryHeap->Count) {
                flushDirtyUavs();
                flushPendingRtv();
                if (op.QueryType == D3D12DDI_QUERY_TYPE_TIMESTAMP && op.QueryHeap->Values) {
                    LARGE_INTEGER qpc = {};
                    QueryPerformanceCounter(&qpc);
                    op.QueryHeap->Values[op.QueryStart] = static_cast<UINT64>(qpc.QuadPart);
                } else if ((op.QueryType == D3D12DDI_QUERY_TYPE_OCCLUSION ||
                            op.QueryType == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION) && op.QueryHeap->Values) {
                    const UINT64 delta = executedDraws - activeOccBeginDraws;
                    op.QueryHeap->Values[op.QueryStart] =
                        (op.QueryType == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION) ? (delta ? 1ULL : 0ULL) : delta;
                } else if (op.QueryType == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS && op.QueryHeap->PipeStats) {
                    auto &st = op.QueryHeap->PipeStats[op.QueryStart];
                    memset(&st, 0, sizeof(st));
                    st.IAVertices = executedVertices - activeStatsBegin.IAVertices;
                    st.IAPrimitives = st.IAVertices / 3ULL;
                    st.VSInvocations = executedVertices - activeStatsBegin.VSInvocations;
                    st.CInvocations = st.IAPrimitives;
                    st.CPrimitives = st.IAPrimitives;
                    st.CSInvocations = executedDispatches - activeStatsBegin.CSInvocations;
                }
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpResolveQuery && op.QueryHeap && op.Dst && op.Dst->CpuBase) {
                flushPendingRtv();
                syncCpu(op.Dst->CpuBase, true);
                if (op.QueryStart < op.QueryHeap->Count) {
                    const UINT avail = op.QueryHeap->Count - op.QueryStart;
                    const UINT nCopy = (op.QueryCount < avail) ? op.QueryCount : avail;
                    if (op.QueryType == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS && op.QueryHeap->PipeStats) {
                        const UINT64 bytes = static_cast<UINT64>(nCopy) * sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS);
                        if (op.DstOffset + bytes <= op.Dst->AllocBytes) {
                            memcpy(static_cast<BYTE *>(op.Dst->CpuBase) + op.DstOffset,
                                   &op.QueryHeap->PipeStats[op.QueryStart], static_cast<SIZE_T>(bytes));
                        }
                    } else if (op.QueryHeap->Values) {
                        const UINT64 bytes = static_cast<UINT64>(nCopy) * sizeof(UINT64);
                        if (op.DstOffset + bytes <= op.Dst->AllocBytes) {
                            memcpy(static_cast<BYTE *>(op.Dst->CpuBase) + op.DstOffset,
                                   &op.QueryHeap->Values[op.QueryStart], static_cast<SIZE_T>(bytes));
                        }
                    }
                }
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpEnhancedBarrier) {
                flushDirtyUavs();
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                continue;
            }
            if (isPredicatedOut()) {
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpExecuteIndirect && op.CmdSig && op.Src && op.Src->CpuBase) {
                const auto *sig = op.CmdSig;
                /* Pure GPU-side Indirect Dispatch fast path: when a single DISPATCH
                 * command has no CountBuffer, pass the GPU-resident argument BO directly
                 * to PowerVR CDM (pipe_grid_info::indirect) with zero CPU stall/readback! */
                if (sig->NumArgs == 1u &&
                    sig->Args[0].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH &&
                    op.MaxIndirectCount == 1u && !op.CountBuf &&
                    op.SrcOffset + sizeof(D3D12DDI_DISPATCH_ARGUMENTS) <= op.Src->AllocBytes) {
                    flushPendingRtv();
                    pendingClearDsv = nullptr;
                    rtResident = dsvResident = false;
                    const bool chainNext = (k + 1u < cl->OpCount) &&
                                           (cl->Ops[k + 1u].Kind == GpuUmdRecordedOp::OpDispatch ||
                                            cl->Ops[k + 1u].Kind == GpuUmdRecordedOp::OpExecuteIndirect);
                    const UINT32 dFlags = SUNXI_D12_DISPATCH_FLAG_INDIRECT |
                                          (chainNext ? SUNXI_D12_DISPATCH_FLAG_DEFER_READBACK : 0u);
                    ExecuteDispatchOp(q->Device, op, dFlags,
                                      op.Src->CpuBase, op.Src->AllocBytes,
                                      static_cast<UINT32>(op.SrcOffset));
                    uavDirty = chainNext;
                    didBridgeWork = true;
                    ++executedDispatches;
                    continue;
                }
                flushDirtyUavs();
                syncCpu(op.Src->CpuBase, false);
                UINT cmdCount = op.MaxIndirectCount;
                if (op.CountBuf && op.CountBuf->CpuBase && op.CountOffset + sizeof(UINT32) <= op.CountBuf->AllocBytes) {
                    syncCpu(op.CountBuf->CpuBase, false);
                    UINT32 gpuCnt = 0u;
                    memcpy(&gpuCnt, static_cast<const BYTE *>(op.CountBuf->CpuBase) + op.CountOffset, sizeof(gpuCnt));
                    if (gpuCnt < cmdCount) cmdCount = gpuCnt;
                }
                bool sigHasDraw = false;
                for (UINT a = 0u; a < sig->NumArgs; ++a) {
                    if (sig->Args[a].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW ||
                        sig->Args[a].Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) {
                        sigHasDraw = true;
                        break;
                    }
                }
                if (!sigHasDraw || cmdCount == 0u) {
                    flushPendingRtv();
                    pendingClearDsv = nullptr;
                    rtResident = dsvResident = false;
                }
                const UINT stride = sig->ByteStride ? sig->ByteStride : 16u;
                bool indRtResident = rtResident;
                bool indDsvResident = dsvResident;
                for (UINT ci = 0u; ci < cmdCount; ++ci) {
                    const UINT64 recOff = op.SrcOffset + static_cast<UINT64>(ci) * stride;
                    if (recOff >= op.Src->AllocBytes) break;
                    const BYTE *rec = static_cast<const BYTE *>(op.Src->CpuBase) + recOff;
                    const UINT64 recAvail = op.Src->AllocBytes - recOff;
                    const bool hasNextCmd = (ci + 1u < cmdCount) &&
                                            (op.SrcOffset + static_cast<UINT64>(ci + 1u) * stride < op.Src->AllocBytes);
                    UINT64 pos = 0ULL;
                    GpuUmdRecordedOp sub = op;
                    for (UINT ai = 0u; ai < sig->NumArgs; ++ai) {
                        const auto &ad = sig->Args[ai];
                        switch (ad.Type) {
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                            if (pos + sizeof(D3D12DDI_VERTEX_BUFFER_VIEW) <= recAvail) {
                                D3D12DDI_VERTEX_BUFFER_VIEW vbv = {};
                                memcpy(&vbv, rec + pos, sizeof(vbv));
                                if (ad.VertexBuffer.Slot < SUNXI_D12_MAX_VBS) {
                                    sub.Vbs[ad.VertexBuffer.Slot] = vbv;
                                    if (ad.VertexBuffer.Slot + 1u > sub.NumVbs) sub.NumVbs = ad.VertexBuffer.Slot + 1u;
                                }
                            }
                            pos += sizeof(D3D12DDI_VERTEX_BUFFER_VIEW);
                            break;
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                            if (pos + sizeof(D3D12DDI_INDEX_BUFFER_VIEW) <= recAvail) {
                                memcpy(&sub.Ib, rec + pos, sizeof(sub.Ib));
                                sub.HasIb = (sub.Ib.BufferLocation != 0ULL && sub.Ib.SizeInBytes > 0u);
                            }
                            pos += sizeof(D3D12DDI_INDEX_BUFFER_VIEW);
                            break;
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
                            const UINT64 cb = static_cast<UINT64>(ad.Constant.Num32BitValuesToSet) * 4ULL;
                            if (pos + cb <= recAvail && ad.Constant.RootParameterIndex < kMaxRootParams) {
                                auto &ra = sub.RootArgs[ad.Constant.RootParameterIndex];
                                ra.Kind = GpuUmdRootArgState::ArgConstants;
                                for (UINT c = 0u; c < ad.Constant.Num32BitValuesToSet; ++c) {
                                    const UINT dstIdx = ad.Constant.DestOffsetIn32BitValues + c;
                                    if (dstIdx < kMaxRootConstDwords) {
                                        memcpy(&ra.Consts[dstIdx], rec + pos + c * 4ULL, 4u);
                                        if (dstIdx + 1u > ra.NumConsts) ra.NumConsts = dstIdx + 1u;
                                    }
                                }
                            }
                            pos += cb;
                            break;
                        }
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
                            const UINT rp = (ad.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW)
                                                ? ad.ConstantBufferView.RootParameterIndex
                                                : (ad.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW)
                                                      ? ad.ShaderResourceView.RootParameterIndex
                                                      : ad.UnorderedAccessView.RootParameterIndex;
                            if (pos + sizeof(UINT64) <= recAvail && rp < kMaxRootParams) {
                                auto &ra = sub.RootArgs[rp];
                                ra.Kind = GpuUmdRootArgState::ArgGpuVa;
                                memcpy(&ra.PtrOrVa, rec + pos, sizeof(UINT64));
                            }
                            pos += sizeof(UINT64);
                            break;
                        }
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW:
                            if (pos + sizeof(D3D12DDI_DRAW_ARGUMENTS) <= recAvail) {
                                D3D12DDI_DRAW_ARGUMENTS da = {};
                                memcpy(&da, rec + pos, sizeof(da));
                                if (da.VertexCountPerInstance && da.InstanceCount) {
                                    sub.Kind = GpuUmdRecordedOp::OpDraw;
                                    sub.Indexed = false;
                                    sub.Count = da.VertexCountPerInstance;
                                    sub.InstanceCount = da.InstanceCount;
                                    sub.Start = da.StartVertexLocation;
                                    sub.BaseVertex = 0;
                                    sub.StartInstance = da.StartInstanceLocation;
                                    UINT32 dFlags = 0u;
                                    FLOAT fCol[4] = {};
                                    FLOAT fDep = 1.0f;
                                    UINT32 fStn = 0u;
                                    if (pendingClearRtv) {
                                        if (sub.NumRtvs > 0u && sub.Rtvs[0] == pendingClearRtv) {
                                            dFlags |= SUNXI_D12_DRAW_FLAG_CLEAR_RTV0;
                                            memcpy(fCol, pendingClearColor, sizeof(fCol));
                                            pendingClearRtv = nullptr;
                                        } else {
                                            flushPendingRtv();
                                        }
                                    }
                                    if (pendingClearDsv) {
                                        if (sub.Dsv == pendingClearDsv) {
                                            dFlags |= SUNXI_D12_DRAW_FLAG_CLEAR_DSV;
                                            fDep = pendingClearDepth;
                                            fStn = pendingClearStencil;
                                        }
                                        pendingClearDsv = nullptr;
                                    }
                                    if (indRtResident) dFlags |= SUNXI_D12_DRAW_FLAG_RT_RESIDENT;
                                    if (indDsvResident && sub.Dsv) dFlags |= SUNXI_D12_DRAW_FLAG_DSV_RESIDENT;
                                    if (hasNextCmd || gpuResidentPipeline) dFlags |= SUNXI_D12_DRAW_FLAG_DEFER_READBACK;
                                    ExecuteDrawOp(q->Device, sub, dFlags,
                                                  (dFlags & SUNXI_D12_DRAW_FLAG_CLEAR_RTV0) ? fCol : nullptr,
                                                  fDep, fStn);
                                    for (UINT ri = 0u; ri < sub.NumRtvs && ri < SUNXI_D12_MAX_RTVS; ++ri)
                                        trackSharedRendered(sub.Rtvs[ri]);
                                    didBridgeWork = true;
                                    ++executedDraws;
                                    executedVertices += static_cast<UINT64>(sub.Count) * sub.InstanceCount;
                                    indRtResident = hasNextCmd;
                                    indDsvResident = hasNextCmd && (sub.Dsv != nullptr);
                                }
                            }
                            pos += sizeof(D3D12DDI_DRAW_ARGUMENTS);
                            break;
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                            if (pos + sizeof(D3D12DDI_DRAW_INDEXED_ARGUMENTS) <= recAvail) {
                                D3D12DDI_DRAW_INDEXED_ARGUMENTS dia = {};
                                memcpy(&dia, rec + pos, sizeof(dia));
                                if (dia.IndexCountPerInstance && dia.InstanceCount) {
                                    sub.Kind = GpuUmdRecordedOp::OpDraw;
                                    sub.Indexed = true;
                                    sub.Count = dia.IndexCountPerInstance;
                                    sub.InstanceCount = dia.InstanceCount;
                                    sub.Start = dia.StartIndexLocation;
                                    sub.BaseVertex = dia.BaseVertexLocation;
                                    sub.StartInstance = dia.StartInstanceLocation;
                                    UINT32 dFlags = 0u;
                                    FLOAT fCol[4] = {};
                                    FLOAT fDep = 1.0f;
                                    UINT32 fStn = 0u;
                                    if (pendingClearRtv) {
                                        if (sub.NumRtvs > 0u && sub.Rtvs[0] == pendingClearRtv) {
                                            dFlags |= SUNXI_D12_DRAW_FLAG_CLEAR_RTV0;
                                            memcpy(fCol, pendingClearColor, sizeof(fCol));
                                            pendingClearRtv = nullptr;
                                        } else {
                                            flushPendingRtv();
                                        }
                                    }
                                    if (pendingClearDsv) {
                                        if (sub.Dsv == pendingClearDsv) {
                                            dFlags |= SUNXI_D12_DRAW_FLAG_CLEAR_DSV;
                                            fDep = pendingClearDepth;
                                            fStn = pendingClearStencil;
                                        }
                                        pendingClearDsv = nullptr;
                                    }
                                    if (indRtResident) dFlags |= SUNXI_D12_DRAW_FLAG_RT_RESIDENT;
                                    if (indDsvResident && sub.Dsv) dFlags |= SUNXI_D12_DRAW_FLAG_DSV_RESIDENT;
                                    if (hasNextCmd || gpuResidentPipeline) dFlags |= SUNXI_D12_DRAW_FLAG_DEFER_READBACK;
                                    ExecuteDrawOp(q->Device, sub, dFlags,
                                                  (dFlags & SUNXI_D12_DRAW_FLAG_CLEAR_RTV0) ? fCol : nullptr,
                                                  fDep, fStn);
                                    for (UINT ri = 0u; ri < sub.NumRtvs && ri < SUNXI_D12_MAX_RTVS; ++ri)
                                        trackSharedRendered(sub.Rtvs[ri]);
                                    didBridgeWork = true;
                                    ++executedDraws;
                                    executedVertices += static_cast<UINT64>(sub.Count) * sub.InstanceCount;
                                    indRtResident = hasNextCmd;
                                    indDsvResident = hasNextCmd && (sub.Dsv != nullptr);
                                }
                            }
                            pos += sizeof(D3D12DDI_DRAW_INDEXED_ARGUMENTS);
                            break;
                        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                            if (pos + sizeof(D3D12DDI_DISPATCH_ARGUMENTS) <= recAvail) {
                                D3D12DDI_DISPATCH_ARGUMENTS dpa = {};
                                memcpy(&dpa, rec + pos, sizeof(dpa));
                                if (dpa.ThreadGroupCountX && dpa.ThreadGroupCountY && dpa.ThreadGroupCountZ) {
                                    sub.Kind = GpuUmdRecordedOp::OpDispatch;
                                    sub.Gx = dpa.ThreadGroupCountX;
                                    sub.Gy = dpa.ThreadGroupCountY;
                                    sub.Gz = dpa.ThreadGroupCountZ;
                                    const UINT32 dFlags = hasNextCmd ? SUNXI_D12_DISPATCH_FLAG_DEFER_READBACK : 0u;
                                    ExecuteDispatchOp(q->Device, sub, dFlags);
                                    uavDirty = hasNextCmd;
                                    didBridgeWork = true;
                                    ++executedDispatches;
                                }
                            }
                            pos += sizeof(D3D12DDI_DISPATCH_ARGUMENTS);
                            break;
                        default:
                            break;
                        }
                    }
                }
                rtResident = false;
                dsvResident = false;
                continue;
            }
            if (op.Kind == GpuUmdRecordedOp::OpCopyBuffer && op.Dst && op.Src &&
                op.Dst->CpuBase && op.Src->CpuBase && op.SizeBytes) {
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                bool gpuCopied = false;
                if (gpuResidentPipeline && q->Device->PvrBridge.CopyBuf &&
                    op.Src->Type == D3D12DDI_RT_BUFFER && op.Dst->Type == D3D12DDI_RT_BUFFER &&
                    (op.Src->IsDefaultHeap || op.Dst->IsDefaultHeap)) {
                    SunxiPvrD12CopyBufDesc cb = {};
                    cb.dst_cpu_ptr = op.Dst->CpuBase;
                    cb.dst_offset = op.DstOffset;
                    cb.dst_total_bytes = op.Dst->LogicalBytes ? op.Dst->LogicalBytes : op.Dst->AllocBytes;
                    cb.src_cpu_ptr = op.Src->CpuBase;
                    cb.src_offset = op.SrcOffset;
                    cb.src_total_bytes = op.Src->LogicalBytes ? op.Src->LogicalBytes : op.Src->AllocBytes;
                    cb.copy_bytes = op.SizeBytes;
                    if (op.Src->IsDefaultHeap) cb.flags |= SUNXI_D12_COPYBUF_SRC_DEFAULT;
                    if (op.Dst->IsDefaultHeap) cb.flags |= SUNXI_D12_COPYBUF_DST_DEFAULT;
                    if (op.Src->IsUploadHeap)  cb.flags |= SUNXI_D12_COPYBUF_SRC_UPLOAD;
                    if (op.Dst->IsReadbackHeap) cb.flags |= SUNXI_D12_COPYBUF_DST_READBACK;
                    if (q->Device->PvrBridge.CopyBuf(q->Device->PvrCtx, &cb) == 0) {
                        gpuCopied = true;
                        didBridgeWork = true;
                        if (op.Dst->IsDefaultHeap && op.Src->IsDefaultHeap) uavDirty = true;
                    }
                }
                if (!gpuCopied) {
                    flushDirtyUavs();
                    syncCpu(op.Src->CpuBase, false);
                    syncCpu(op.Dst->CpuBase, true);
                    if (op.DstOffset + op.SizeBytes <= op.Dst->AllocBytes &&
                        op.SrcOffset + op.SizeBytes <= op.Src->AllocBytes) {
                        memmove(static_cast<BYTE *>(op.Dst->CpuBase) + op.DstOffset,
                                static_cast<const BYTE *>(op.Src->CpuBase) + op.SrcOffset,
                                static_cast<SIZE_T>(op.SizeBytes));
                    }
                }
            } else if (op.Kind == GpuUmdRecordedOp::OpClearRtv && op.Dst && op.Dst->CpuBase) {
                if (pendingClearRtv && (pendingClearRtv != op.Dst ||
                    pendingClearRtvMip != op.ClearMipSlice || pendingClearRtvSlice != op.ClearArraySlice)) {
                    flushPendingRtv();
                }
                pendingClearRtv = op.Dst;
                pendingClearRtvMip = op.ClearMipSlice;
                pendingClearRtvSlice = op.ClearArraySlice;
                for (int c = 0; c < 4; ++c) pendingClearColor[c] = op.Color[c];
                rtResident = false;
            } else if (op.Kind == GpuUmdRecordedOp::OpClearDsv && op.Dst && op.Dst->CpuBase) {
                pendingClearDsv = op.Dst;
                pendingClearDsvMip = op.ClearMipSlice;
                pendingClearDsvSlice = op.ClearArraySlice;
                pendingClearDepth = op.ClearDepth;
                pendingClearStencil = op.ClearStencil;
                dsvResident = false;
            } else if ((op.Kind == GpuUmdRecordedOp::OpClearUavUint ||
                        op.Kind == GpuUmdRecordedOp::OpClearUavFloat) &&
                       op.Dst && op.Dst->CpuBase) {
                flushDirtyUavs();
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                syncCpu(op.Dst->CpuBase, true);
                CpuClearUavResource(op);
            } else if (op.Kind == GpuUmdRecordedOp::OpResolveMsaa && op.Dst && op.Src &&
                       op.Dst->CpuBase && op.Src->CpuBase && q->Device->PvrCtx && q->Device->PvrBridge.Draw) {
                flushDirtyUavs();
                SunxiPvrD12DrawDesc rdesc = {};
                rdesc.flags = SUNXI_D12_DRAW_FLAG_RESOLVE_MS |
                              (gpuResidentPipeline ? SUNXI_D12_DRAW_FLAG_DEFER_READBACK : 0u);
                if (pendingClearRtv == op.Src) {
                    rdesc.flags |= SUNXI_D12_DRAW_FLAG_CLEAR_RTV0;
                    memcpy(rdesc.clear_color, pendingClearColor, sizeof(rdesc.clear_color));
                    pendingClearRtv = nullptr;
                } else {
                    flushPendingRtv();
                }
                if (rtResident) rdesc.flags |= SUNXI_D12_DRAW_FLAG_RT_RESIDENT;
                rdesc.sample_count = op.Src->SampleCount > 1u ? op.Src->SampleCount : 1u;
                rdesc.num_rtvs = 1u;
                rdesc.rtvs[0].cpu_ptr = op.Src->CpuBase;
                rdesc.rtvs[0].width = op.Src->Width;
                rdesc.rtvs[0].height = op.Src->Height;
                rdesc.rtvs[0].row_pitch = op.Src->RowPitch;
                DXGI_FORMAT sFmt = (op.ClearFmt != DXGI_FORMAT_UNKNOWN) ? op.ClearFmt : op.Src->Format;
                DXGI_FORMAT dFmt = (op.ClearFmt != DXGI_FORMAT_UNKNOWN) ? op.ClearFmt : op.Dst->Format;
                rdesc.rtvs[0].dxgi_format = static_cast<UINT32>(sFmt);
                rdesc.resolve_dst_cpu_ptr = op.Dst->CpuBase;
                rdesc.resolve_dst_width = op.Dst->Width;
                rdesc.resolve_dst_height = op.Dst->Height;
                rdesc.resolve_dst_row_pitch = op.Dst->RowPitch;
                rdesc.resolve_dst_dxgi_format = static_cast<UINT32>(dFmt);
                rdesc.resolve_src_x = op.SrcX;
                rdesc.resolve_src_y = op.SrcY;
                rdesc.resolve_dst_x = op.DstX;
                rdesc.resolve_dst_y = op.DstY;
                rdesc.resolve_w = op.Width;
                rdesc.resolve_h = op.Height;
                int rc = q->Device->PvrBridge.Draw(q->Device->PvrCtx, &rdesc);
                TraceFmt(L"sunxi_gpu_d3d12: OpResolveMsaa %ux (%u,%u)->(%u,%u) %ux%u -> rc=%d",
                         rdesc.sample_count, op.SrcX, op.SrcY, op.DstX, op.DstY, op.Width, op.Height, rc);
                trackSharedRendered(op.Dst);
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                didBridgeWork = true;
            } else if (op.Kind == GpuUmdRecordedOp::OpDiscardRes && op.Dst) {
                if (pendingClearRtv == op.Dst) pendingClearRtv = nullptr;
                if (pendingClearDsv == op.Dst) pendingClearDsv = nullptr;
                if (q->Device->PvrCtx && q->Device->PvrBridge.InvalidateTex && op.Dst->CpuBase) {
                    q->Device->PvrBridge.InvalidateTex(q->Device->PvrCtx, op.Dst->CpuBase);
                }
            } else if (op.Kind == GpuUmdRecordedOp::OpCopyTiles && op.Dst && op.Src &&
                       op.Dst->CpuBase && op.Src->CpuBase) {
                flushDirtyUavs();
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                ExecuteCopyTilesOp(q->Device, op);
            } else if (op.Kind == GpuUmdRecordedOp::OpCopyTex2D && op.Dst && op.Src &&
                       op.Dst->CpuBase && op.Src->CpuBase && op.Width && op.Height) {
                flushDirtyUavs();
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                ExecuteCopyTex2DOp(q->Device, op, didBridgeWork);
                trackSharedRendered(op.Dst);
            } else if (op.Kind == GpuUmdRecordedOp::OpDispatch) {
                flushPendingRtv();
                pendingClearDsv = nullptr;
                rtResident = dsvResident = false;
                const bool deferNext = (k + 1u < cl->OpCount &&
                                        cl->Ops[k + 1u].Kind == GpuUmdRecordedOp::OpDispatch);
                ExecuteDispatchOp(q->Device, op,
                                  deferNext ? SUNXI_D12_DISPATCH_FLAG_DEFER_READBACK : 0u);
                uavDirty = deferNext;
                didBridgeWork = true;
                ++executedDispatches;
            } else if (op.Kind == GpuUmdRecordedOp::OpDraw) {
                flushDirtyUavs();
                UINT32 drawFlags = 0u;
                FLOAT fusedColor[4] = {};
                FLOAT fusedDepth = 1.0f;
                UINT32 fusedStencil = 0u;
                if (pendingClearRtv) {
                    if (op.NumRtvs > 0u && op.Rtvs[0] == pendingClearRtv &&
                        op.RtvMipSlices[0] == pendingClearRtvMip &&
                        op.RtvArraySlices[0] == pendingClearRtvSlice) {
                        drawFlags |= SUNXI_D12_DRAW_FLAG_CLEAR_RTV0;
                        memcpy(fusedColor, pendingClearColor, sizeof(fusedColor));
                        pendingClearRtv = nullptr;
                    } else {
                        flushPendingRtv();
                    }
                }
                if (pendingClearDsv) {
                    if (op.Dsv == pendingClearDsv &&
                        op.DsvMipSlice == pendingClearDsvMip &&
                        op.DsvArraySlice == pendingClearDsvSlice) {
                        drawFlags |= SUNXI_D12_DRAW_FLAG_CLEAR_DSV;
                        fusedDepth = pendingClearDepth;
                        fusedStencil = pendingClearStencil;
                    }
                    pendingClearDsv = nullptr;
                }
                if (rtResident) drawFlags |= SUNXI_D12_DRAW_FLAG_RT_RESIDENT;
                if (dsvResident && op.Dsv) drawFlags |= SUNXI_D12_DRAW_FLAG_DSV_RESIDENT;

                const bool isMsaaDraw = (op.NumRtvs > 0u && op.Rtvs[0] && op.Rtvs[0]->SampleCount > 1u);
                const bool batchNext = isMsaaDraw ||
                                       (k + 1u < cl->OpCount &&
                                        cl->Ops[k + 1u].Kind == GpuUmdRecordedOp::OpDraw &&
                                        DrawTargetsMatch(op, cl->Ops[k + 1u]));
                if (batchNext || gpuResidentPipeline) {
                    drawFlags |= SUNXI_D12_DRAW_FLAG_DEFER_READBACK;
                }
                ExecuteDrawOp(q->Device, op, drawFlags,
                              (drawFlags & SUNXI_D12_DRAW_FLAG_CLEAR_RTV0) ? fusedColor : nullptr,
                              fusedDepth, fusedStencil);
                for (UINT ri = 0u; ri < op.NumRtvs && ri < SUNXI_D12_MAX_RTVS; ++ri) {
                    trackSharedRendered(op.Rtvs[ri]);
                }
                didBridgeWork = true;
                ++executedDraws;
                executedVertices += static_cast<UINT64>(op.Count) * op.InstanceCount;
                rtResident = batchNext;
                dsvResident = batchNext && (op.Dsv != nullptr);
            } else if (op.Kind == GpuUmdRecordedOp::OpVideoEncode) {
                flushDirtyUavs();
                flushPendingRtv();
                ExecuteVideoEncodeOp(op);
            } else if (op.Kind == GpuUmdRecordedOp::OpVideoResolveEncMeta) {
                ExecuteVideoResolveEncMetaOp(op);
            } else if (op.Kind == GpuUmdRecordedOp::OpVideoDecode) {
                flushDirtyUavs();
                flushPendingRtv();
                ExecuteVideoDecodeOp(q->Device, op);
            }
        }
    }
    flushDirtyUavs();
    flushPendingRtv();

    /* Flush cross-process shared (non-presentable) textures to GPU memory before fence signal
     * so other D3D12/D3D11 processes opening the shared handle see completed pixels zero-copy. */
    if (numSharedRendered > 0u && q->Device->PvrCtx && q->Device->PvrBridge.Present) {
        for (UINT s = 0u; s < numSharedRendered; ++s) {
            GpuUmdResource *sr = sharedRendered[s];
            uint64_t dummySeq = 0ULL;
            q->Device->PvrBridge.Present(
                q->Device->PvrCtx, sr->CpuBase, sr->ShareToken,
                sr->Width, sr->Height, sr->RowPitch, static_cast<UINT32>(sr->Format),
                1u /* force_wait */, &dummySeq);
        }
    }
    } /* release Device->ExecLock before WDDM VidSch virtual marker submission */

    /* Submit a WDDM virtual marker when no PowerVR bridge work ran OR on dedicated
     * non-3D/Compute nodes (Copy=2, VideoDecode=3, VideoProcess=4, VideoEncode=5)
     * so WDDM VidSch & Task Manager accurately reflect per-engine node activity (#77). */
    if (!didBridgeWork || q->NodeOrdinal >= 2u) {
        HRESULT hr = SubmitVirtualMarker(q, totalOps);
        if (FAILED(hr)) {
            TraceFmt(L"sunxi_gpu_d3d12: SubmitVirtualMarker failed 0x%08lx", hr);
            q->Failed = true;
            q->Device->UMCallbacks.pfnSetErrorCb(q->Device->hRTDevice, hr);
        }
    }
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

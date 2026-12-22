/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_queue_exec.cpp - Command queue execution helpers: root binding gathering,
 * PowerVR bridge dispatch/draw submission, and CPU RTV/UAV clear fallbacks.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static UINT8 FloatToU8(FLOAT f)
{
    if (f <= 0.0f) return 0u;
    if (f >= 1.0f) return 255u;
    return static_cast<UINT8>(f * 255.0f + 0.5f);
}

static void GatherRootBindings(
    GpuUmdDevice *dev,
    const GpuUmdRootSig *rs,
    const GpuUmdRootArgState *args,
    SunxiPvrD12BufBinding *cbvs, UINT32 &numCbvs,
    SunxiPvrD12BufBinding *srvs, UINT32 &numSrvs,
    SunxiPvrD12BufBinding *uavs, UINT32 &numUavs,
    SunxiPvrD12TexBinding *texSrvs, UINT32 &numTexSrvs,
    SunxiPvrD12SamplerBinding *samplers, UINT32 &numSamplers,
    SunxiPvrD12TexBinding *texUavs, UINT32 &numTexUavs)
{
    numCbvs = numSrvs = numUavs = numTexSrvs = numSamplers = numTexUavs = 0u;
    if (!dev || !rs || !args) return;

    if (samplers && rs->NumStaticSamplers > 0u) {
        for (UINT s = 0u; s < rs->NumStaticSamplers && numSamplers < SUNXI_D12_MAX_TEX_SRVS; ++s) {
            samplers[numSamplers++] = rs->StaticSamplers[s];
        }
    }

    auto pushBuf = [](SunxiPvrD12BufBinding *arr, UINT32 &cnt, UINT32 maxCnt,
                      UINT32 slot, DXGI_FORMAT fmt, UINT32 isTyped, void *cpu, UINT64 sz,
                      UINT32 bufFlags = 0u) {
        if (!arr || !cpu || !sz || cnt >= maxCnt) return;
        arr[cnt].slot = slot;
        arr[cnt].dxgi_format = static_cast<UINT32>(fmt);
        arr[cnt].is_typed = isTyped;
        arr[cnt].flags = bufFlags;
        arr[cnt].cpu_ptr = cpu;
        arr[cnt].size_bytes = sz;
        ++cnt;
    };

    for (UINT i = 0u; i < rs->NumParams && i < kMaxRootParams; ++i) {
        const auto &p = rs->Params[i];
        const auto &a = args[i];
        if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            UINT nDw = (p.Num32BitValues > a.NumConsts) ? p.Num32BitValues : a.NumConsts;
            if (!nDw) nDw = 1u;
            if (nDw > kMaxRootConstDwords) nDw = kMaxRootConstDwords;
            UINT64 sz = ((static_cast<UINT64>(nDw) * 4ULL) + 15ULL) & ~15ULL;
            if (sz > kMaxRootConstDwords * 4ULL) sz = kMaxRootConstDwords * 4ULL;
            pushBuf(cbvs, numCbvs, SUNXI_D12_MAX_CBVS, p.ShaderReg, DXGI_FORMAT_UNKNOWN, 0u,
                    const_cast<UINT32 *>(a.Consts), sz);
        } else if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_CBV && a.Kind == GpuUmdRootArgState::ArgGpuVa) {
            void *cpu = nullptr; UINT64 avail = 0ULL;
            if (ResolveGpuVa(dev, a.PtrOrVa, &cpu, &avail)) {
                if (avail > 65536ULL) avail = 65536ULL;
                pushBuf(cbvs, numCbvs, SUNXI_D12_MAX_CBVS, p.ShaderReg, DXGI_FORMAT_UNKNOWN, 0u, cpu, avail);
            }
        } else if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_SRV && a.Kind == GpuUmdRootArgState::ArgGpuVa) {
            void *cpu = nullptr; UINT64 avail = 0ULL;
            if (ResolveGpuVa(dev, a.PtrOrVa, &cpu, &avail)) {
                pushBuf(srvs, numSrvs, SUNXI_D12_MAX_SRVS, p.ShaderReg, DXGI_FORMAT_UNKNOWN, 0u, cpu, avail);
            }
        } else if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_UAV && a.Kind == GpuUmdRootArgState::ArgGpuVa) {
            void *cpu = nullptr; UINT64 avail = 0ULL;
            if (ResolveGpuVa(dev, a.PtrOrVa, &cpu, &avail)) {
                pushBuf(uavs, numUavs, SUNXI_D12_MAX_UAVS, p.ShaderReg, DXGI_FORMAT_UNKNOWN, 0u, cpu, avail);
            }
        } else if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                   a.Kind == GpuUmdRootArgState::ArgTable && a.PtrOrVa) {
            for (UINT r = 0u; r < p.NumRanges && r < kMaxRootRanges; ++r) {
                const auto &rng = p.Ranges[r];
                UINT nd = (rng.NumDescriptors == 0xFFFFFFFFu)
                    ? LookupHeapRemaining(dev, a.PtrOrVa, rng.TableOffset) : rng.NumDescriptors;
                if (nd > 16u) nd = 16u;
                for (UINT j = 0u; j < nd; ++j) {
                    const auto *d = reinterpret_cast<const GpuUmdDescriptor *>(
                        static_cast<uintptr_t>(a.PtrOrVa) + static_cast<SIZE_T>(rng.TableOffset + j) * kDescriptorSizeBytes);
                    const UINT32 slot = rng.BaseReg + j;
                    if (rng.RangeType == D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV && d->Kind == DescCbv) {
                        void *cpu = nullptr; UINT64 avail = 0ULL;
                        if (ResolveGpuVa(dev, d->GpuVa, &cpu, &avail)) {
                            UINT64 sz = (d->ByteSize && d->ByteSize <= avail) ? d->ByteSize : avail;
                            pushBuf(cbvs, numCbvs, SUNXI_D12_MAX_CBVS, slot, DXGI_FORMAT_UNKNOWN, 0u, cpu, sz);
                        }
                    } else if (rng.RangeType == D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV &&
                               d->Kind == DescSrv && d->Res && d->Res->CpuBase) {
                        if (d->Dim == D3D12DDI_RD_BUFFER) {
                            UINT64 sz = d->ByteSize ? d->ByteSize : d->Res->LogicalBytes;
                            if (d->ByteOffset + sz <= d->Res->AllocBytes) {
                                pushBuf(srvs, numSrvs, SUNXI_D12_MAX_SRVS, slot, d->Format, d->Flags & 1u,
                                        static_cast<BYTE *>(d->Res->CpuBase) + d->ByteOffset, sz);
                            }
                        } else if ((d->Dim == D3D12DDI_RD_TEXTURE1D || d->Dim == D3D12DDI_RD_TEXTURE2D ||
                                    d->Dim == D3D12DDI_RD_TEXTURECUBE || d->Dim == D3D12DDI_RD_TEXTURE3D) &&
                                   texSrvs && numTexSrvs < SUNXI_D12_MAX_TEX_SRVS) {
                            if (d->Res->ShareImportPending && d->Res->ShareToken &&
                                dev->PvrCtx && dev->PvrBridge.ShareImport) {
                                if (dev->PvrBridge.ShareImport(
                                        dev->PvrCtx, d->Res->CpuBase, d->Res->ShareToken,
                                        d->Res->Width, d->Res->Height, d->Res->SharePitch,
                                        d->Res->RowPitch, static_cast<UINT32>(d->Res->Format)) == 0) {
                                    d->Res->ShareImportPending = false;
                                }
                            }
                            auto &tb = texSrvs[numTexSrvs++];
                            memset(&tb, 0, sizeof(tb));
                            tb.slot = slot;
                            tb.dxgi_format = static_cast<UINT32>(d->Format != DXGI_FORMAT_UNKNOWN ? d->Format : d->Res->Format);
                            tb.width = d->Res->Width;
                            tb.height = (d->Dim == D3D12DDI_RD_TEXTURE1D || d->Res->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : d->Res->Height;
                            tb.row_pitch = d->Res->RowPitch;
                            tb.cpu_ptr = d->Res->CpuBase;
                            tb.depth_or_array = d->Res->DepthOrArraySize ? d->Res->DepthOrArraySize : 1u;
                            tb.mip_levels = d->Res->MipLevels ? d->Res->MipLevels : 1u;
                            tb.res_is_3d = (d->Res->Type == D3D12DDI_RT_TEXTURE3D) ? 1u : 0u;
                            tb.most_detailed_mip = d->MostDetailedMip;
                            tb.view_mip_levels = (d->MipLevels == 0u || d->MipLevels == 0xFFFFu) ? 0xFFFFFFFFu : d->MipLevels;
                            tb.first_array_slice = d->FirstArraySlice;
                            tb.view_array_size = (d->ArraySize == 0u || d->ArraySize == 0xFFFFu) ? 0xFFFFFFFFu : d->ArraySize;
                            tb.min_lod_clamp = d->MinLodClamp;
                            tb.alloc_bytes = d->Res->AllocBytes;
                            if (d->Dim == D3D12DDI_RD_TEXTURE3D || tb.res_is_3d) {
                                tb.dim = SUNXI_D12_TEX_DIM_3D;
                            } else if (d->Dim == D3D12DDI_RD_TEXTURE1D || d->Res->Type == D3D12DDI_RT_TEXTURE1D) {
                                const bool isArr1d = (tb.depth_or_array > 1u) || (tb.first_array_slice > 0u) ||
                                                     (tb.view_array_size != 0xFFFFFFFFu && tb.view_array_size > 1u);
                                tb.dim = isArr1d ? SUNXI_D12_TEX_DIM_1D_ARRAY : SUNXI_D12_TEX_DIM_1D;
                            } else if (d->Dim == D3D12DDI_RD_TEXTURECUBE) {
                                tb.dim = (tb.view_array_size != 0xFFFFFFFFu && tb.view_array_size > 6u) ||
                                         (tb.depth_or_array > 6u && tb.view_array_size == 0xFFFFFFFFu)
                                    ? SUNXI_D12_TEX_DIM_CUBE_ARRAY : SUNXI_D12_TEX_DIM_CUBE;
                            } else {
                                const bool isArr = (tb.depth_or_array > 1u) || (tb.first_array_slice > 0u) ||
                                                   (tb.view_array_size != 0xFFFFFFFFu && tb.view_array_size > 1u);
                                tb.dim = isArr ? SUNXI_D12_TEX_DIM_2D_ARRAY : SUNXI_D12_TEX_DIM_2D;
                            }
                        }
                    } else if (rng.RangeType == D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV &&
                               d->Kind == DescUav && d->Res && d->Res->CpuBase) {
                        if (d->Dim == D3D12DDI_RD_BUFFER) {
                            UINT64 sz = d->ByteSize ? d->ByteSize : d->Res->LogicalBytes;
                            if (d->ByteOffset + sz <= d->Res->AllocBytes) {
                                pushBuf(uavs, numUavs, SUNXI_D12_MAX_UAVS, slot, d->Format, d->Flags & 1u,
                                        static_cast<BYTE *>(d->Res->CpuBase) + d->ByteOffset, sz,
                                        d->Res->IsDefaultHeap ? SUNXI_D12_BUF_FLAG_DEFAULT_HEAP : 0u);
                            }
                        } else if ((d->Dim == D3D12DDI_RD_TEXTURE1D || d->Dim == D3D12DDI_RD_TEXTURE2D ||
                                    d->Dim == D3D12DDI_RD_TEXTURE3D) &&
                                   texUavs && numTexUavs < SUNXI_D12_MAX_TEX_UAVS) {
                            auto &tu = texUavs[numTexUavs++];
                            memset(&tu, 0, sizeof(tu));
                            tu.slot = slot;
                            tu.dxgi_format = static_cast<UINT32>(d->Format != DXGI_FORMAT_UNKNOWN ? d->Format : d->Res->Format);
                            tu.width = d->Res->Width;
                            tu.height = (d->Dim == D3D12DDI_RD_TEXTURE1D || d->Res->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : d->Res->Height;
                            tu.row_pitch = d->Res->RowPitch;
                            tu.depth_or_array = d->Res->DepthOrArraySize ? d->Res->DepthOrArraySize : 1u;
                            tu.mip_levels = d->Res->MipLevels ? d->Res->MipLevels : 1u;
                            tu.res_is_3d = (d->Res->Type == D3D12DDI_RT_TEXTURE3D) ? 1u : 0u;
                            tu.most_detailed_mip = d->MostDetailedMip;
                            tu.first_array_slice = d->FirstArraySlice;
                            tu.view_array_size = (d->ArraySize == 0u || d->ArraySize == 0xFFFFu) ? 0xFFFFFFFFu : d->ArraySize;
                            tu.cpu_ptr = d->Res->CpuBase;
                            tu.alloc_bytes = d->Res->AllocBytes;
                            if (d->Dim == D3D12DDI_RD_TEXTURE3D || tu.res_is_3d) {
                                tu.dim = SUNXI_D12_TEX_DIM_3D;
                            } else if (d->Dim == D3D12DDI_RD_TEXTURE1D || d->Res->Type == D3D12DDI_RT_TEXTURE1D) {
                                tu.dim = (tu.depth_or_array > 1u) ? SUNXI_D12_TEX_DIM_1D_ARRAY : SUNXI_D12_TEX_DIM_1D;
                            } else {
                                tu.dim = (tu.depth_or_array > 1u) ? SUNXI_D12_TEX_DIM_2D_ARRAY : SUNXI_D12_TEX_DIM_2D;
                            }
                        }
                    } else if (rng.RangeType == D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER &&
                               d->Kind == DescSampler && samplers && numSamplers < SUNXI_D12_MAX_TEX_SRVS) {
                        auto &sb = samplers[numSamplers++];
                        memset(&sb, 0, sizeof(sb));
                        sb.slot = slot;
                        sb.filter = d->Samp.Filter;
                        sb.addr_u = d->Samp.AddrU;
                        sb.addr_v = d->Samp.AddrV;
                        sb.addr_w = d->Samp.AddrW;
                        sb.max_aniso = d->Samp.MaxAniso;
                        sb.compare_func = d->Samp.CmpFunc;
                        sb.has_lod_range = 1u;
                        sb.mip_lod_bias = d->Samp.MipLodBias;
                        sb.min_lod = d->Samp.MinLod;
                        sb.max_lod = d->Samp.MaxLod;
                        for (int k = 0; k < 4; ++k) sb.border_color[k] = d->Samp.BorderColor[k];
                    }
                }
            }
        }
    }
}

void ExecuteDispatchOp(
    GpuUmdDevice *dev, const GpuUmdRecordedOp &op, UINT32 dispatchFlags,
    void *indirectCpuPtr, UINT64 indirectSizeBytes, UINT32 indirectOffset)
{
    if (!dev || !dev->PvrCtx || !dev->PvrBridge.Dispatch || !op.Pso || !op.Pso->Cs || !op.Pso->Cs->PvrShader) {
        TraceFmt(L"sunxi_gpu_d3d12: OpDispatch skipped (PvrCtx=%p pso=%p cs=%p)",
                 dev ? dev->PvrCtx : nullptr, op.Pso, (op.Pso && op.Pso->Cs) ? op.Pso->Cs->PvrShader : nullptr);
        return;
    }
    SunxiPvrD12DispatchDesc desc = {};
    desc.cs = op.Pso->Cs->PvrShader;
    desc.gx = op.Gx;
    desc.gy = op.Gy;
    desc.gz = op.Gz;
    desc.flags = dispatchFlags;
    if (indirectCpuPtr && indirectSizeBytes >= 12ULL) {
        desc.flags |= SUNXI_D12_DISPATCH_FLAG_INDIRECT;
        desc.indirect_cpu_ptr = indirectCpuPtr;
        desc.indirect_size_bytes = indirectSizeBytes;
        desc.indirect_offset = indirectOffset;
    }
    GatherRootBindings(dev, op.RootSig, op.RootArgs,
                       desc.cbvs, desc.num_cbvs,
                       desc.srvs, desc.num_srvs,
                       desc.uavs, desc.num_uavs,
                       desc.tex_srvs, desc.num_tex_srvs,
                       desc.samplers, desc.num_samplers,
                       desc.tex_uavs, desc.num_tex_uavs);
    int rc = dev->PvrBridge.Dispatch(dev->PvrCtx, &desc);
    TraceFmt(L"sunxi_gpu_d3d12: OpDispatch (%u,%u,%u) cbv=%u srv=%u uav=%u texSrv=%u texUav=%u flags=0x%x -> rc=%d",
             desc.gx, desc.gy, desc.gz, desc.num_cbvs, desc.num_srvs, desc.num_uavs,
             desc.num_tex_srvs, desc.num_tex_uavs, desc.flags, rc);
}

void ExecuteDrawOp(
    GpuUmdDevice *dev, const GpuUmdRecordedOp &op,
    UINT32 drawFlags, const FLOAT *clearColor, FLOAT clearDepth, UINT32 clearStencil)
{
    const bool hasRtv = (op.NumRtvs > 0u && op.Rtvs[0] && op.Rtvs[0]->CpuBase);
    const bool hasDsv = (op.Dsv && op.Dsv->CpuBase);
    if (!dev || !dev->PvrCtx || !dev->PvrBridge.Draw || !op.Pso || !op.Pso->Vs || !op.Pso->Ps ||
        !op.Pso->Vs->PvrShader || !op.Pso->Ps->PvrShader || (!hasRtv && !hasDsv)) {
        TraceFmt(L"sunxi_gpu_d3d12: OpDraw skipped (PvrCtx=%p pso=%p rtv=%u dsv=%p)",
                 dev ? dev->PvrCtx : nullptr, op.Pso, op.NumRtvs, op.Dsv);
        return;
    }
    SunxiPvrD12DrawDesc desc = {};
    desc.vs = op.Pso->Vs->PvrShader;
    desc.ps = op.Pso->Ps->PvrShader;
    if (op.Pso->Gs && op.Pso->Gs->PvrShader) desc.gs = op.Pso->Gs->PvrShader;
    if (op.Pso->Hs && op.Pso->Hs->PvrShader && op.Pso->DsSh && op.Pso->DsSh->PvrShader) {
        desc.hs = op.Pso->Hs->PvrShader;
        desc.ds = op.Pso->DsSh->PvrShader;
    }
    UINT32 sampleCount = 1u;
    if (hasRtv && op.Rtvs[0]->SampleCount > 1u) sampleCount = op.Rtvs[0]->SampleCount;
    else if (hasDsv && op.Dsv->SampleCount > 1u) sampleCount = op.Dsv->SampleCount;
    else if (op.Pso->SampleCount > 1u) sampleCount = op.Pso->SampleCount;
    desc.sample_count = sampleCount;
    if (op.Pso->ElemLayout) {
        desc.num_elems = op.Pso->ElemLayout->NumElems;
        memcpy(desc.elems, op.Pso->ElemLayout->Elems, desc.num_elems * sizeof(SunxiPvrD12InputElem));
    }
    desc.num_vbs = op.NumVbs;
    for (UINT i = 0u; i < op.NumVbs && i < SUNXI_D12_MAX_VBS; ++i) {
        void *cpu = nullptr; UINT64 avail = 0ULL;
        if (op.Vbs[i].BufferLocation && ResolveGpuVa(dev, op.Vbs[i].BufferLocation, &cpu, &avail)) {
            desc.vbs[i].cpu_ptr = cpu;
            desc.vbs[i].size_bytes = (op.Vbs[i].SizeInBytes && op.Vbs[i].SizeInBytes <= avail)
                ? op.Vbs[i].SizeInBytes : static_cast<UINT32>(avail);
            desc.vbs[i].stride_bytes = op.Vbs[i].StrideInBytes;
        }
    }
    if (op.Indexed && op.HasIb && op.Ib.BufferLocation) {
        void *cpu = nullptr; UINT64 avail = 0ULL;
        if (ResolveGpuVa(dev, op.Ib.BufferLocation, &cpu, &avail)) {
            desc.ib_cpu_ptr = cpu;
            desc.ib_size_bytes = (op.Ib.SizeInBytes && op.Ib.SizeInBytes <= avail)
                ? op.Ib.SizeInBytes : static_cast<UINT32>(avail);
            desc.ib_dxgi_format = static_cast<UINT32>(op.Ib.Format);
        }
    }
    GatherRootBindings(dev, op.RootSig, op.RootArgs,
                       desc.cbvs, desc.num_cbvs,
                       desc.buf_srvs, desc.num_buf_srvs,
                       desc.buf_uavs, desc.num_buf_uavs,
                       desc.tex_srvs, desc.num_tex_srvs,
                       desc.samplers, desc.num_samplers,
                       desc.tex_uavs, desc.num_tex_uavs);

    UINT fbW = 0u, fbH = 0u;
    for (UINT i = 0u; i < op.NumRtvs && i < SUNXI_D12_MAX_RTVS; ++i) {
        GpuUmdResource *r = op.Rtvs[i];
        if (!r || !r->CpuBase) continue;
        const UINT mip = op.RtvMipSlices[i];
        const UINT slice = op.RtvArraySlices[i];
        const bool is3d = (r->Type == D3D12DDI_RT_TEXTURE3D);
        GpuSubresLayout sl = CalcSubresLayoutRaw(
            r->Width, r->Height, r->DepthOrArraySize ? r->DepthOrArraySize : 1u,
            r->MipLevels ? r->MipLevels : 1u, is3d, r->Bpp ? r->Bpp : 4u,
            mip, is3d ? 0u : slice);
        auto &rb = desc.rtvs[desc.num_rtvs++];
        rb.cpu_ptr = r->CpuBase;
        rb.width = sl.Width;
        rb.height = sl.Height;
        rb.row_pitch = sl.RowPitch;
        DXGI_FORMAT fmt = (op.RtvFmts[i] != DXGI_FORMAT_UNKNOWN) ? op.RtvFmts[i] : r->Format;
        rb.dxgi_format = static_cast<UINT32>(fmt);
        rb.mip_slice = mip;
        rb.first_array_slice = slice;
        rb.res_width = r->Width;
        rb.res_height = r->Height;
        rb.res_depth_or_array = r->DepthOrArraySize ? r->DepthOrArraySize : 1u;
        rb.res_mip_levels = r->MipLevels ? r->MipLevels : 1u;
        rb.res_is_3d = is3d ? 1u : 0u;
        rb.res_is_1d = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : 0u;
        rb.subres_offset = sl.Offset + (is3d ? (static_cast<UINT64>(slice) * sl.SlicePitch) : 0ULL);
        rb.alloc_bytes = r->AllocBytes;
        if (!fbW) { fbW = sl.Width; fbH = sl.Height; }
    }

    if (hasDsv) {
        desc.dsv_cpu_ptr = op.Dsv->CpuBase;
        desc.dsv_width = op.Dsv->Width;
        desc.dsv_height = op.Dsv->Height;
        desc.dsv_row_pitch = op.Dsv->RowPitch;
        DXGI_FORMAT dfmt = (op.DsvFmt != DXGI_FORMAT_UNKNOWN) ? op.DsvFmt
            : ((op.Pso->DsvFormat != DXGI_FORMAT_UNKNOWN) ? op.Pso->DsvFormat : op.Dsv->Format);
        desc.dsv_dxgi_format = static_cast<UINT32>(dfmt);
        desc.dsv_mip_slice = op.DsvMipSlice;
        desc.dsv_first_array_slice = op.DsvArraySlice;
        desc.dsv_res_depth_or_array = op.Dsv->DepthOrArraySize ? op.Dsv->DepthOrArraySize : 1u;
        desc.dsv_res_mip_levels = op.Dsv->MipLevels ? op.Dsv->MipLevels : 1u;
        const UINT dmw = (op.Dsv->Width >> op.DsvMipSlice) ? (op.Dsv->Width >> op.DsvMipSlice) : 1u;
        const UINT dmh = (op.Dsv->Height >> op.DsvMipSlice) ? (op.Dsv->Height >> op.DsvMipSlice) : 1u;
        if (!fbW) { fbW = dmw; fbH = dmh; }
    }
    if (op.Pso->Ds) {
        desc.depth_enable = op.Pso->Ds->DepthEnable;
        desc.depth_write = op.Pso->Ds->DepthWrite;
        desc.depth_func = op.Pso->Ds->DepthFunc;
        desc.stencil_enable = op.Pso->Ds->StencilEnable;
        desc.stencil_ref = op.StencilRef;
        desc.stencil_front_enable = op.Pso->Ds->FrontEnable;
        desc.stencil_back_enable = op.Pso->Ds->BackEnable;
        desc.stencil_read_mask = op.Pso->Ds->StencilReadMask;
        desc.stencil_write_mask = op.Pso->Ds->StencilWriteMask;
        desc.stencil_front = op.Pso->Ds->FrontFace;
        desc.stencil_back = op.Pso->Ds->BackFace;
    }
    if (op.Pso->Blend) {
        desc.alpha_to_coverage_enable = op.Pso->Blend->AlphaToCoverageEnable;
        desc.logic_op_enable = op.Pso->Blend->LogicOpEnable;
        desc.logic_op = op.Pso->Blend->LogicOp;
        desc.independent_blend_enable = op.Pso->Blend->IndependentBlendEnable;
        desc.blend_enable = op.Pso->Blend->BlendEnable;
        desc.src_blend = op.Pso->Blend->SrcBlend;
        desc.dst_blend = op.Pso->Blend->DstBlend;
        desc.blend_op = op.Pso->Blend->BlendOp;
        desc.src_blend_alpha = op.Pso->Blend->SrcBlendAlpha;
        desc.dst_blend_alpha = op.Pso->Blend->DstBlendAlpha;
        desc.blend_op_alpha = op.Pso->Blend->BlendOpAlpha;
        desc.write_mask = op.Pso->Blend->WriteMask;
        memcpy(desc.rt_blends, op.Pso->Blend->Rts, sizeof(desc.rt_blends));
        memcpy(desc.blend_factor, op.BlendFactor, sizeof(desc.blend_factor));
    } else {
        desc.write_mask = 0xFu;
        for (UINT i = 0u; i < SUNXI_D12_MAX_RTVS; ++i) desc.rt_blends[i].write_mask = 0xFu;
    }

    if (op.HasViewport) {
        desc.vp_x = op.Viewport.TopLeftX;
        desc.vp_y = op.Viewport.TopLeftY;
        desc.vp_w = op.Viewport.Width;
        desc.vp_h = op.Viewport.Height;
        desc.vp_min_z = op.Viewport.MinDepth;
        desc.vp_max_z = op.Viewport.MaxDepth;
    } else {
        desc.vp_w = static_cast<float>(fbW);
        desc.vp_h = static_cast<float>(fbH);
        desc.vp_min_z = 0.0f;
        desc.vp_max_z = 1.0f;
    }
    if (op.HasScissor) {
        desc.has_scissor = 1u;
        desc.sc_left = op.Scissor.left;
        desc.sc_top = op.Scissor.top;
        desc.sc_right = op.Scissor.right;
        desc.sc_bottom = op.Scissor.bottom;
    }
    desc.topology = op.Topology ? op.Topology : 4u;
    if (op.Pso->Rast) {
        desc.fill_mode = op.Pso->Rast->FillMode;
        desc.cull_mode = op.Pso->Rast->CullMode;
        desc.front_ccw = op.Pso->Rast->FrontCcw;
        desc.depth_bias = op.Pso->Rast->DepthBias;
        desc.depth_bias_clamp = op.Pso->Rast->DepthBiasClamp;
        desc.slope_scaled_depth_bias = op.Pso->Rast->SlopeScaledDepthBias;
        desc.depth_clip_disable = op.Pso->Rast->DepthClipDisable;
    } else {
        desc.fill_mode = 3u;
        desc.cull_mode = 1u; /* NONE */
    }
    if (op.HasDynDepthBias) {
        desc.depth_bias = static_cast<INT32>(op.DynDepthBias);
        desc.depth_bias_clamp = op.DynDepthBiasClamp;
        desc.slope_scaled_depth_bias = op.DynSlopeScaledDepthBias;
    }
    desc.indexed = op.Indexed ? 1u : 0u;
    desc.count = op.Count;
    desc.instance_count = op.InstanceCount;
    desc.start = op.Start;
    desc.base_vertex = op.BaseVertex;
    desc.start_instance = op.StartInstance;
    desc.flags = drawFlags | ((sampleCount > 1u) ? SUNXI_D12_DRAW_FLAG_DEFER_READBACK : 0u);
    if (clearColor) {
        for (int k = 0; k < 4; ++k) desc.clear_color[k] = clearColor[k];
    }
    desc.clear_depth = clearDepth;
    desc.clear_stencil = clearStencil;

    int rc = dev->PvrBridge.Draw(dev->PvrCtx, &desc);
    TraceFmt(L"sunxi_gpu_d3d12: OpDraw idx=%u cnt=%u inst=%u rts=%u dsv=%u msaa=%u gs=%u tess=%u flags=0x%x -> rc=%d",
             desc.indexed, desc.count, desc.instance_count, desc.num_rtvs, hasDsv ? 1u : 0u,
             sampleCount, desc.gs ? 1u : 0u, (desc.hs && desc.ds) ? 1u : 0u, desc.flags, rc);
}

bool IsIntegerDxgiFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

void CpuClearRtvResource(GpuUmdResource *dst, const FLOAT color[4],
                         UINT mipSlice, UINT arraySlice)
{
    if (!dst || !dst->CpuBase) return;
    const UINT bpp = dst->Bpp ? dst->Bpp : 4u;
    if (bpp == 4u) {
        const bool is3d = (dst->Type == D3D12DDI_RT_TEXTURE3D);
        GpuSubresLayout sl = CalcSubresLayoutRaw(
            dst->Width, dst->Height, dst->DepthOrArraySize ? dst->DepthOrArraySize : 1u,
            dst->MipLevels ? dst->MipLevels : 1u, is3d, bpp, mipSlice, is3d ? 0u : arraySlice);
        const UINT64 baseOff = sl.Offset + (is3d ? static_cast<UINT64>(arraySlice) * sl.SlicePitch : 0ULL);
        const bool bgra = (dst->Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                           dst->Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                           dst->Format == DXGI_FORMAT_B8G8R8X8_UNORM);
        const UINT8 r = FloatToU8(color[0]);
        const UINT8 g = FloatToU8(color[1]);
        const UINT8 b = FloatToU8(color[2]);
        const UINT8 a = FloatToU8(color[3]);
        const UINT32 px = bgra
            ? (static_cast<UINT32>(b) | (static_cast<UINT32>(g) << 8) |
               (static_cast<UINT32>(r) << 16) | (static_cast<UINT32>(a) << 24))
            : (static_cast<UINT32>(r) | (static_cast<UINT32>(g) << 8) |
               (static_cast<UINT32>(b) << 16) | (static_cast<UINT32>(a) << 24));
        for (UINT y = 0u; y < sl.Height; ++y) {
            const UINT64 rowOff = baseOff + static_cast<UINT64>(y) * sl.RowPitch;
            if (rowOff + static_cast<UINT64>(sl.Width) * 4ULL > dst->AllocBytes) break;
            auto *row = reinterpret_cast<UINT32 *>(static_cast<BYTE *>(dst->CpuBase) + rowOff);
            for (UINT x = 0u; x < sl.Width; ++x) row[x] = px;
        }
    }
}

static void PackClearElement(DXGI_FORMAT fmt, bool isFloat, const UINT32 u[4], const FLOAT f[4],
                             BYTE out[16], UINT &outBytes)
{
    memset(out, 0, 16);
    auto packU8 = [&](UINT c) -> UINT8 {
        return isFloat ? FloatToU8(f[c]) : static_cast<UINT8>(u[c] & 0xFFu);
    };
    auto packU32 = [&](UINT c) -> UINT32 {
        if (isFloat) {
            UINT32 bits = 0u;
            memcpy(&bits, &f[c], 4);
            return bits;
        }
        return u[c];
    };
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: {
        UINT32 v[4] = { packU32(0), packU32(1), packU32(2), packU32(3) };
        memcpy(out, v, 16);
        outBytes = 16u;
        return;
    }
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS: {
        UINT32 v[2] = { packU32(0), packU32(1) };
        memcpy(out, v, 8);
        outBytes = 8u;
        return;
    }
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: {
        out[0] = packU8(0); out[1] = packU8(1); out[2] = packU8(2); out[3] = packU8(3);
        outBytes = 4u;
        return;
    }
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: {
        out[0] = packU8(2); out[1] = packU8(1); out[2] = packU8(0); out[3] = packU8(3);
        outBytes = 4u;
        return;
    }
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS: {
        UINT16 v = isFloat ? static_cast<UINT16>(FloatToU8(f[0]) * 257u) : static_cast<UINT16>(u[0] & 0xFFFFu);
        memcpy(out, &v, 2);
        outBytes = 2u;
        return;
    }
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_TYPELESS: {
        out[0] = packU8(0);
        outBytes = 1u;
        return;
    }
    default: {
        UINT32 v = packU32(0);
        memcpy(out, &v, 4);
        outBytes = 4u;
        return;
    }
    }
}

void CpuClearUavResource(const GpuUmdRecordedOp &op)
{
    GpuUmdResource *dst = op.Dst;
    if (!dst || !dst->CpuBase) return;
    const bool isFloat = (op.Kind == GpuUmdRecordedOp::OpClearUavFloat);
    BYTE elem[16] = {};
    UINT elemBytes = 4u;
    PackClearElement(op.ClearFmt, isFloat, op.ClearUint, op.Color, elem, elemBytes);

    if (op.ClearDim == D3D12DDI_RD_BUFFER || dst->Type == D3D12DDI_RT_BUFFER) {
        UINT64 startOff = op.DstOffset;
        UINT64 bytes = op.SizeBytes ? op.SizeBytes : dst->LogicalBytes;
        if (op.HasScissor) {
            const UINT64 x0 = (op.Scissor.left > 0) ? static_cast<UINT64>(op.Scissor.left) : 0ULL;
            const UINT64 x1 = (op.Scissor.right > op.Scissor.left) ? static_cast<UINT64>(op.Scissor.right) : x0;
            startOff += x0 * elemBytes;
            bytes = (x1 - x0) * elemBytes;
        }
        if (startOff >= dst->AllocBytes) return;
        if (startOff + bytes > dst->AllocBytes) bytes = dst->AllocBytes - startOff;
        BYTE *p = static_cast<BYTE *>(dst->CpuBase) + startOff;
        for (UINT64 off = 0ULL; off + elemBytes <= bytes; off += elemBytes) {
            memcpy(p + off, elem, elemBytes);
        }
    } else {
        const UINT x0 = (op.HasScissor && op.Scissor.left > 0) ? static_cast<UINT>(op.Scissor.left) : 0u;
        const UINT y0 = (op.HasScissor && op.Scissor.top > 0) ? static_cast<UINT>(op.Scissor.top) : 0u;
        UINT x1 = (op.HasScissor && op.Scissor.right > 0) ? static_cast<UINT>(op.Scissor.right) : dst->Width;
        UINT y1 = (op.HasScissor && op.Scissor.bottom > 0) ? static_cast<UINT>(op.Scissor.bottom) : dst->Height;
        if (x1 > dst->Width) x1 = dst->Width;
        if (y1 > dst->Height) y1 = dst->Height;
        for (UINT y = y0; y < y1; ++y) {
            const UINT64 rowOff = static_cast<UINT64>(y) * dst->RowPitch;
            if (rowOff + static_cast<UINT64>(x1) * elemBytes > dst->AllocBytes) break;
            BYTE *row = static_cast<BYTE *>(dst->CpuBase) + rowOff;
            for (UINT x = x0; x < x1; ++x) {
                memcpy(row + static_cast<SIZE_T>(x) * elemBytes, elem, elemBytes);
            }
        }
    }
}

bool DrawTargetsMatch(const GpuUmdRecordedOp &a, const GpuUmdRecordedOp &b)
{
    if (a.NumRtvs != b.NumRtvs || a.Dsv != b.Dsv ||
        a.DsvMipSlice != b.DsvMipSlice || a.DsvArraySlice != b.DsvArraySlice) return false;
    for (UINT i = 0u; i < a.NumRtvs && i < SUNXI_D12_MAX_RTVS; ++i) {
        if (a.Rtvs[i] != b.Rtvs[i] ||
            a.RtvMipSlices[i] != b.RtvMipSlices[i] ||
            a.RtvArraySlices[i] != b.RtvArraySlices[i]) return false;
    }
    return true;
}

} // namespace sunxi_d3d12

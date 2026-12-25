/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_queue_exec.cpp - Runs one recorded operation: what the registers of
 * its shaders see through the root signature, and the calls of the bridge.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

/* Bindings of all stages of one draw. */
constexpr UINT kMaxBindings = 384u;

static UINT32 ViewDim(const GpuUmdDescriptor &d, UINT32 layersOfTexture)
{
    const bool array = layersOfTexture > 1u || d.FirstArraySlice > 0u;
    switch (d.Dim) {
    case D3D12DDI_RD_TEXTURE1D: return array ? SUNXI_D12_TEX_DIM_1D_ARRAY : SUNXI_D12_TEX_DIM_1D;
    case D3D12DDI_RD_TEXTURE3D: return SUNXI_D12_TEX_DIM_3D;
    case D3D12DDI_RD_TEXTURECUBE: return (d.ArraySize > 6u) ? SUNXI_D12_TEX_DIM_CUBE_ARRAY : SUNXI_D12_TEX_DIM_CUBE;
    default: return array ? SUNXI_D12_TEX_DIM_2D_ARRAY : SUNXI_D12_TEX_DIM_2D;
    }
}

static UINT32 AllIfMax(UINT16 v) { return (v == 0xFFFFu) ? 0u : v; }

static void TextureViewOf(const GpuUmdDescriptor &d, SunxiD12TexView *v)
{
    memset(v, 0, sizeof(*v));
    v->tex = TextureOf(d.Res);
    v->dxgi_format = static_cast<UINT32>(d.Format);
    v->dim = ViewDim(d, (d.Res && v->tex.type != 3u) ? v->tex.depth_or_array : 1u);
    v->first_mip = d.MostDetailedMip;
    v->num_mips = AllIfMax(d.MipLevels);
    v->first_layer = d.FirstArraySlice;
    v->num_layers = AllIfMax(d.ArraySize);
    v->swizzle = d.Swizzle;
    v->min_lod = d.MinLodClamp;
}

static void TargetView(GpuUmdResource *r, DXGI_FORMAT fmt, UINT mip, UINT slice, UINT count, SunxiD12TexView *v)
{
    memset(v, 0, sizeof(*v));
    v->tex = TextureOf(r);
    v->dxgi_format = static_cast<UINT32>(fmt != DXGI_FORMAT_UNKNOWN ? fmt : r ? r->Format : DXGI_FORMAT_UNKNOWN);
    v->first_mip = mip;
    v->num_mips = 1u;
    v->first_layer = slice;
    v->num_layers = (count >= 0xFFFFu) ? 0u : count;
}

static void EnsureImported(GpuUmdDevice *dev, GpuUmdResource *r)
{
    if (r && r->ShareImportPending && r->ShareToken && r->CpuBase &&
        dev->PvrBridge.ShareImport(dev->PvrCtx, r->CpuBase, r->ShareToken, r->Width, r->Height, r->SharePitch,
                                   r->RowPitch, static_cast<UINT32>(r->Format)) == 0) {
        r->ShareImportPending = false;
    }
}

static void DescriptorBinding(GpuUmdDevice *dev, const GpuUmdDescriptor &d, SunxiD12Binding *b)
{
    switch (d.Kind) {
    case DescCbv:
        b->is_buffer = 1u;
        b->buf = BufferAt(dev, d.GpuVa, d.ByteSize ? d.ByteSize : 65536u);
        break;
    case DescSrv:
    case DescUav:
        if (d.Dim == D3D12DDI_RD_BUFFER) {
            b->is_buffer = 1u;
            b->buf = BufferRange(d.Res, d.ByteOffset, d.ByteSize);
            b->buf.is_typed = d.Flags & 1u;
            b->buf.dxgi_format = static_cast<UINT32>(d.Format);
            if (d.Kind == DescUav && d.CounterRes) b->counter = BufferRange(d.CounterRes, d.CounterOffset, 4u);
        } else {
            EnsureImported(dev, d.Res);
            TextureViewOf(d, &b->tex);
        }
        break;
    case DescSampler:
        b->sampler.filter = d.Samp.Filter;
        b->sampler.addr_u = d.Samp.AddrU;
        b->sampler.addr_v = d.Samp.AddrV;
        b->sampler.addr_w = d.Samp.AddrW;
        b->sampler.max_aniso = d.Samp.MaxAniso;
        b->sampler.compare_func = d.Samp.CmpFunc;
        b->sampler.has_lod_range = 1u;
        b->sampler.mip_lod_bias = d.Samp.MipLodBias;
        b->sampler.min_lod = d.Samp.MinLod;
        b->sampler.max_lod = d.Samp.MaxLod;
        memcpy(b->sampler.border_color, d.Samp.BorderColor, sizeof(b->sampler.border_color));
        break;
    default:
        break;
    }
}

static bool RangeIs(D3D12DDI_DESCRIPTOR_RANGE_TYPE t, UINT32 cls)
{
    return cls == SUNXI_D12_BIND_CBV ? t == D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV :
           cls == SUNXI_D12_BIND_SRV ? t == D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV :
           cls == SUNXI_D12_BIND_UAV ? t == D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV :
           t == D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER;
}

/* What the root signature and its arguments put into a register, for the shaders that visibility names. */
static bool FindRegister(GpuUmdDevice *dev, const GpuUmdRootSig *rs, const GpuUmdRootArgState *args,
                         UINT32 visibility, UINT32 cls, UINT32 space, UINT32 reg, UINT32 bytes, SunxiD12Binding *b)
{
    memset(b, 0, sizeof(*b));
    b->cls = cls;
    for (UINT i = 0u; i < rs->NumParams; ++i) {
        const GpuUmdRootParam &p = rs->Params[i];
        const GpuUmdRootArgState &a = args[i];
        if (p.Visibility != D3D12DDI_SHADER_VISIBILITY_ALL && p.Visibility != visibility) continue;
        if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            for (UINT r = 0u; r < p.NumRanges; ++r) {
                const GpuUmdRootRange &g = p.Ranges[r];
                if (!RangeIs(g.RangeType, cls) || g.RegSpace != space || reg < g.BaseReg || reg - g.BaseReg >= g.NumDescriptors) continue;
                if (a.Kind != GpuUmdRootArgState::ArgTable || !a.PtrOrVa) return false;
                const UINT64 index = static_cast<UINT64>(g.TableOffset) + reg - g.BaseReg;
                DescriptorBinding(dev, *reinterpret_cast<const GpuUmdDescriptor *>(
                    static_cast<uintptr_t>(a.PtrOrVa + index * kDescriptorSizeBytes)), b);
                return true;
            }
            continue;
        }
        const bool match = (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_SRV) ? cls == SUNXI_D12_BIND_SRV :
                           (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_UAV) ? cls == SUNXI_D12_BIND_UAV : cls == SUNXI_D12_BIND_CBV;
        if (!match || p.ShaderReg != reg || p.RegSpace != space) continue;
        b->is_buffer = 1u;
        if (p.Type == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            b->buf.base = reinterpret_cast<uint8_t *>(const_cast<UINT32 *>(a.Consts));
            b->buf.base_bytes = b->buf.bytes = static_cast<UINT64>(p.Num32BitValues) * 4u;
            b->buf.kind = SUNXI_D12_MEM_INLINE;
        } else if (a.Kind == GpuUmdRootArgState::ArgGpuVa) {
            b->buf = BufferAt(dev, a.PtrOrVa, (cls == SUNXI_D12_BIND_CBV) ? bytes : ~0ULL);
        }
        return true;
    }
    if (cls == SUNXI_D12_BIND_SAMPLER) {
        for (UINT i = 0u; i < rs->NumStaticSamplers; ++i) {
            if (rs->StaticSamplers[i].slot != reg || rs->StaticSpace[i] != space ||
                (rs->StaticVisibility[i] != D3D12DDI_SHADER_VISIBILITY_ALL && rs->StaticVisibility[i] != visibility)) continue;
            b->sampler = rs->StaticSamplers[i];
            return true;
        }
    }
    return false;
}

/* ---------- Tiles without memory ---------- */

/* Only buffers: writes to tiles without memory are dropped, but the GPU buffer
 * behind a reserved buffer has all its tiles. Empty them after the lists. */
static void NoteTilesWritten(GpuUmdDevice *dev, const uint8_t *base)
{
    AcquireSRWLockShared(&dev->ResLock);
    for (GpuUmdResource *r = dev->ResHead; r; r = r->ListNext) {
        if (r->IsReserved && r->CpuBase == base) r->TilesWritten = true;
    }
    ReleaseSRWLockShared(&dev->ResLock);
}

void ClearEmptyTiles(GpuUmdDevice *dev)
{
    if (!dev->NumReserved) return;
    AcquireSRWLockShared(&dev->ResLock);
    for (GpuUmdResource *r = dev->ResHead; r; r = r->ListNext) {
        if (!r->IsReserved || !r->TilesWritten) continue;
        r->TilesWritten = false;
        if (r->Type != D3D12DDI_RT_BUFFER || !r->TileMap) continue;
        for (UINT first = 0u; first < r->TotalTiles; ++first) {
            if (r->TileMap[first].Heap) continue;
            UINT end = first + 1u;
            while (end < r->TotalTiles && !r->TileMap[end].Heap) ++end;
            static const UINT32 zero[4] = {};
            SunxiD12Binding b = {};
            b.cls = SUNXI_D12_BIND_UAV;
            b.is_buffer = 1u;
            b.buf = BufferRange(r, first * kTileBytes, (end - first) * kTileBytes);
            const int rc = dev->PvrBridge.ClearUav(dev->PvrCtx, &b, 0u, zero, 0u, nullptr);
            if (rc) TraceFmt(L"sunxi_gpu_d3d12: empty tiles %u..%u rc=%d", first, end, rc);
            first = end;
        }
    }
    ReleaseSRWLockShared(&dev->ResLock);
}

static void GatherStage(GpuUmdDevice *dev, const GpuUmdRecordedOp &op, const GpuUmdShader *sh, SunxiD12Stage *out, UINT *used)
{
    static const UINT32 visible[SUNXI_D12_STAGES] = {
        D3D12DDI_SHADER_VISIBILITY_VERTEX, D3D12DDI_SHADER_VISIBILITY_PIXEL, D3D12DDI_SHADER_VISIBILITY_ALL,
        D3D12DDI_SHADER_VISIBILITY_GEOMETRY, D3D12DDI_SHADER_VISIBILITY_HULL, D3D12DDI_SHADER_VISIBILITY_DOMAIN };
    out->shader = sh->PvrShader;
    out->bindings = dev->Bindings + *used;
    out->num_bindings = 0u;
    const GpuUmdRootSig *rs = op.RootSig ? op.RootSig : op.Pso->RootSig;
    if (!rs) return;
    SunxiD12Used u;
    dev->PvrBridge.ShaderUsed(sh->PvrShader, &u);
    /* Stream output of a vertex shader: the code is that of the vertex shader. */
    const UINT32 vis = visible[(op.Pso->Gs == sh && u.is_vertex) ? SUNXI_D12_STAGE_VS : sh->Stage];
    auto each = [&](UINT32 cls, const UINT32 *masks, UINT words) {
        for (UINT w = 0u; w < words; ++w) {
            for (UINT bit = 0u; bit < 32u; ++bit) {
                if (!(masks[w] >> bit & 1u) || *used >= kMaxBindings) continue;
                const UINT32 reg = w * 32u + bit;
                const UINT32 bytes = (cls == SUNXI_D12_BIND_CBV && reg < _countof(u.cbv_bytes)) ? u.cbv_bytes[reg] : 65536u;
                /* As the root signature names it. */
                UINT32 space = 0u, named = reg;
                for (UINT m = 0u; m < u.num_moved; ++m) {
                    const auto &from = u.moved[m];
                    if (from.cls != cls || reg < from.slot || reg - from.slot >= from.count) continue;
                    space = from.space;
                    named = from.reg + reg - from.slot;
                }
                SunxiD12Binding *b = &dev->Bindings[*used];
                if (FindRegister(dev, rs, op.RootArgs, vis, cls, space, named, bytes, b)) {
                    b->reg = reg;
                    if (cls == SUNXI_D12_BIND_UAV && b->is_buffer && dev->NumReserved) NoteTilesWritten(dev, b->buf.base);
                    ++*used;
                    ++out->num_bindings;
                }
            }
        }
    };
    each(SUNXI_D12_BIND_CBV, &u.cbvs, 1u);
    each(SUNXI_D12_BIND_SRV, u.srvs, _countof(u.srvs));
    each(SUNXI_D12_BIND_UAV, u.uavs, _countof(u.uavs));
    each(SUNXI_D12_BIND_SAMPLER, &u.samplers, 1u);
}

static bool HaveBindings(GpuUmdDevice *dev)
{
    if (!dev->Bindings) dev->Bindings = static_cast<SunxiD12Binding *>(malloc(sizeof(SunxiD12Binding) * kMaxBindings));
    return dev->Bindings != nullptr;
}

void ExecuteDispatchOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op, const SunxiD12BufView *indirect)
{
    if (!op.Pso || !op.Pso->Cs || !op.Pso->Cs->PvrShader || !HaveBindings(dev)) {
        TraceFmt(L"sunxi_gpu_d3d12: dispatch without a compute shader (pso=%p)", op.Pso);
        return;
    }
    SunxiD12DispatchDesc d = {};
    UINT used = 0u;
    GatherStage(dev, op, op.Pso->Cs, &d.cs, &used);
    d.gx = op.Gx;
    d.gy = op.Gy;
    d.gz = op.Gz;
    if (indirect) d.indirect = *indirect;
    const int rc = dev->PvrBridge.Dispatch(dev->PvrCtx, &d);
    if (rc) TraceFmt(L"sunxi_gpu_d3d12: dispatch %u,%u,%u bindings=%u rc=%d", d.gx, d.gy, d.gz, used, rc);
}

void ExecuteDrawOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    const GpuUmdPso *pso = op.Pso;
    if (!pso || !pso->Vs || !pso->Vs->PvrShader || (pso->Ps && !pso->Ps->PvrShader) ||
        (pso->Gs && !pso->Gs->PvrShader) || (pso->Hs && !pso->Hs->PvrShader) || !HaveBindings(dev)) {
        TraceFmt(L"sunxi_gpu_d3d12: draw without shaders (pso=%p)", pso);
        return;
    }
    SunxiD12DrawDesc d = {};
    UINT used = 0u;
    const GpuUmdShader *const shaders[] = { pso->Vs, pso->Ps, pso->Gs, pso->Hs, pso->DsSh };
    for (const GpuUmdShader *sh : shaders) {
        if (sh) GatherStage(dev, op, sh, &d.stages[sh->Stage], &used);
    }

    if (pso->ElemLayout) {
        d.num_elems = pso->ElemLayout->NumElems;
        memcpy(d.elems, pso->ElemLayout->Elems, sizeof(d.elems));
    }
    d.num_vbs = op.NumVbs;
    for (UINT i = 0u; i < op.NumVbs; ++i) {
        d.vbs[i] = BufferAt(dev, op.Vbs[i].BufferLocation, op.Vbs[i].SizeInBytes);
        d.vb_strides[i] = op.Vbs[i].StrideInBytes;
    }
    if (op.Indexed && op.HasIb) {
        d.ib = BufferAt(dev, op.Ib.BufferLocation, op.Ib.SizeInBytes);
        d.ib_is_32 = (op.Ib.Format == DXGI_FORMAT_R32_UINT) ? 1u : 0u;
        d.strip_cut = op.StripCut;
    }

    d.num_rtvs = (op.NumRtvs < pso->NumRtvs) ? op.NumRtvs : pso->NumRtvs;
    for (UINT i = 0u; i < d.num_rtvs; ++i) {
        EnsureImported(dev, op.Rtvs[i]);
        TargetView(op.Rtvs[i], op.RtvFmts[i], op.RtvMipSlices[i], op.RtvArraySlices[i], op.RtvArraySizes[i], &d.rtvs[i]);
    }
    if (op.Dsv) TargetView(op.Dsv, op.DsvFmt, op.DsvMipSlice, op.DsvArraySlice, op.DsvArraySize, &d.dsv);
    d.sample_count = pso->SampleCount;
    d.sample_mask = pso->SampleMask;

    d.num_viewports = op.NumViewports;
    memcpy(d.viewports, op.Viewports, sizeof(d.viewports));
    d.num_scissors = op.NumScissors;
    memcpy(d.scissors, op.Scissors, sizeof(d.scissors));

    if (pso->Ds) {
        d.depth_enable = pso->Ds->DepthEnable;
        d.depth_write = pso->Ds->DepthWrite;
        d.depth_func = pso->Ds->DepthFunc;
        d.stencil_enable = pso->Ds->StencilEnable;
        d.stencil_read_mask = pso->Ds->StencilReadMask;
        d.stencil_write_mask = pso->Ds->StencilWriteMask;
        d.stencil_front = pso->Ds->FrontFace;
        d.stencil_back = pso->Ds->BackFace;
    }
    d.stencil_ref_front = op.StencilRef;
    d.stencil_ref_back = op.StencilRefBack;
    if (pso->Blend) {
        d.alpha_to_coverage = pso->Blend->AlphaToCoverageEnable;
        d.independent_blend = pso->Blend->IndependentBlendEnable;
        d.logic_op_enable = pso->Blend->LogicOpEnable;
        d.logic_op = pso->Blend->LogicOp;
        memcpy(d.rt_blends, pso->Blend->Rts, sizeof(d.rt_blends));
    } else {
        for (auto &rt : d.rt_blends) rt.write_mask = 0xFu;
    }
    memcpy(d.blend_factor, op.BlendFactor, sizeof(d.blend_factor));

    d.topology = op.Topology;
    d.cull_mode = 1u;
    if (pso->Rast) {
        d.wireframe = (pso->Rast->FillMode == 2u) ? 1u : 0u;
        d.cull_mode = pso->Rast->CullMode;
        d.front_ccw = pso->Rast->FrontCcw;
        d.depth_clip_disable = pso->Rast->DepthClipDisable;
        d.depth_bias = pso->Rast->DepthBias;
        d.depth_bias_clamp = pso->Rast->DepthBiasClamp;
        d.slope_scaled_depth_bias = pso->Rast->SlopeScaledDepthBias;
    }
    if (op.HasDynDepthBias) {
        d.depth_bias = op.DynDepthBias;
        d.depth_bias_clamp = op.DynDepthBiasClamp;
        d.slope_scaled_depth_bias = op.DynSlopeScaledDepthBias;
    }

    d.indexed = op.Indexed ? 1u : 0u;
    d.count = op.Count;
    d.instance_count = op.InstanceCount;
    d.start = op.Start;
    d.base_vertex = op.BaseVertex;
    d.start_instance = op.StartInstance;

    d.num_so = op.NumSo;
    for (UINT i = 0u; i < op.NumSo; ++i) {
        d.so[i].buf = BufferAt(dev, op.So[i].BufferLocation, op.So[i].SizeInBytes);
        d.so[i].filled = BufferAt(dev, op.So[i].BufferFilledSizeLocation, 4u);
    }
    const int rc = dev->PvrBridge.Draw(dev->PvrCtx, &d);
    if (rc) {
        TraceFmt(L"sunxi_gpu_d3d12: draw count=%u instances=%u rtvs=%u dsv=%u bindings=%u rc=%d",
                 d.count, d.instance_count, d.num_rtvs, d.dsv.tex.key ? 1u : 0u, used, rc);
    }
}

void ExecuteClearOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    int rc = 0;
    if (op.Kind == GpuUmdRecordedOp::OpClearUavUint || op.Kind == GpuUmdRecordedOp::OpClearUavFloat) {
        SunxiD12Binding b = {};
        b.cls = SUNXI_D12_BIND_UAV;
        DescriptorBinding(dev, op.ClearView, &b);
        rc = dev->PvrBridge.ClearUav(dev->PvrCtx, &b, op.Kind == GpuUmdRecordedOp::OpClearUavFloat ? 1u : 0u,
                                     op.ClearUint, op.NumRects, op.Rects);
    } else {
        EnsureImported(dev, op.Dst);
        SunxiD12TexView v;
        TargetView(op.Dst, op.ClearFmt, op.ClearMipSlice, op.ClearArraySlice, op.ClearArraySize, &v);
        rc = (op.Kind == GpuUmdRecordedOp::OpClearRtv)
            ? dev->PvrBridge.ClearRtv(dev->PvrCtx, &v, op.Color, op.NumRects, op.Rects)
            : dev->PvrBridge.ClearDsv(dev->PvrCtx, &v, op.ClearFlags, op.ClearDepth, op.ClearStencil, op.NumRects, op.Rects);
    }
    if (rc) TraceFmt(L"sunxi_gpu_d3d12: clear kind=%u format=%u rc=%d", op.Kind, static_cast<UINT>(op.ClearFmt), rc);
}

void ExecuteCopyBufferOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    if (op.Dst && op.Dst->IsReserved) op.Dst->TilesWritten = true;
    const SunxiD12BufView dst = BufferRange(op.Dst, op.DstOffset, op.SizeBytes);
    const SunxiD12BufView src = BufferRange(op.Src, op.SrcOffset, op.SizeBytes);
    const int rc = dev->PvrBridge.CopyBuffer(dev->PvrCtx, &dst, &src);
    if (rc) TraceFmt(L"sunxi_gpu_d3d12: buffer copy of %llu bytes rc=%d", op.SizeBytes, rc);
}

/* bytes of a buffer into memory of the CPU */
bool ReadBuffer(GpuUmdDevice *dev, const GpuUmdResource *r, UINT64 offset, void *out, UINT bytes)
{
    const SunxiD12BufView src = BufferRange(r, offset, bytes);
    SunxiD12BufView dst = {};
    dst.base = static_cast<uint8_t *>(out);
    dst.base_bytes = dst.bytes = bytes;
    dst.kind = SUNXI_D12_MEM_READBACK;
    return src.bytes == bytes && dev->PvrBridge.CopyBuffer(dev->PvrCtx, &dst, &src) == 0;
}

bool WriteBuffer(GpuUmdDevice *dev, const SunxiD12BufView &dst, const void *data, UINT bytes)
{
    SunxiD12BufView src = {};
    src.base = static_cast<uint8_t *>(const_cast<void *>(data));
    src.base_bytes = src.bytes = bytes;
    src.kind = SUNXI_D12_MEM_INLINE;
    return dst.bytes >= bytes && dev->PvrBridge.CopyBuffer(dev->PvrCtx, &dst, &src) == 0;
}

void ExecuteResolveOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    SunxiD12ResolveDesc d = {};
    d.dst = TextureOf(op.Dst);
    d.src = TextureOf(op.Src);
    d.dst_subresource = op.DstSubres;
    d.src_subresource = op.SrcSubres;
    d.dst_x = op.DstX;
    d.dst_y = op.DstY;
    d.src_x = op.SrcX;
    d.src_y = op.SrcY;
    d.width = op.Width;
    d.height = op.Height;
    d.dxgi_format = static_cast<UINT32>(op.ClearFmt);
    const int rc = dev->PvrBridge.Resolve(dev->PvrCtx, &d);
    if (rc) TraceFmt(L"sunxi_gpu_d3d12: resolve %ux%u rc=%d", d.width, d.height, rc);
}

/* One command of an indirect buffer: its arguments change a copy of the operation. */
static void ExecuteIndirectCommand(GpuUmdDevice *dev, const GpuUmdCommandSignature *sig, GpuUmdRecordedOp *sub, const BYTE *p)
{
    for (UINT i = 0u; i < sig->NumArgs; ++i) {
        const auto &a = sig->Args[i];
        switch (a.Type) {
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            if (a.VertexBuffer.Slot < SUNXI_D12_MAX_VBS) {
                memcpy(&sub->Vbs[a.VertexBuffer.Slot], p, sizeof(D3D12DDI_VERTEX_BUFFER_VIEW));
                if (a.VertexBuffer.Slot >= sub->NumVbs) sub->NumVbs = a.VertexBuffer.Slot + 1u;
            }
            p += sizeof(D3D12DDI_VERTEX_BUFFER_VIEW);
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
            memcpy(&sub->Ib, p, sizeof(sub->Ib));
            sub->HasIb = sub->Ib.BufferLocation && sub->Ib.SizeInBytes;
            p += sizeof(sub->Ib);
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT:
            if (a.Constant.RootParameterIndex < kMaxRootParams &&
                a.Constant.DestOffsetIn32BitValues + a.Constant.Num32BitValuesToSet <= kMaxRootConstDwords) {
                auto &ra = sub->RootArgs[a.Constant.RootParameterIndex];
                ra.Kind = GpuUmdRootArgState::ArgConstants;
                memcpy(&ra.Consts[a.Constant.DestOffsetIn32BitValues], p, a.Constant.Num32BitValuesToSet * 4u);
            }
            p += a.Constant.Num32BitValuesToSet * 4u;
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
            const UINT rp = (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW) ? a.ConstantBufferView.RootParameterIndex
                : (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW) ? a.ShaderResourceView.RootParameterIndex
                : a.UnorderedAccessView.RootParameterIndex;
            if (rp < kMaxRootParams) {
                sub->RootArgs[rp].Kind = GpuUmdRootArgState::ArgGpuVa;
                memcpy(&sub->RootArgs[rp].PtrOrVa, p, sizeof(UINT64));
            }
            p += sizeof(UINT64);
            break;
        }
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW: {
            D3D12DDI_DRAW_ARGUMENTS da;
            memcpy(&da, p, sizeof(da));
            sub->Indexed = false;
            sub->Count = da.VertexCountPerInstance;
            sub->InstanceCount = da.InstanceCount;
            sub->Start = da.StartVertexLocation;
            sub->BaseVertex = 0;
            sub->StartInstance = da.StartInstanceLocation;
            if (sub->Count && sub->InstanceCount) ExecuteDrawOp(dev, *sub);
            p += sizeof(da);
            break;
        }
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
            D3D12DDI_DRAW_INDEXED_ARGUMENTS da;
            memcpy(&da, p, sizeof(da));
            sub->Indexed = true;
            sub->Count = da.IndexCountPerInstance;
            sub->InstanceCount = da.InstanceCount;
            sub->Start = da.StartIndexLocation;
            sub->BaseVertex = da.BaseVertexLocation;
            sub->StartInstance = da.StartInstanceLocation;
            if (sub->Count && sub->InstanceCount) ExecuteDrawOp(dev, *sub);
            p += sizeof(da);
            break;
        }
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
            D3D12DDI_DISPATCH_ARGUMENTS da;
            memcpy(&da, p, sizeof(da));
            sub->Gx = da.ThreadGroupCountX;
            sub->Gy = da.ThreadGroupCountY;
            sub->Gz = da.ThreadGroupCountZ;
            if (sub->Gx && sub->Gy && sub->Gz) ExecuteDispatchOp(dev, *sub, nullptr);
            p += sizeof(da);
            break;
        }
        default:
            return;
        }
    }
}

void ExecuteIndirectOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    const GpuUmdCommandSignature *sig = op.CmdSig;
    UINT count = op.MaxIndirectCount;
    if (op.CountBuf) {
        UINT32 n = 0u;
        if (!ReadBuffer(dev, op.CountBuf, op.CountOffset, &n, sizeof(n))) return;
        if (n < count) count = n;
    }
    if (!count || !sig->ByteStride) return;
    /* A single dispatch: the GPU reads its arguments itself. */
    if (sig->NumArgs == 1u && op.IndirectDispatch && count == 1u) {
        const SunxiD12BufView args = BufferRange(op.Src, op.SrcOffset, sizeof(D3D12DDI_DISPATCH_ARGUMENTS));
        ExecuteDispatchOp(dev, op, &args);
        return;
    }
    /* The last command need not have the whole stride. */
    UINT last = 0u;
    for (UINT i = 0u; i < sig->NumArgs; ++i) {
        const auto &a = sig->Args[i];
        last += (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW) ? sizeof(D3D12DDI_DRAW_ARGUMENTS)
            : (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) ? sizeof(D3D12DDI_DRAW_INDEXED_ARGUMENTS)
            : (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH) ? sizeof(D3D12DDI_DISPATCH_ARGUMENTS)
            : (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW) ? sizeof(D3D12DDI_VERTEX_BUFFER_VIEW)
            : (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW) ? sizeof(D3D12DDI_INDEX_BUFFER_VIEW)
            : (a.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT) ? a.Constant.Num32BitValuesToSet * 4u
            : static_cast<UINT>(sizeof(UINT64));
    }
    const UINT64 bytes = static_cast<UINT64>(count - 1u) * sig->ByteStride + last;
    if (bytes > 64u * 1024u * 1024u) return;
    auto *args = static_cast<BYTE *>(malloc(static_cast<SIZE_T>(bytes)));
    auto *sub = static_cast<GpuUmdRecordedOp *>(malloc(sizeof(GpuUmdRecordedOp)));
    if (args && sub && ReadBuffer(dev, op.Src, op.SrcOffset, args, static_cast<UINT>(bytes))) {
        for (UINT i = 0u; i < count; ++i) {
            memcpy(sub, &op, sizeof(op));
            ExecuteIndirectCommand(dev, sig, sub, args + static_cast<SIZE_T>(i) * sig->ByteStride);
        }
    }
    free(sub);
    free(args);
}

} // namespace sunxi_d3d12

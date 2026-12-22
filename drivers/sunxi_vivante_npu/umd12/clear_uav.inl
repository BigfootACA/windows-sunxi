/* SPDX-License-Identifier: GPL-2.0-or-later */
// Record constants and a validated destination span. A descriptor may
// be overwritten before execution. Never retain a CPU descriptor pointer.
static uint32_t NormalizedByte(float f)
{
    if (!(f > 0)) return 0;
    if (f >= 1.f) return 255;
    const float scaled = f * 255.f;
    const uint32_t base = uint32_t(scaled);
    const float part = scaled - float(base);
    return base + uint32_t(part > 0.5f || (part == 0.5f && (base & 1u)));
}

static bool ClearFormat(const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 &view,
                        const void *values, bool floats, UINT &stride, UINT &period, UINT (&words)[4])
{
    const auto &b = view.Buffer;
    const auto *f = static_cast<const FLOAT *>(values);
    if (b.Flags == D3D12DDI_BUFFER_UAV_FLAG_RAW || b.StructureByteStride) {
        const bool raw = b.Flags == D3D12DDI_BUFFER_UAV_FLAG_RAW;
        if (raw ? (b.StructureByteStride || view.Format != DXGI_FORMAT_R32_TYPELESS) :
                  (b.Flags || view.Format != DXGI_FORMAT_UNKNOWN ||
                   b.StructureByteStride > 2048 || (b.StructureByteStride & 3))) return false;
        stride = raw ? 4u : b.StructureByteStride;
        period = 4;
        memcpy(words, values, 4);
        return true;
    }
    if (b.Flags) return false;
    UINT components = 1, width = 4;
    bool fp = false, normalized = false;
    switch (view.Format) {
    case DXGI_FORMAT_R32_FLOAT: fp = true; break;
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: break;
    case DXGI_FORMAT_R32G32_FLOAT: fp = true; components = 2; break;
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: components = 2; break;
    case DXGI_FORMAT_R32G32B32_FLOAT: fp = true; components = 3; break;
    case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: components = 3; break;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: fp = true; components = 4; break;
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: components = 4; break;
    case DXGI_FORMAT_R16_FLOAT: fp = true; width = 2; break;
    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT: width = 2; break;
    case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT: width = 1; break;
    case DXGI_FORMAT_R8_UNORM: normalized = true; width = 1; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM: normalized = true; width = 1; components = 4; break;
    default: return false;
    }
    if (floats != (fp || normalized)) return false;
    period = stride = components * width;
    if (normalized) {
        for (UINT i = 0; i < components; ++i) words[0] |= NormalizedByte(f[i]) << (8*i);
    } else if (fp && width == 2) {
        words[0] = sunxi::ToHalf(f[0]);
    } else {
        // Integer clears keep the low bits of each component.
        memcpy(words,values,period);
    }
    return true;
}

static bool RecordUavClear(NpuUmdCommandList *cl, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
                           D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE resource,
                           const void *values, bool floats, UINT count, const D3D12DDI_RECT *rects)
{
    using View = D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002;
    static_assert(sizeof(View) <= kDescriptorSizeBytes, "UAV descriptor must fit");
    if (!cl || !cl->Device || !cl->Device->Adapter || !values || !cpu.ptr || !gpu.ptr ||
        (count && !rects) || !(cl->Device->Adapter->Info.Capabilities & SUNXI_NPU_CAP_ORDERED_FILL))
        return false;
    View view;
    memcpy(&view,reinterpret_cast<const void *>(cpu.ptr),sizeof(view));
    if (view.ResourceDimension != D3D12DDI_RD_BUFFER ||
        view.hDrvResource.pDrvPrivate != resource.pDrvPrivate) return false;
    const auto *r = static_cast<const NpuUmdHeapResource *>(resource.pDrvPrivate);
    UINT pattern[4] = {}, period = 0, stride = 0;
    if (!r || r->Device != cl->Device || !SunxiGpuRange(r->GpuVa,r->SizeBytes) ||
        !ClearFormat(view,values,floats,stride,period,pattern)) return false;
    const auto &b = view.Buffer;
    if (!b.NumElements || b.FirstElement > r->SizeBytes / stride ||
        b.NumElements > r->SizeBytes / stride - b.FirstElement ||
        UINT64(b.NumElements) * stride > SUNXI_GPU_MAX_BYTES) return false;
    const UINT spans = count ? count : 1u;
    if (spans > kMaxCmdListOps - cl->OpCount) return false;
    const UINT64 start = r->GpuVa + b.FirstElement*stride;
    for (UINT i = 0; i < spans; ++i) {
        UINT x = 0, end = b.NumElements;
        if (count) {
            const auto &rect = rects[i];
            if (rect.top > 0 || rect.bottom <= 0 || rect.right <= 0) continue;
            if (rect.left > 0) x = UINT(rect.left);
            if (UINT(rect.right) < end) end = UINT(rect.right);
            if (x >= end) continue;
        }
        auto &op = cl->Ops[cl->OpCount++];
        op = {};
        op.OpKind = NpuUmdRecordedOp::OpFillBuffer;
        op.DstVa = start + UINT64(x)*stride;
        op.SizeBytes = UINT64(end-x)*stride;
        op.Period = period;
        memcpy(op.Pattern,pattern,sizeof(pattern));
    }
    return true;
}

static VOID APIENTRY ClClearUavUint(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE r, CONST UINT values[4],
    UINT count, CONST D3D12DDI_RECT *rects)
{
    auto *cl = static_cast<NpuUmdCommandList *>(h.pDrvPrivate);
    if (cl && !RecordUavClear(cl,gpu,cpu,r,values,false,count,rects)) ReportUnsupported(cl->Device);
}

static VOID APIENTRY ClClearUavFloat(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE r, CONST FLOAT values[4],
    UINT count, CONST D3D12DDI_RECT *rects)
{
    auto *cl = static_cast<NpuUmdCommandList *>(h.pDrvPrivate);
    if (cl && !RecordUavClear(cl,gpu,cpu,r,values,true,count,rects)) ReportUnsupported(cl->Device);
}

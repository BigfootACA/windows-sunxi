/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_device_pso.cpp - Device pipeline state, shader compilation, root signatures,
 * pipeline libraries, state objects, shader cache control, and meta commands.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static UINT64 ComputeSelfDriverStamp()
{
    HMODULE selfMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ComputeSelfDriverStamp), &selfMod) && selfMod) {
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(selfMod);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(
                reinterpret_cast<const BYTE *>(selfMod) + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                return (static_cast<UINT64>(nt->FileHeader.TimeDateStamp) << 32) |
                       static_cast<UINT64>(nt->OptionalHeader.SizeOfImage);
            }
        }
    }
    return 0x5358504C00000001ULL;
}

static UINT64 Fnv1a64Update(UINT64 h, const void *data, SIZE_T len)
{
    const auto *p = static_cast<const BYTE *>(data);
    for (SIZE_T i = 0; i < len; ++i) {
        h ^= static_cast<UINT64>(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

static UINT32 Crc32Bytes(const void *data, SIZE_T len)
{
    const auto *p = static_cast<const BYTE *>(data);
    UINT32 crc = 0xFFFFFFFFu;
    for (SIZE_T i = 0; i < len; ++i) {
        crc ^= static_cast<UINT32>(p[i]);
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

SIZE_T APIENTRY DdiCalcElemLayoutSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *)
{
    return sizeof(GpuUmdElemLayout);
}
VOID APIENTRY DdiCreateElemLayout(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *pArgs, D3D12DDI_HELEMENTLAYOUT hLayout)
{
    auto *el = static_cast<GpuUmdElemLayout *>(hLayout.pDrvPrivate);
    if (!el) return;
    memset(el, 0, sizeof(*el));
    if (!pArgs || !pArgs->pVertexElements) return;
    UINT slotOff[SUNXI_D12_MAX_VBS] = {};
    const UINT n = (pArgs->NumElements < SUNXI_D12_MAX_ELEMS) ? pArgs->NumElements : SUNXI_D12_MAX_ELEMS;
    el->NumElems = n;
    for (UINT i = 0u; i < n; ++i) {
        const auto &src = pArgs->pVertexElements[i];
        auto &dst = el->Elems[i];
        dst.input_slot = src.InputSlot;
        UINT off = src.AlignedByteOffset;
        if (off == 0xFFFFFFFFu && src.InputSlot < SUNXI_D12_MAX_VBS) {
            off = slotOff[src.InputSlot];
        }
        dst.aligned_byte_offset = off;
        if (src.InputSlot < SUNXI_D12_MAX_VBS) {
            slotOff[src.InputSlot] = off + BytesPerPixel(src.Format);
        }
        dst.dxgi_format = static_cast<UINT32>(src.Format);
        dst.input_register = src.InputRegister;
        dst.per_instance = (src.InputSlotClass == D3D12DDI_INPUT_CLASSIFICIATION_PER_INSTANCE_DATA) ? 1u : 0u;
        dst.instance_step_rate = (src.InputSlotClass == D3D12DDI_INPUT_CLASSIFICIATION_PER_INSTANCE_DATA)
            ? src.InstanceDataStepRate : 0u;
    }
}
VOID APIENTRY DdiDestroyElemLayout(D3D12DDI_HDEVICE, D3D12DDI_HELEMENTLAYOUT) {}

SIZE_T APIENTRY DdiCalcBlendSize(D3D12DDI_HDEVICE, CONST D3D12DDI_BLEND_DESC_0010 *)
{
    return sizeof(GpuUmdBlendState);
}
VOID APIENTRY DdiCreateBlend(
    D3D12DDI_HDEVICE, CONST D3D12DDI_BLEND_DESC_0010 *pDesc, D3D12DDI_HBLENDSTATE hBlend)
{
    auto *bs = static_cast<GpuUmdBlendState *>(hBlend.pDrvPrivate);
    if (!bs) return;
    memset(bs, 0, sizeof(*bs));
    for (auto &rt : bs->Rts) rt.write_mask = 0xFu;
    if (!pDesc) return;
    bs->AlphaToCoverageEnable = pDesc->AlphaToCoverageEnable ? 1u : 0u;
    bs->IndependentBlendEnable = pDesc->IndependentBlendEnable ? 1u : 0u;
    bs->LogicOpEnable = pDesc->RenderTarget[0].LogicOpEnable ? 1u : 0u;
    bs->LogicOp = static_cast<UINT32>(pDesc->RenderTarget[0].LogicOp);
    for (UINT i = 0u; i < SUNXI_D12_MAX_RTVS; ++i) {
        const auto &rt = pDesc->RenderTarget[pDesc->IndependentBlendEnable ? i : 0u];
        bs->Rts[i].blend_enable = rt.BlendEnable ? 1u : 0u;
        bs->Rts[i].src_blend = static_cast<UINT32>(rt.SrcBlend);
        bs->Rts[i].dst_blend = static_cast<UINT32>(rt.DestBlend);
        bs->Rts[i].blend_op = static_cast<UINT32>(rt.BlendOp);
        bs->Rts[i].src_blend_alpha = static_cast<UINT32>(rt.SrcBlendAlpha);
        bs->Rts[i].dst_blend_alpha = static_cast<UINT32>(rt.DestBlendAlpha);
        bs->Rts[i].blend_op_alpha = static_cast<UINT32>(rt.BlendOpAlpha);
        bs->Rts[i].write_mask = static_cast<UINT32>(rt.RenderTargetWriteMask) & 0xFu; /* 0: writes nothing */
    }
}
VOID APIENTRY DdiDestroyBlend(D3D12DDI_HDEVICE, D3D12DDI_HBLENDSTATE) {}

SIZE_T APIENTRY DdiCalcDsSize(D3D12DDI_HDEVICE, CONST D3D12DDI_DEPTH_STENCIL_DESC_0025 *)
{
    return sizeof(GpuUmdDsState);
}
VOID APIENTRY DdiCreateDs(
    D3D12DDI_HDEVICE, CONST D3D12DDI_DEPTH_STENCIL_DESC_0025 *pDesc, D3D12DDI_HDEPTHSTENCILSTATE hDs)
{
    auto *ds = static_cast<GpuUmdDsState *>(hDs.pDrvPrivate);
    if (!ds) return;
    memset(ds, 0, sizeof(*ds));
    if (pDesc) {
        ds->DepthEnable = pDesc->DepthEnable ? 1u : 0u;
        ds->DepthWrite = (pDesc->DepthWriteMask != D3D12DDI_DEPTH_WRITE_MASK_ZERO) ? 1u : 0u;
        ds->DepthFunc = static_cast<UINT32>(pDesc->DepthFunc);
        ds->StencilEnable = pDesc->StencilEnable ? 1u : 0u;
        ds->FrontEnable = pDesc->FrontEnable ? 1u : 0u;
        ds->BackEnable = pDesc->BackEnable ? 1u : 0u;
        ds->StencilReadMask = pDesc->StencilReadMask;
        ds->StencilWriteMask = pDesc->StencilWriteMask;
        ds->FrontFace.fail_op = static_cast<UINT32>(pDesc->FrontFace.StencilFailOp);
        ds->FrontFace.depth_fail_op = static_cast<UINT32>(pDesc->FrontFace.StencilDepthFailOp);
        ds->FrontFace.pass_op = static_cast<UINT32>(pDesc->FrontFace.StencilPassOp);
        ds->FrontFace.func = static_cast<UINT32>(pDesc->FrontFace.StencilFunc);
        ds->BackFace.fail_op = static_cast<UINT32>(pDesc->BackFace.StencilFailOp);
        ds->BackFace.depth_fail_op = static_cast<UINT32>(pDesc->BackFace.StencilDepthFailOp);
        ds->BackFace.pass_op = static_cast<UINT32>(pDesc->BackFace.StencilPassOp);
        ds->BackFace.func = static_cast<UINT32>(pDesc->BackFace.StencilFunc);
    }
}
SIZE_T APIENTRY DdiCalcDsSize0095(D3D12DDI_HDEVICE, CONST D3D12DDI_DEPTH_STENCIL_DESC_0095 *)
{
    return sizeof(GpuUmdDsState);
}
VOID APIENTRY DdiCreateDs0095(
    D3D12DDI_HDEVICE, CONST D3D12DDI_DEPTH_STENCIL_DESC_0095 *pDesc, D3D12DDI_HDEPTHSTENCILSTATE hDs)
{
    auto *ds = static_cast<GpuUmdDsState *>(hDs.pDrvPrivate);
    if (!ds) return;
    memset(ds, 0, sizeof(*ds));
    if (pDesc) {
        ds->DepthEnable = pDesc->DepthEnable ? 1u : 0u;
        ds->DepthWrite = (pDesc->DepthWriteMask != D3D12DDI_DEPTH_WRITE_MASK_ZERO) ? 1u : 0u;
        ds->DepthFunc = static_cast<UINT32>(pDesc->DepthFunc);
        ds->StencilEnable = pDesc->StencilEnable ? 1u : 0u;
        ds->FrontEnable = pDesc->FrontEnable ? 1u : 0u;
        ds->BackEnable = pDesc->BackEnable ? 1u : 0u;
        ds->StencilReadMask = pDesc->FrontFaceStencilReadMask;
        ds->StencilWriteMask = pDesc->FrontFaceStencilWriteMask;
        ds->FrontFace.fail_op = static_cast<UINT32>(pDesc->FrontFace.StencilFailOp);
        ds->FrontFace.depth_fail_op = static_cast<UINT32>(pDesc->FrontFace.StencilDepthFailOp);
        ds->FrontFace.pass_op = static_cast<UINT32>(pDesc->FrontFace.StencilPassOp);
        ds->FrontFace.func = static_cast<UINT32>(pDesc->FrontFace.StencilFunc);
        ds->BackFace.fail_op = static_cast<UINT32>(pDesc->BackFace.StencilFailOp);
        ds->BackFace.depth_fail_op = static_cast<UINT32>(pDesc->BackFace.StencilDepthFailOp);
        ds->BackFace.pass_op = static_cast<UINT32>(pDesc->BackFace.StencilPassOp);
        ds->BackFace.func = static_cast<UINT32>(pDesc->BackFace.StencilFunc);
    }
}
VOID APIENTRY DdiDestroyDs(D3D12DDI_HDEVICE, D3D12DDI_HDEPTHSTENCILSTATE) {}

SIZE_T APIENTRY DdiCalcRastSize(D3D12DDI_HDEVICE, CONST D3D12DDI_RASTERIZER_DESC_0010 *)
{
    return sizeof(GpuUmdRastState);
}
VOID APIENTRY DdiCreateRast(
    D3D12DDI_HDEVICE, CONST D3D12DDI_RASTERIZER_DESC_0010 *pDesc, D3D12DDI_HRASTERIZERSTATE hRast)
{
    auto *rs = static_cast<GpuUmdRastState *>(hRast.pDrvPrivate);
    if (!rs) return;
    memset(rs, 0, sizeof(*rs));
    rs->FillMode = 3u; /* SOLID */
    if (pDesc) {
        rs->FillMode = static_cast<UINT32>(pDesc->FillMode);
        rs->CullMode = static_cast<UINT32>(pDesc->CullMode);
        rs->FrontCcw = pDesc->FrontCounterClockwise ? 1u : 0u;
        rs->DepthBias = static_cast<FLOAT>(pDesc->DepthBias);
        rs->DepthBiasClamp = pDesc->DepthBiasClamp;
        rs->SlopeScaledDepthBias = pDesc->SlopeScaledDepthBias;
        rs->DepthClipDisable = pDesc->DepthClipEnable ? 0u : 1u;
    }
}
SIZE_T APIENTRY DdiCalcRastSize0099(D3D12DDI_HDEVICE, CONST D3D12DDI_RASTERIZER_DESC_0099 *)
{
    return sizeof(GpuUmdRastState);
}
VOID APIENTRY DdiCreateRast0099(
    D3D12DDI_HDEVICE, CONST D3D12DDI_RASTERIZER_DESC_0099 *pDesc, D3D12DDI_HRASTERIZERSTATE hRast)
{
    auto *rs = static_cast<GpuUmdRastState *>(hRast.pDrvPrivate);
    if (!rs) return;
    memset(rs, 0, sizeof(*rs));
    rs->FillMode = 3u; /* SOLID */
    if (pDesc) {
        rs->FillMode = static_cast<UINT32>(pDesc->FillMode);
        rs->CullMode = static_cast<UINT32>(pDesc->CullMode);
        rs->FrontCcw = pDesc->FrontCounterClockwise ? 1u : 0u;
        rs->DepthBias = pDesc->DepthBias;
        rs->DepthBiasClamp = pDesc->DepthBiasClamp;
        rs->SlopeScaledDepthBias = pDesc->SlopeScaledDepthBias;
        rs->DepthClipDisable = pDesc->DepthClipEnable ? 0u : 1u;
    }
}
VOID APIENTRY DdiDestroyRast(D3D12DDI_HDEVICE, D3D12DDI_HRASTERIZERSTATE) {}

SIZE_T APIENTRY DdiCalcShaderSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SHADER_0026 *)
{
    return sizeof(GpuUmdShader);
}
static VOID CreateStageShader(
    D3D12DDI_HDEVICE hDev, UINT32 stage, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh,
    const SunxiD12SoDesc *so = nullptr)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *sh = static_cast<GpuUmdShader *>(hSh.pDrvPrivate);
    if (!sh) return;
    memset(sh, 0, sizeof(*sh));
    sh->Device = dev;
    sh->Stage = stage;
    if (!dev || !dev->PvrCtx || !dev->PvrBridge.CompileShader || !pArgs || !pArgs->pShaderCode) return;

    const UINT32 *code = reinterpret_cast<const UINT32 *>(pArgs->pShaderCode);
    const UINT32 codeBytes = (code[0] == 0x43425844u /* 'DXBC' */) ? code[6] : (code[1] * 4u);
    UINT64 h = 14695981039346656037ULL;
    h = Fnv1a64Update(h, &stage, sizeof(stage));
    h = Fnv1a64Update(h, code, codeBytes);
    sh->CodeHash = h;
    SunxiPvrD12SigEntry ins[64] = {};
    SunxiPvrD12SigEntry outs[64] = {};
    UINT32 numIn = 0u, numOut = 0u;
    if (stage == SUNXI_D12_STAGE_HS || stage == SUNXI_D12_STAGE_DS) {
        if (pArgs->IOSignatures.Tessellation) {
            const auto *s = pArgs->IOSignatures.Tessellation;
            if (s->pInputSignature) {
                const UINT32 n = (s->NumInputSignatureEntries < 32u) ? s->NumInputSignatureEntries : 32u;
                for (UINT32 i = 0u; i < n; ++i) {
                    ins[numIn].system_value = static_cast<UINT32>(s->pInputSignature[i].SystemValue);
                    ins[numIn].reg = s->pInputSignature[i].Register;
                    ins[numIn].mask = s->pInputSignature[i].Mask;
                    ins[numIn].is_patch_const = 0u;
                    ++numIn;
                }
            }
            if (s->pOutputSignature) {
                const UINT32 n = (s->NumOutputSignatureEntries < 32u) ? s->NumOutputSignatureEntries : 32u;
                for (UINT32 i = 0u; i < n; ++i) {
                    outs[numOut].system_value = static_cast<UINT32>(s->pOutputSignature[i].SystemValue);
                    outs[numOut].reg = s->pOutputSignature[i].Register;
                    outs[numOut].mask = s->pOutputSignature[i].Mask;
                    outs[numOut].is_patch_const = 0u;
                    ++numOut;
                }
            }
            if (s->pPatchConstantSignature) {
                const UINT32 n = (s->NumPatchConstantSignatureEntries < 32u) ? s->NumPatchConstantSignatureEntries : 32u;
                for (UINT32 i = 0u; i < n; ++i) {
                    SunxiPvrD12SigEntry pe = {};
                    pe.system_value = static_cast<UINT32>(s->pPatchConstantSignature[i].SystemValue);
                    pe.reg = s->pPatchConstantSignature[i].Register;
                    pe.mask = s->pPatchConstantSignature[i].Mask;
                    pe.is_patch_const = 1u;
                    if (stage == SUNXI_D12_STAGE_HS && numOut < 64u) outs[numOut++] = pe;
                    else if (stage == SUNXI_D12_STAGE_DS && numIn < 64u) ins[numIn++] = pe;
                }
            }
        }
    } else if (pArgs->IOSignatures.Standard) {
        const auto *s = pArgs->IOSignatures.Standard;
        if (s->pInputSignature) {
            numIn = (s->NumInputSignatureEntries < 32u) ? s->NumInputSignatureEntries : 32u;
            for (UINT32 i = 0u; i < numIn; ++i) {
                ins[i].system_value = static_cast<UINT32>(s->pInputSignature[i].SystemValue);
                ins[i].reg = s->pInputSignature[i].Register;
                ins[i].mask = s->pInputSignature[i].Mask;
            }
        }
        if (s->pOutputSignature) {
            numOut = (s->NumOutputSignatureEntries < 32u) ? s->NumOutputSignatureEntries : 32u;
            for (UINT32 i = 0u; i < numOut; ++i) {
                outs[i].system_value = static_cast<UINT32>(s->pOutputSignature[i].SystemValue);
                outs[i].reg = s->pOutputSignature[i].Register;
                outs[i].mask = s->pOutputSignature[i].Mask;
            }
        }
    }
    char err[256] = {};
    int rc = dev->PvrBridge.CompileShader(
        dev->PvrCtx, stage, code, codeBytes,
        numIn ? ins : nullptr, numIn,
        numOut ? outs : nullptr, numOut,
        so, &sh->PvrShader, err, sizeof(err));
    if (rc != 0) {
        TraceFmt(L"sunxi_gpu_d3d12: CompileShader stage=%u bytes=%u rc=%d err=%hs", stage, codeBytes, rc, err);
    } else {
        TraceFmt(L"sunxi_gpu_d3d12: CompileShader stage=%u bytes=%u OK -> %p", stage, codeBytes, sh->PvrShader);
    }
}
VOID APIENTRY DdiCreateVertexShader(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    CreateStageShader(hDev, SUNXI_D12_STAGE_VS, pArgs, hSh);
}
VOID APIENTRY DdiCreatePixelShader(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    CreateStageShader(hDev, SUNXI_D12_STAGE_PS, pArgs, hSh);
}
VOID APIENTRY DdiCreateComputeShader(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    CreateStageShader(hDev, SUNXI_D12_STAGE_CS, pArgs, hSh);
}
VOID APIENTRY DdiCreateGeometryShader(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    CreateStageShader(hDev, SUNXI_D12_STAGE_GS, pArgs, hSh);
}
VOID APIENTRY DdiCreateHullShader(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    CreateStageShader(hDev, SUNXI_D12_STAGE_HS, pArgs, hSh);
}
VOID APIENTRY DdiCreateDomainShader(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_SHADER_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    CreateStageShader(hDev, SUNXI_D12_STAGE_DS, pArgs, hSh);
}
VOID APIENTRY DdiCreateStubShader(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER hSh)
{
    if (hSh.pDrvPrivate) memset(hSh.pDrvPrivate, 0, sizeof(GpuUmdShader));
}
SIZE_T APIENTRY DdiCalcGsSoSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *) { return sizeof(GpuUmdShader); }
VOID   APIENTRY DdiCreateGsSo(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *pArgs, D3D12DDI_HSHADER hSh)
{
    if (!pArgs) {
        if (hSh.pDrvPrivate) memset(hSh.pDrvPrivate, 0, sizeof(GpuUmdShader));
        return;
    }
    SunxiD12SoEntry entries[128] = {};
    SunxiD12SoDesc so = {};
    so.entries = entries;
    so.num_entries = (pArgs->NumEntries < _countof(entries)) ? pArgs->NumEntries : static_cast<UINT>(_countof(entries));
    for (UINT i = 0u; i < so.num_entries; ++i) {
        const auto &e = pArgs->pOutputStreamDecl[i];
        entries[i] = { e.Stream, e.OutputSlot, e.RegisterIndex, e.RegisterMask };
    }
    so.num_strides = (pArgs->NumStrides < SUNXI_D12_MAX_SO) ? pArgs->NumStrides : SUNXI_D12_MAX_SO;
    for (UINT i = 0u; i < so.num_strides; ++i) so.strides[i] = pArgs->BufferStridesInBytes[i];
    so.rasterized_stream = pArgs->RasterizedStream;
    CreateStageShader(hDev, SUNXI_D12_STAGE_GS, &pArgs->CreateShader, hSh, &so);
    auto *sh = static_cast<GpuUmdShader *>(hSh.pDrvPrivate);
    if (sh && !pArgs->CreateShader.pShaderCode) {
        /* No code: the pipeline streams what its vertex (or domain) shader puts out. */
        sh->SoEntries = static_cast<SunxiD12SoEntry *>(malloc(sizeof(SunxiD12SoEntry) * (so.num_entries + 1u)));
        if (sh->SoEntries) {
            memcpy(sh->SoEntries, entries, sizeof(SunxiD12SoEntry) * so.num_entries);
            sh->So = so;
            sh->So.entries = sh->SoEntries;
        }
    }
}
VOID APIENTRY DdiDestroyShader(D3D12DDI_HDEVICE, D3D12DDI_HSHADER hSh)
{
    auto *sh = static_cast<GpuUmdShader *>(hSh.pDrvPrivate);
    if (sh && sh->PvrShader && sh->Device && sh->Device->PvrCtx && sh->Device->PvrBridge.DestroyShader) {
        sh->Device->PvrBridge.DestroyShader(sh->Device->PvrCtx, sh->PvrShader);
        sh->PvrShader = nullptr;
    }
    if (sh) {
        free(sh->SoEntries);
        sh->SoEntries = nullptr;
    }
}

SIZE_T APIENTRY DdiCalcPsoSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *)
{
    return sizeof(GpuUmdPso);
}
SIZE_T APIENTRY DdiCalcPsoSize0075(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *)
{
    return sizeof(GpuUmdPso);
}
SIZE_T APIENTRY DdiCalcPsoSize0099(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *)
{
    return sizeof(GpuUmdPso);
}
template <typename CreatePsoT>
static HRESULT DdiCreatePsoImpl(CONST CreatePsoT *pArgs, D3D12DDI_HPIPELINESTATE hPso)
{
    auto *pso = static_cast<GpuUmdPso *>(hPso.pDrvPrivate);
    if (!pso) return E_INVALIDARG;
    memset(pso, 0, sizeof(*pso));
    if (pArgs) {
        pso->Vs = static_cast<GpuUmdShader *>(pArgs->hVertexShader.pDrvPrivate);
        pso->Ps = static_cast<GpuUmdShader *>(pArgs->hPixelShader.pDrvPrivate);
        pso->Cs = static_cast<GpuUmdShader *>(pArgs->hComputeShader.pDrvPrivate);
        pso->Gs = static_cast<GpuUmdShader *>(pArgs->hGeometryShader.pDrvPrivate);
        pso->Hs = static_cast<GpuUmdShader *>(pArgs->hHullShader.pDrvPrivate);
        pso->DsSh = static_cast<GpuUmdShader *>(pArgs->hDomainShader.pDrvPrivate);
        pso->RootSig = static_cast<GpuUmdRootSig *>(pArgs->hRootSignature.pDrvPrivate);
        if (pso->Gs && pso->Gs->SoEntries && !pso->Gs->PvrShader && pso->Vs && pso->Vs->PvrShader) {
            GpuUmdDevice *dev = pso->Gs->Device;
            dev->PvrBridge.VertexStreamOut(dev->PvrCtx, pso->Vs->PvrShader, &pso->Gs->So, &pso->Gs->PvrShader);
        }
        pso->ElemLayout = static_cast<GpuUmdElemLayout *>(pArgs->hElementLayout.pDrvPrivate);
        pso->Blend = static_cast<GpuUmdBlendState *>(pArgs->hBlendState.pDrvPrivate);
        pso->Ds = static_cast<GpuUmdDsState *>(pArgs->hDepthStencilState.pDrvPrivate);
        pso->Rast = static_cast<GpuUmdRastState *>(pArgs->hRasterizerState.pDrvPrivate);
        pso->NumRtvs = (pArgs->NumRenderTargets <= 8u) ? pArgs->NumRenderTargets : 8u;
        for (UINT i = 0u; i < pso->NumRtvs; ++i) pso->RtvFormats[i] = pArgs->RTVFormats[i];
        pso->DsvFormat = pArgs->DSVFormat;
        pso->SampleCount = (pArgs->SampleDesc.Count > 1u) ? pArgs->SampleDesc.Count : 1u;
        pso->SampleMask = pArgs->SampleMask;
        pso->StripCut = (pArgs->IBStripCutValue == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF) ? 0xFFFFu
            : (pArgs->IBStripCutValue == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF) ? 0xFFFFFFFFu : 0u;
    }
    return S_OK;
}
HRESULT APIENTRY DdiCreatePso(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *pArgs,
    D3D12DDI_HPIPELINESTATE hPso, D3D12DDI_HRTPIPELINESTATE)
{
    return DdiCreatePsoImpl(pArgs, hPso);
}
HRESULT APIENTRY DdiCreatePso0075(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *pArgs,
    D3D12DDI_HPIPELINESTATE hPso, D3D12DDI_HRTPIPELINESTATE)
{
    return DdiCreatePsoImpl(pArgs, hPso);
}
HRESULT APIENTRY DdiCreatePso0099(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *pArgs,
    D3D12DDI_HPIPELINESTATE hPso, D3D12DDI_HRTPIPELINESTATE)
{
    return DdiCreatePsoImpl(pArgs, hPso);
}
VOID APIENTRY DdiDestroyPso(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINESTATE) {}

SIZE_T APIENTRY DdiCalcRootSigSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *)
{
    return sizeof(GpuUmdRootSig);
}
SIZE_T APIENTRY DdiCalcRootSigSize0100(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *)
{
    return sizeof(GpuUmdRootSig);
}
template <typename RootSigT>
static HRESULT DdiCreateRootSigImpl(CONST RootSigT *src, D3D12DDI_HROOTSIGNATURE hRs)
{
    auto *rs = static_cast<GpuUmdRootSig *>(hRs.pDrvPrivate);
    if (!rs) return E_INVALIDARG;
    memset(rs, 0, sizeof(*rs));
    if (!src) return S_OK;
    rs->Flags = static_cast<UINT32>(src->Flags);
    const UINT n = (src->NumParameters < kMaxRootParams) ? src->NumParameters : kMaxRootParams;
    rs->NumParams = n;
    for (UINT i = 0u; i < n; ++i) {
        const auto &sp = src->pRootParameters[i];
        auto &dp = rs->Params[i];
        dp.Type = sp.ParameterType;
        dp.Visibility = static_cast<UINT32>(sp.ShaderVisibility);
        if (sp.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            dp.ShaderReg = sp.Constants.ShaderRegister;
            dp.RegSpace = sp.Constants.RegisterSpace;
            dp.Num32BitValues = sp.Constants.Num32BitValues;
        } else if (sp.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_CBV ||
                   sp.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_SRV ||
                   sp.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_UAV) {
            dp.ShaderReg = sp.Descriptor.ShaderRegister;
            dp.RegSpace = sp.Descriptor.RegisterSpace;
            dp.DescFlags = static_cast<UINT32>(sp.Descriptor.Flags);
        } else if (sp.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            const UINT nr = (sp.DescriptorTable.NumDescriptorRanges < kMaxRootRanges)
                ? sp.DescriptorTable.NumDescriptorRanges : kMaxRootRanges;
            dp.NumRanges = nr;
            UINT runningOff = 0u;
            for (UINT r = 0u; r < nr; ++r) {
                const auto &sr = sp.DescriptorTable.pDescriptorRanges[r];
                auto &dr = dp.Ranges[r];
                dr.RangeType = sr.RangeType;
                dr.NumDescriptors = sr.NumDescriptors;
                dr.BaseReg = sr.BaseShaderRegister;
                dr.RegSpace = sr.RegisterSpace;
                dr.RangeFlags = static_cast<UINT32>(sr.Flags);
                UINT off = (sr.OffsetInDescriptorsFromTableStart == 0xFFFFFFFFu)
                    ? runningOff : sr.OffsetInDescriptorsFromTableStart;
                dr.TableOffset = off;
                runningOff = (sr.NumDescriptors == 0xFFFFFFFFu) ? 0xFFFFFFFFu : (off + sr.NumDescriptors);
            }
        }
    }
    if (src->pStaticSamplers && src->NumStaticSamplers > 0u) {
        const UINT ns = (src->NumStaticSamplers < SUNXI_D12_MAX_STATIC_SAMPLERS)
            ? src->NumStaticSamplers : SUNXI_D12_MAX_STATIC_SAMPLERS;
        rs->NumStaticSamplers = ns;
        for (UINT s = 0u; s < ns; ++s) {
            const auto &ss = src->pStaticSamplers[s];
            auto &ds = rs->StaticSamplers[s];
            ds.slot = ss.ShaderRegister;
            rs->StaticSpace[s] = ss.RegisterSpace;
            rs->StaticVisibility[s] = static_cast<UINT32>(ss.ShaderVisibility);
            ds.filter = static_cast<UINT32>(ss.Filter);
            ds.addr_u = static_cast<UINT32>(ss.AddressU);
            ds.addr_v = static_cast<UINT32>(ss.AddressV);
            ds.addr_w = static_cast<UINT32>(ss.AddressW);
            ds.max_aniso = ss.MaxAnisotropy;
            ds.compare_func = static_cast<UINT32>(ss.ComparisonFunc);
            ds.has_lod_range = 1u;
            ds.mip_lod_bias = ss.MipLODBias;
            ds.min_lod = ss.MinLOD;
            ds.max_lod = ss.MaxLOD;
            if (ss.BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_BLACK) {
                ds.border_color[0] = 0.0f; ds.border_color[1] = 0.0f;
                ds.border_color[2] = 0.0f; ds.border_color[3] = 1.0f;
            } else if (ss.BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE) {
                ds.border_color[0] = 1.0f; ds.border_color[1] = 1.0f;
                ds.border_color[2] = 1.0f; ds.border_color[3] = 1.0f;
            } else {
                ds.border_color[0] = 0.0f; ds.border_color[1] = 0.0f;
                ds.border_color[2] = 0.0f; ds.border_color[3] = 0.0f;
            }
        }
    }
    return S_OK;
}
HRESULT APIENTRY DdiCreateRootSig(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *pArgs, D3D12DDI_HROOTSIGNATURE hRs)
{
    return DdiCreateRootSigImpl(pArgs ? pArgs->pRootSignature_1_1 : nullptr, hRs);
}
HRESULT APIENTRY DdiCreateRootSig0100(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *pArgs, D3D12DDI_HROOTSIGNATURE hRs)
{
    return DdiCreateRootSigImpl(pArgs ? pArgs->pRootSignature_1_2 : nullptr, hRs);
}
VOID APIENTRY DdiDestroyRootSig(D3D12DDI_HDEVICE, D3D12DDI_HROOTSIGNATURE) {}

/* DDI 0054..0080 stubs (Raytracing / VRS / SamplerFeedback / MeshShader / ShaderCache) */
SIZE_T APIENTRY DdiCalcStateObjectSize0054(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_STATE_OBJECT_0054 *)
{
    return sizeof(GpuUmdDummyObj);
}
HRESULT APIENTRY DdiCreateStateObject0054(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_STATE_OBJECT_0054 *,
    D3D12DDI_HSTATEOBJECT_0054, D3D12DDI_HRTSTATEOBJECT_0054)
{
    return DXGI_ERROR_UNSUPPORTED;
}
VOID APIENTRY DdiDestroyStateObject0054(D3D12DDI_HDEVICE, D3D12DDI_HSTATEOBJECT_0054) {}
VOID APIENTRY DdiGetRtPrebuildInfo0054(
    D3D12DDI_HDEVICE, CONST D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 *,
    _Out_ D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_0054 *pOut)
{
    if (pOut) memset(pOut, 0, sizeof(*pOut));
}
D3D12DDI_DRIVER_MATCHING_IDENTIFIER_STATUS APIENTRY DdiCheckDriverMatchingId0054(
    D3D12DDI_HDEVICE, D3D12DDI_SERIALIZED_DATA_TYPE,
    CONST D3D12DDI_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER_0054 *)
{
    return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
}
VOID *APIENTRY DdiGetShaderIdentifier0054(D3D12DDI_HSTATEOBJECT_0054, LPCWSTR) { return nullptr; }
UINT APIENTRY DdiGetShaderStackSize0054(D3D12DDI_HSTATEOBJECT_0054, LPCWSTR) { return 0u; }
UINT APIENTRY DdiGetPipelineStackSize0054(D3D12DDI_HSTATEOBJECT_0054) { return 0u; }
VOID APIENTRY DdiSetPipelineStackSize0054(D3D12DDI_HSTATEOBJECT_0054, UINT) {}
VOID APIENTRY DdiSetBackgroundProcessingMode0063(
    D3D12DDI_HDEVICE, D3D12DDI_BACKGROUND_PROCESSING_MODE_0062,
    D3D12DDI_MEASUREMENTS_ACTION_0062, _Out_ BOOL *pbFurther)
{
    if (pbFurther) *pbFurther = FALSE;
}
SIZE_T APIENTRY DdiCalcAddToStateObjectSize0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *)
{
    return sizeof(GpuUmdDummyObj);
}
HRESULT APIENTRY DdiAddToStateObject0072(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *,
    D3D12DDI_HSTATEOBJECT_0054, D3D12DDI_HRTSTATEOBJECT_0054)
{
    return DXGI_ERROR_UNSUPPORTED;
}
VOID APIENTRY DdiCreateSamplerFeedbackUav0075(
    D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE, D3D12DDI_HRESOURCE, D3D12DDI_CPU_DESCRIPTOR_HANDLE) {}
VOID APIENTRY DdiImplicitShaderCacheControl0080(
    D3D12DDI_HDEVICE hDev, D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAGS_0080 flags)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    if (!dev || !dev->PvrBridge.CacheControl) return;
    UINT32 ctrl = 0u;
    if (flags & D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAG_0080_DISABLE)
        ctrl |= SUNXI_D12_CACHE_CTRL_DISABLE;
    if (flags & D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAG_0080_ENABLE)
        ctrl |= SUNXI_D12_CACHE_CTRL_ENABLE;
    if (flags & D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAG_0080_CLEAR)
        ctrl |= SUNXI_D12_CACHE_CTRL_CLEAR;
    if (ctrl) dev->PvrBridge.CacheControl(ctrl);
}

HRESULT APIENTRY DdiRetrieveShaderComment(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINESTATE, _Out_writes_z_(*pSize) WCHAR *pBuf, _Inout_ SIZE_T *pSize)
{
    if (pBuf && pSize && *pSize > 0u) pBuf[0] = L'\0';
    if (pSize) *pSize = 0u;
    return S_OK;
}

/* ---------- Pipeline Library ---------- */

static constexpr UINT32 kPipeLibBlobMagic   = 0x4C505853u; /* 'SXPL' */
static constexpr UINT32 kPipeLibBlobVersion = 1u;
static constexpr UINT32 kPipeLibMaxEntries  = 16384u;

struct GpuUmdPipeLibBlobHdr {
    UINT32 Magic;
    UINT32 Version;
    UINT64 DriverStamp;
    UINT32 EntryCount;
    UINT32 TotalBytes;
    UINT32 Crc32;
    UINT32 Reserved;
};

struct GpuUmdPipeLibEntry {
    UINT32 PipelineIndex;
    UINT32 NumRtvs;
    UINT32 SampleCount;
    UINT32 DsvFormat;
    UINT32 RtvFormats[8];
    UINT64 VsHash;
    UINT64 PsHash;
    UINT64 CsHash;
    UINT64 GsHash;
    UINT64 HsHash;
    UINT64 DsHash;
};

struct GpuUmdPipelineLibrary {
    GpuUmdDevice       *Device;
    SRWLOCK             Lock;
    UINT32              Count;
    UINT32              Capacity;
    GpuUmdPipeLibEntry *Entries;
};

SIZE_T APIENTRY DdiCalcPipeLibSize(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *)
{
    return sizeof(GpuUmdPipelineLibrary);
}

HRESULT APIENTRY DdiCreatePipeLib(
    D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *pArgs, D3D12DDI_HPIPELINELIBRARY hLib)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *lib = static_cast<GpuUmdPipelineLibrary *>(hLib.pDrvPrivate);
    if (!dev || !lib) return E_INVALIDARG;
    memset(lib, 0, sizeof(*lib));
    lib->Device = dev;
    InitializeSRWLock(&lib->Lock);

    if (pArgs && pArgs->InitialDataSize > 0u) {
        if (!pArgs->pInitialData || pArgs->InitialDataSize < sizeof(GpuUmdPipeLibBlobHdr))
            return E_INVALIDARG;
        const auto *hdr = static_cast<const GpuUmdPipeLibBlobHdr *>(pArgs->pInitialData);
        if (hdr->Magic != kPipeLibBlobMagic || hdr->Version != kPipeLibBlobVersion)
            return E_INVALIDARG;
        if (hdr->EntryCount > kPipeLibMaxEntries)
            return E_INVALIDARG;
        const UINT64 expectedBytes =
            static_cast<UINT64>(sizeof(GpuUmdPipeLibBlobHdr)) +
            static_cast<UINT64>(hdr->EntryCount) * sizeof(GpuUmdPipeLibEntry);
        if (hdr->TotalBytes != expectedBytes || pArgs->InitialDataSize != expectedBytes)
            return E_INVALIDARG;

        /* Verify integrity CRC32 before accepting or checking driver stamp */
        GpuUmdPipeLibBlobHdr hdrZeroCrc = *hdr;
        hdrZeroCrc.Crc32 = 0u;
        UINT32 crc = 0xFFFFFFFFu;
        const auto *hp = reinterpret_cast<const BYTE *>(&hdrZeroCrc);
        for (SIZE_T i = 0; i < sizeof(hdrZeroCrc); ++i) {
            crc ^= static_cast<UINT32>(hp[i]);
            for (int b = 0; b < 8; ++b) crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
        const auto *ep = static_cast<const BYTE *>(pArgs->pInitialData) + sizeof(GpuUmdPipeLibBlobHdr);
        const SIZE_T payloadBytes = static_cast<SIZE_T>(hdr->EntryCount) * sizeof(GpuUmdPipeLibEntry);
        for (SIZE_T i = 0; i < payloadBytes; ++i) {
            crc ^= static_cast<UINT32>(ep[i]);
            for (int b = 0; b < 8; ++b) crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
        if ((~crc) != hdr->Crc32)
            return E_INVALIDARG;

        if (hdr->DriverStamp != ComputeSelfDriverStamp())
            return static_cast<HRESULT>(0x887E0002u); /* D3D12_ERROR_DRIVER_VERSION_MISMATCH */

        if (hdr->EntryCount > 0u) {
            lib->Entries = static_cast<GpuUmdPipeLibEntry *>(
                HeapAlloc(GetProcessHeap(), 0, payloadBytes));
            if (!lib->Entries) return E_OUTOFMEMORY;
            memcpy(lib->Entries, ep, payloadBytes);
            lib->Count = hdr->EntryCount;
            lib->Capacity = hdr->EntryCount;
        }
    }
    return S_OK;
}

VOID APIENTRY DdiDestroyPipeLib(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY hLib)
{
    auto *lib = static_cast<GpuUmdPipelineLibrary *>(hLib.pDrvPrivate);
    if (!lib) return;
    if (lib->Entries) HeapFree(GetProcessHeap(), 0, lib->Entries);
    memset(lib, 0, sizeof(*lib));
}

HRESULT APIENTRY DdiAddPsoToLib(
    D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY hLib, D3D12DDI_HPIPELINESTATE hPso, UINT pipelineIndex)
{
    auto *lib = static_cast<GpuUmdPipelineLibrary *>(hLib.pDrvPrivate);
    auto *pso = static_cast<GpuUmdPso *>(hPso.pDrvPrivate);
    if (!lib || !pso) return E_INVALIDARG;

    GpuUmdPipeLibEntry ent = {};
    ent.PipelineIndex = pipelineIndex;
    ent.NumRtvs = pso->NumRtvs;
    ent.SampleCount = pso->SampleCount;
    ent.DsvFormat = static_cast<UINT32>(pso->DsvFormat);
    for (UINT i = 0; i < 8u; ++i) ent.RtvFormats[i] = static_cast<UINT32>(pso->RtvFormats[i]);
    ent.VsHash = pso->Vs ? pso->Vs->CodeHash : 0ULL;
    ent.PsHash = pso->Ps ? pso->Ps->CodeHash : 0ULL;
    ent.CsHash = pso->Cs ? pso->Cs->CodeHash : 0ULL;
    ent.GsHash = pso->Gs ? pso->Gs->CodeHash : 0ULL;
    ent.HsHash = pso->Hs ? pso->Hs->CodeHash : 0ULL;
    ent.DsHash = pso->DsSh ? pso->DsSh->CodeHash : 0ULL;

    AcquireSRWLockExclusive(&lib->Lock);
    for (UINT32 i = 0; i < lib->Count; ++i) {
        if (lib->Entries[i].PipelineIndex == pipelineIndex) {
            lib->Entries[i] = ent;
            ReleaseSRWLockExclusive(&lib->Lock);
            return S_OK;
        }
    }
    if (lib->Count >= kPipeLibMaxEntries) {
        ReleaseSRWLockExclusive(&lib->Lock);
        return E_OUTOFMEMORY;
    }
    if (lib->Count >= lib->Capacity) {
        const UINT32 newCap = lib->Capacity ? (lib->Capacity * 2u) : 16u;
        auto *newBuf = static_cast<GpuUmdPipeLibEntry *>(
            lib->Entries
                ? HeapReAlloc(GetProcessHeap(), 0, lib->Entries, static_cast<SIZE_T>(newCap) * sizeof(GpuUmdPipeLibEntry))
                : HeapAlloc(GetProcessHeap(), 0, static_cast<SIZE_T>(newCap) * sizeof(GpuUmdPipeLibEntry)));
        if (!newBuf) {
            ReleaseSRWLockExclusive(&lib->Lock);
            return E_OUTOFMEMORY;
        }
        lib->Entries = newBuf;
        lib->Capacity = newCap;
    }
    lib->Entries[lib->Count++] = ent;
    ReleaseSRWLockExclusive(&lib->Lock);
    return S_OK;
}

SIZE_T APIENTRY DdiCalcSerializedLibSize(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY hLib)
{
    auto *lib = static_cast<GpuUmdPipelineLibrary *>(hLib.pDrvPrivate);
    if (!lib) return 0u;
    AcquireSRWLockShared(&lib->Lock);
    const SIZE_T sz = sizeof(GpuUmdPipeLibBlobHdr) + static_cast<SIZE_T>(lib->Count) * sizeof(GpuUmdPipeLibEntry);
    ReleaseSRWLockShared(&lib->Lock);
    return sz;
}

HRESULT APIENTRY DdiSerializeLib(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY hLib, VOID *pBlob)
{
    auto *lib = static_cast<GpuUmdPipelineLibrary *>(hLib.pDrvPrivate);
    if (!lib || !pBlob) return E_INVALIDARG;
    AcquireSRWLockShared(&lib->Lock);
    const SIZE_T payloadBytes = static_cast<SIZE_T>(lib->Count) * sizeof(GpuUmdPipeLibEntry);
    const SIZE_T totalBytes = sizeof(GpuUmdPipeLibBlobHdr) + payloadBytes;
    auto *hdr = static_cast<GpuUmdPipeLibBlobHdr *>(pBlob);
    memset(hdr, 0, sizeof(*hdr));
    hdr->Magic = kPipeLibBlobMagic;
    hdr->Version = kPipeLibBlobVersion;
    hdr->DriverStamp = ComputeSelfDriverStamp();
    hdr->EntryCount = lib->Count;
    hdr->TotalBytes = static_cast<UINT32>(totalBytes);
    if (payloadBytes > 0u && lib->Entries) {
        memcpy(static_cast<BYTE *>(pBlob) + sizeof(GpuUmdPipeLibBlobHdr), lib->Entries, payloadBytes);
    }
    hdr->Crc32 = Crc32Bytes(pBlob, totalBytes);
    ReleaseSRWLockShared(&lib->Lock);
    return S_OK;
}

/* ---------- Meta Commands ---------- */

HRESULT APIENTRY DdiEnumerateMetaCommands(D3D12DDI_HDEVICE, UINT *count, D3D12DDIARG_META_COMMAND_DESC *)
{
    if (count) *count = 0u;
    return S_OK;
}
HRESULT APIENTRY DdiEnumerateMetaCommandParameters(D3D12DDI_HDEVICE, GUID, D3D12DDI_META_COMMAND_PARAMETER_STAGE, UINT *count, D3D12DDIARG_META_COMMAND_PARAMETER_DESC *)
{
    if (count) *count = 0u;
    return E_INVALIDARG;
}
SIZE_T APIENTRY DdiCalcMetaCommandSize(D3D12DDI_HDEVICE, GUID, UINT, CONST void *, SIZE_T) { return 0u; }
HRESULT APIENTRY DdiCreateMetaCommand(D3D12DDI_HDEVICE, GUID, UINT, CONST void *, SIZE_T, D3D12DDI_HMETACOMMAND_0052, D3D12DDI_HRTMETACOMMAND_0052) { return E_INVALIDARG; }
VOID APIENTRY DdiDestroyMetaCommand(D3D12DDI_HDEVICE, D3D12DDI_HMETACOMMAND_0052) {}
VOID APIENTRY DdiGetMetaCommandReqInfo(D3D12DDI_HMETACOMMAND_0052, D3D12DDI_META_COMMAND_PARAMETER_STAGE, UINT, D3D12DDIARG_META_COMMAND_REQUIRED_PARAMETER_INFO *out)
{
    if (out) out->ResourceSize = 0ULL;
}

} // namespace sunxi_d3d12

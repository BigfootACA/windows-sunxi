/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 reproduction of D2D's instanced glyph quads (Task Manager on
// the sunxi GPU drew some glyph runs nowhere): same input layout as D2D
//   slot 0 per-vertex  : corner          R16G16_SINT, stride 4 (4 corners)
//   slot 1 per-instance: min, max, extra R16G16_SINT x3 + R32_SINT, stride 16
// same vertex math (I2F, lerp of min/max by corner, pixel -> NDC through a
// constant) and flat integer outputs. Each instance fills its rectangle of a
// 64x32 R32G32B32A32_SINT target with (base, extra.y, extra.x, instance);
// every pixel is checked against the CPU expectation.
//
// usage: g1-d3d-glyphinst.exe hw|warp [instance VB byte offset]
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static IDXGIAdapter *findAdapter(const wchar_t *needle)
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!found && wcsstr(desc.Description, needle)) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static const UINT W = 64, H = 32, N = 6;
static const char *kVs =
    "cbuffer C : register(b0) { float4 xf; };\n"
    "struct VO { float4 pos : SV_Position; nointerpolation int4 f : F; };\n"
    "VO main(int2 corner : CORNER, int2 mn : MN, int2 mx : MX, int2 ex : EX, int base : BASE,\n"
    "        uint inst : SV_InstanceID) {\n"
    "  VO o;\n"
    "  float2 a = (float2)mn, b = (float2)mx;\n"
    "  float2 p = a + (b - a) * (float2)corner;\n"
    "  o.pos = float4(p * xf.xz + xf.yw, 0, 1);\n"
    "  o.f = int4(base, ex.y, ex.x, (int)inst);\n"
    "  return o;\n"
    "}\n";
static const char *kPs =
    "int4 main(float4 pos : SV_Position, nointerpolation int4 f : F) : SV_Target { return f; }\n";

struct Inst { short mn[2], mx[2], ex[2]; int base; };

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const UINT instOffset = argc > 2 ? (UINT)std::strtoul(argv[2], nullptr, 0) : 1392;
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { std::printf("FAIL device 0x%08lx\n", (unsigned long)hr); return 1; }

    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kPs, std::strlen(kPs), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    const D3D11_INPUT_ELEMENT_DESC el[] = {
        {"CORNER", 0, DXGI_FORMAT_R16G16_SINT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"MN", 0, DXGI_FORMAT_R16G16_SINT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"MX", 0, DXGI_FORMAT_R16G16_SINT, 1, 4, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"EX", 0, DXGI_FORMAT_R16G16_SINT, 1, 8, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"BASE", 0, DXGI_FORMAT_R32_SINT, 1, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    ID3D11InputLayout *il = nullptr;
    hr = dev->CreateInputLayout(el, 5, vsb->GetBufferPointer(), vsb->GetBufferSize(), &il);
    if (FAILED(hr)) { std::printf("FAIL input layout 0x%08lx\n", (unsigned long)hr); return 1; }

    // corners as D2D: 4 vertices, indexed as two triangles
    const short corners[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    const unsigned short idx[6] = {0, 1, 2, 2, 1, 3};
    const Inst insts[N] = {
        {{1, 1}, {9, 9}, {3, 0}, 0},          {{10, 2}, {20, 12}, {16, 1}, 210},
        {{22, 1}, {30, 15}, {12, 2}, 11572},  {{33, 4}, {40, 10}, {7, 3}, 12872},
        {{42, 0}, {63, 20}, {40, 4}, 70000},  {{2, 18}, {60, 31}, {104, 5}, 123456},
    };
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.ByteWidth = sizeof(corners);
    D3D11_SUBRESOURCE_DATA init = {corners, 0, 0};
    ID3D11Buffer *vbCorner = nullptr, *vbInst = nullptr, *ib = nullptr, *cb = nullptr;
    dev->CreateBuffer(&bd, &init, &vbCorner);
    static unsigned char instData[8192];
    std::memcpy(instData + instOffset, insts, sizeof(insts));
    bd.ByteWidth = sizeof(instData);
    init.pSysMem = instData;
    dev->CreateBuffer(&bd, &init, &vbInst);
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    bd.ByteWidth = sizeof(idx);
    init.pSysMem = idx;
    dev->CreateBuffer(&bd, &init, &ib);
    const float xf[4] = {2.0f / W, -1.0f, -2.0f / H, 1.0f};   // pixel -> NDC
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.ByteWidth = sizeof(xf);
    init.pSysMem = xf;
    dev->CreateBuffer(&bd, &init, &cb);

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_SINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt))) { std::printf("FAIL rt\n"); return 1; }
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const int clearI[4] = {-1, -1, -1, -1};
    ctx->ClearRenderTargetView(rtv, reinterpret_cast<const float *>(clearI));
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(il);
    ID3D11Buffer *vbs[2] = {vbCorner, vbInst};
    const UINT strides[2] = {4, 16}, offsets[2] = {0, instOffset};
    ctx->IASetVertexBuffers(0, 2, vbs, strides, offsets);
    ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->DrawIndexedInstanced(6, N, 0, 0, 0);
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }

    unsigned badPix = 0, badInst[N] = {};
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const int *px = (const int *)((const unsigned char *)m.pData + y * m.RowPitch) + x * 4;
            int want[4] = {-1, -1, -1, -1};
            int who = -1;
            for (UINT i = 0; i < N; ++i)   // later instances draw over earlier ones
                if ((int)x >= insts[i].mn[0] && (int)x < insts[i].mx[0] && (int)y >= insts[i].mn[1] &&
                    (int)y < insts[i].mx[1]) {
                    want[0] = insts[i].base; want[1] = insts[i].ex[1]; want[2] = insts[i].ex[0]; want[3] = (int)i;
                    who = (int)i;
                }
            if (std::memcmp(px, want, 16)) {
                if (badPix < 6)
                    std::printf("  (%u,%u) want inst %d (%d,%d,%d,%d) got (%d,%d,%d,%d)\n", x, y, who, want[0],
                                want[1], want[2], want[3], px[0], px[1], px[2], px[3]);
                ++badPix;
                if (who >= 0) ++badInst[who];
            }
        }
    ctx->Unmap(staging, 0);
    std::printf("%s instOffset=%u: %u wrong pixels; per instance:", warp ? "warp" : "hw", instOffset, badPix);
    for (UINT i = 0; i < N; ++i) std::printf(" %u", badInst[i]);
    std::printf("\n");
    return 0;
}

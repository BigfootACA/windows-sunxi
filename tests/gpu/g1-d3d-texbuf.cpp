/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check of typed-buffer loads (Buffer<uint>.Load, "ld" on a
// buffer SRV) for several view formats, on the sunxi GPU ("hw") or WARP.
// D2D's instanced glyph path reads glyph coverage this way.
//
// usage: g1-d3d-texbuf.exe hw|warp
// Prints per format: number of wrong pixels and the first mismatch.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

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

static const char *kVs =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = float2((id << 1) & 2, id & 2);\n"
    "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";
/* Texel (x, y) of the W x H target reads element y * W + x + base. */
static const char *kPs =
    "Buffer<uint> buf : register(t0);\n"
    "cbuffer c : register(b0) { uint W; uint base; uint shift; uint pad; };\n"
    "uint4 main(float4 pos : SV_Position) : SV_Target {\n"
    "  uint2 p = uint2(pos.xy);\n"
    "  uint v = buf.Load(int(p.y * W + p.x + base));\n"
    "  return uint4(v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, v >> 24);\n"
    "}\n";

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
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

    const UINT W = 64, H = 32;
    const UINT base = argc > 2 ? (UINT)std::atoi(argv[2]) : 37u;   /* e.g. 500000: large views as D2D uses */
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    struct { DXGI_FORMAT f; UINT bytes; const char *name; } fmts[] = {
        {DXGI_FORMAT_R8_UINT, 1, "R8_UINT"},
        {DXGI_FORMAT_R16_UINT, 2, "R16_UINT"},
        {DXGI_FORMAT_R32_UINT, 4, "R32_UINT"},
        {DXGI_FORMAT_R8G8B8A8_UINT, 4, "R8G8B8A8_UINT"},
    };
    int failures = 0;
    for (auto &fm : fmts) {
        /* Two cases: a DEFAULT buffer with initial data, and a DYNAMIC buffer
         * written through Map(WRITE_DISCARD) then Map(WRITE_NO_OVERWRITE),
         * the way D2D streams glyph data. */
        for (int mode = 0; mode < 4; ++mode) {
            const UINT n = W * H + base + 64;
            std::vector<unsigned char> data(n * fm.bytes);
            for (UINT i = 0; i < data.size(); ++i) data[i] = (unsigned char)(i * 7 + 3 + mode * 11);
            D3D11_BUFFER_DESC bd = {};
            bd.ByteWidth = (UINT)data.size();
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            bd.Usage = mode == 1 ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
            bd.CPUAccessFlags = mode == 1 ? D3D11_CPU_ACCESS_WRITE : 0;
            D3D11_SUBRESOURCE_DATA init = {data.data(), 0, 0};
            ID3D11Buffer *buf = nullptr;
            hr = dev->CreateBuffer(&bd, mode == 1 || mode == 3 ? nullptr : &init, &buf);
            if (FAILED(hr)) { std::printf("%s mode%d: CreateBuffer 0x%08lx\n", fm.name, mode, (unsigned long)hr); ++failures; continue; }
            if (mode == 1) {
                D3D11_MAPPED_SUBRESOURCE m;
                hr = ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
                if (FAILED(hr) || !m.pData) { std::printf("%s mode%d: Map DISCARD 0x%08lx\n", fm.name, mode, (unsigned long)hr); ++failures; continue; }
                std::memset(m.pData, 0, data.size());
                ctx->Unmap(buf, 0);
                hr = ctx->Map(buf, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m);
                if (FAILED(hr) || !m.pData) { std::printf("%s mode%d: Map NO_OVERWRITE 0x%08lx\n", fm.name, mode, (unsigned long)hr); ++failures; continue; }
                std::memcpy(m.pData, data.data(), data.size());
                ctx->Unmap(buf, 0);
            }
            if (mode == 3) {
                /* D2D glyph upload: a dynamic vertex-bound ring buffer, DISCARD
                 * for the first chunk, NO_OVERWRITE for the next, each chunk
                 * copied with CopySubresourceRegion to the same byte offset of
                 * the default SRV buffer (DstX in bytes). */
                D3D11_BUFFER_DESC ud = {};
                ud.ByteWidth = (UINT)data.size();
                ud.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                ud.Usage = D3D11_USAGE_DYNAMIC;
                ud.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                ID3D11Buffer *up = nullptr;
                hr = dev->CreateBuffer(&ud, nullptr, &up);
                if (FAILED(hr)) { std::printf("%s mode3: CreateBuffer upload 0x%08lx\n", fm.name, (unsigned long)hr); ++failures; continue; }
                const UINT total = (UINT)data.size();
                const UINT cuts[4] = {0, 210 < total ? 210u : total / 3, total / 2, total};
                for (int c = 0; c < 3; ++c) {
                    D3D11_MAPPED_SUBRESOURCE m;
                    hr = ctx->Map(up, 0, c == 0 ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m);
                    if (FAILED(hr) || !m.pData) { std::printf("%s mode3: Map upload %d 0x%08lx\n", fm.name, c, (unsigned long)hr); ++failures; break; }
                    std::memcpy((unsigned char *)m.pData + cuts[c], &data[cuts[c]], cuts[c + 1] - cuts[c]);
                    ctx->Unmap(up, 0);
                    D3D11_BOX box = {cuts[c], 0, 0, cuts[c + 1], 1, 1};
                    ctx->CopySubresourceRegion(buf, 0, cuts[c], 0, 0, up, 0, &box);
                }
                up->Release();
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = fm.f;
            sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = 0;
            /* mode 2: the view covers half the pixels; the rest is out of bounds and must read 0 */
            const UINT nview = mode == 2 ? base + W * H / 2 : n;
            sd.Buffer.NumElements = nview;
            ID3D11ShaderResourceView *srv = nullptr;
            hr = dev->CreateShaderResourceView(buf, &sd, &srv);
            if (FAILED(hr)) { std::printf("%s mode%d: CreateSRV 0x%08lx\n", fm.name, mode, (unsigned long)hr); ++failures; continue; }
            const UINT cbv[4] = {W, base, 0, 0};
            D3D11_BUFFER_DESC cd = {};
            cd.ByteWidth = 16; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cd.Usage = D3D11_USAGE_DEFAULT;
            D3D11_SUBRESOURCE_DATA cinit = {cbv, 0, 0};
            ID3D11Buffer *cb = nullptr;
            dev->CreateBuffer(&cd, &cinit, &cb);

            const UINT zero[4] = {0, 0, 0, 0};
            ctx->ClearRenderTargetView(rtv, (const float *)zero);
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs, nullptr, 0);
            ctx->PSSetShader(ps, nullptr, 0);
            ctx->PSSetShaderResources(0, 1, &srv);
            ctx->PSSetConstantBuffers(0, 1, &cb);
            ctx->Draw(3, 0);
            ctx->CopyResource(staging, rt);
            D3D11_MAPPED_SUBRESOURCE m;
            hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
            if (FAILED(hr) || !m.pData) { std::printf("%s mode%d: Map READ 0x%08lx\n", fm.name, mode, (unsigned long)hr); ++failures; continue; }
            unsigned bad = 0, fx = 0, fy = 0;
            unsigned char got[4] = {}, want[4] = {};
            for (UINT y = 0; y < H; ++y)
                for (UINT x = 0; x < W; ++x) {
                    const unsigned char *g = (const unsigned char *)m.pData + y * m.RowPitch + x * 4;
                    const UINT idx = y * W + x + base;
                    unsigned char e[4] = {0, 0, 0, 0};
                    if (idx < nview) std::memcpy(e, &data[idx * fm.bytes], fm.bytes);
                    if (fm.f == DXGI_FORMAT_R8G8B8A8_UINT) { e[1] = e[2] = e[3] = 0; } /* .x only */
                    if (std::memcmp(g, e, 4)) {
                        if (!bad) { fx = x; fy = y; std::memcpy(got, g, 4); std::memcpy(want, e, 4); }
                        ++bad;
                    }
                }
            ctx->Unmap(staging, 0);
            std::printf("%s %-14s %s: %u/%u bad", warp ? "warp" : "hw", fm.name, mode == 3 ? "ring-copy" : mode == 2 ? "oob-half" : mode ? "dynamic" : "default", bad, W * H);
            if (bad)
                std::printf(" first (%u,%u) got %02x%02x%02x%02x want %02x%02x%02x%02x", fx, fy,
                            got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
            std::printf("\n");
            failures += bad != 0;
            cb->Release(); srv->Release(); buf->Release();
        }
    }
    return failures ? 3 : 0;
}

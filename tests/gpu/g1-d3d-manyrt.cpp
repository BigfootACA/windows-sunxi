/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 check: many render targets of distinct sizes inside one
// flush. Every size needs its own PowerVR render state (HWRT data set and
// free list in the firmware), and the KMD has a fixed number of those for
// all processes together. After the 2026-12-11 crash loop (dwm, RdpIdd and
// ApplicationFrameHost died in pvr_sub_cmd_gfx_job_init once every new
// renderable texture was cleared with its own render) this shows what
// happens when a process runs past that number: it must end with every
// target drawn, or with a clean device-removed error, never with a crash,
// and the other processes must keep rendering.
//
// usage: g1-d3d-manyrt.exe hw|warp [count=400] [flushEvery=0] [release]
//   flushEvery  Flush() after every n targets (0 = only once at the end)
//   release     release each target right after its draw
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
    "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n";
static const char *kPs =
    "cbuffer C : register(b0) { float4 col; };\n"
    "float4 main() : SV_Target { return col; }\n";

static ID3DBlob *compile(const char *src, const char *target)
{
    ID3DBlob *code = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &err))) {
        printf("compile %s failed: %s\n", target, err ? (const char *)err->GetBufferPointer() : "?");
        return nullptr;
    }
    return code;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { printf("usage: g1-d3d-manyrt.exe hw|warp [count] [flushEvery] [release]\n"); return 2; }
    const bool warp = strcmp(argv[1], "warp") == 0;
    const int count = argc > 2 ? atoi(argv[2]) : 400;
    const int flushEvery = argc > 3 ? atoi(argv[3]) : 0;
    const bool release = argc > 4 && strcmp(argv[4], "release") == 0;

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"Allwinner");
    if (!warp && !adapter) adapter = findAdapter(L"PowerVR");
    if (!warp && !adapter) { printf("no sunxi adapter\n"); return 1; }

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { printf("D3D11CreateDevice 0x%08lx\n", (unsigned long)hr); return 1; }

    ID3DBlob *vsb = compile(kVs, "vs_4_0"), *psb = compile(kPs, "ps_4_0");
    if (!vsb || !psb) return 1;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer *cb = nullptr;
    dev->CreateBuffer(&bd, nullptr, &cb);

    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    std::vector<ID3D11Texture2D *> texs;
    int created = 0, failed = 0;
    ID3D11Texture2D *last = nullptr;
    UINT lastW = 0, lastIdx = 0;

    for (int i = 0; i < count; ++i) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 64 + 2 * i;
        td.Height = 64;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D *tex = nullptr;
        ID3D11RenderTargetView *rtv = nullptr;
        hr = dev->CreateTexture2D(&td, nullptr, &tex);
        if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(tex, nullptr, &rtv);
        if (FAILED(hr)) {
            if (failed++ < 4) printf("target %d: create failed 0x%08lx removed=0x%08lx\n", i, (unsigned long)hr,
                                     (unsigned long)dev->GetDeviceRemovedReason());
            if (tex) tex->Release();
            continue;
        }
        ++created;

        const float clear[4] = { 0, 0, 1, 1 };
        const float col[4] = { (i & 255) / 255.0f, 0.5f, 0.25f, 1.0f };
        D3D11_VIEWPORT vp = { 0, 0, (float)td.Width, (float)td.Height, 0, 1 };
        ctx->UpdateSubresource(cb, 0, nullptr, col, 0, 0);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->ClearRenderTargetView(rtv, clear);
        ctx->Draw(3, 0);
        rtv->Release();

        if (last && release) last->Release();
        last = tex;
        lastW = td.Width;
        lastIdx = (UINT)i;
        if (!release) texs.push_back(tex);

        if (flushEvery > 0 && (i + 1) % flushEvery == 0) ctx->Flush();
        if ((i + 1) % 50 == 0) printf("  %d targets drawn\n", i + 1);
    }
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->Flush();
    printf("created %d, failed %d; removed reason 0x%08lx\n", created, failed,
           (unsigned long)dev->GetDeviceRemovedReason());

    int rc = failed ? 1 : 0;
    if (last) {
        D3D11_TEXTURE2D_DESC sd = {};
        last->GetDesc(&sd);
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *st = nullptr;
        hr = dev->CreateTexture2D(&sd, nullptr, &st);
        if (SUCCEEDED(hr)) {
            ctx->CopyResource(st, last);
            D3D11_MAPPED_SUBRESOURCE m = {};
            hr = ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
            if (SUCCEEDED(hr)) {
                const unsigned char *p = (const unsigned char *)m.pData + (size_t)32 * m.RowPitch + (size_t)(lastW / 2) * 4;
                const int want = (int)(lastIdx & 255);
                const bool ok = abs((int)p[0] - want) <= 1 && abs((int)p[1] - 128) <= 1 && abs((int)p[2] - 64) <= 1 && p[3] == 255;
                printf("last target %u (%ux64): pixel %d %d %d %d, expected %d 128 64 255 -> %s\n", lastIdx, lastW,
                       p[0], p[1], p[2], p[3], want, ok ? "OK" : "WRONG");
                if (!ok) rc = 1;
                ctx->Unmap(st, 0);
            } else {
                printf("Map failed 0x%08lx removed=0x%08lx\n", (unsigned long)hr, (unsigned long)dev->GetDeviceRemovedReason());
                rc = 1;
            }
            st->Release();
        } else {
            printf("staging create failed 0x%08lx\n", (unsigned long)hr);
            rc = 1;
        }
    }
    printf("%s\n", rc == 0 ? "PASS" : "FAIL");
    return rc;
}

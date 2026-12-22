/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 repro of D2D's glyph pattern on the sunxi GPU or WARP:
// repeatedly upload a chunk into a dynamic ring buffer (DISCARD, then
// NO_OVERWRITE), CopySubresourceRegion it into a default R8_UINT SRV buffer,
// and immediately draw a quad that reads that chunk with Buffer<uint>.Load.
// All quads go to one render target. Each quad must show its own chunk.
//
// usage: g1-d3d-copydraw.exe hw|warp [rounds] [flush] [prime]
//   flush: 1 = Flush() after every draw (changes batching)
//   prime: 1 = draw from each glyph range once before the copy overwrites it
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

/* A 16x16 quad at q.xy (pixels) in a W x H target, from SV_VertexID 0..3 (strip). */
static const char *kVs =
    "cbuffer c : register(b0) { uint4 q; };\n"
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 c = float2(id & 1, id >> 1) * 16.0 + float2(q.xy);\n"
    "  return float4(c.x / 512.0 * 2.0 - 1.0, 1.0 - c.y / 512.0 * 2.0, 0, 1);\n"
    "}\n";
/* Pixel (x, y) of the quad reads element q.z + y * 16 + x. */
static const char *kPs =
    "Buffer<uint> g : register(t0);\n"
    "cbuffer c : register(b0) { uint4 q; };\n"
    "uint4 main(float4 pos : SV_Position) : SV_Target {\n"
    "  uint2 p = uint2(pos.xy) - q.xy;\n"
    "  uint v = g.Load(int(q.z + p.y * 16 + p.x));\n"
    "  return uint4(v, 255 - v, q.w, 255);\n"
    "}\n";

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    const int rounds = argc > 2 ? std::atoi(argv[2]) : 64;
    const bool flushEach = argc > 3 && std::atoi(argv[3]) != 0;
    const bool prime = argc > 4 && std::atoi(argv[4]) != 0;   /* read each range before overwriting it */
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

    const UINT RT = 512, Q = 16, CH = Q * Q, GSIZE = 524288;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = RT; td.Height = RT; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &staging);

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = GSIZE; bd.BindFlags = D3D11_BIND_SHADER_RESOURCE; bd.Usage = D3D11_USAGE_DEFAULT;
    ID3D11Buffer *glyphs = nullptr;
    dev->CreateBuffer(&bd, nullptr, &glyphs);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8_UINT; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0; sd.Buffer.NumElements = GSIZE;
    ID3D11ShaderResourceView *srv = nullptr;
    dev->CreateShaderResourceView(glyphs, &sd, &srv);
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER; bd.Usage = D3D11_USAGE_DYNAMIC; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *ring = nullptr;
    dev->CreateBuffer(&bd, nullptr, &ring);
    D3D11_BUFFER_DESC cd = {};
    cd.ByteWidth = 16; cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cd.Usage = D3D11_USAGE_DEFAULT;
    ID3D11Buffer *cb = nullptr;
    dev->CreateBuffer(&cd, nullptr, &cb);

    const UINT zero[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(rtv, (const float *)zero);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, (float)RT, (float)RT, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    std::vector<unsigned char> expect((size_t)RT * RT * 4, 0);
    UINT ringOff = 0;
    for (int k = 0; k < rounds; ++k) {
        /* chunk k: CH bytes, never 0, different per round */
        std::vector<unsigned char> chunk(CH);
        for (UINT i = 0; i < CH; ++i) chunk[i] = (unsigned char)(1 + ((i * 13 + k * 29) % 250));
        D3D11_MAP mt = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (ringOff + CH > GSIZE || k == 0) { mt = D3D11_MAP_WRITE_DISCARD; ringOff = 0; }
        D3D11_MAPPED_SUBRESOURCE m;
        hr = ctx->Map(ring, 0, mt, 0, &m);
        if (FAILED(hr) || !m.pData) { std::printf("FAIL Map ring k=%d 0x%08lx\n", k, (unsigned long)hr); return 1; }
        std::memcpy((unsigned char *)m.pData + ringOff, chunk.data(), CH);
        ctx->Unmap(ring, 0);
        /* glyph buffer offset: chunks laid out back to back from 210 (as D2D) */
        const UINT goff = 210 + (UINT)k * CH;
        const UINT qx = (UINT)(k % (RT / Q)) * Q, qy = (UINT)(k / (RT / Q)) * Q;
        if (prime) {
            /* Read the destination range before it is overwritten (texture
             * cache now holds the old bytes), drawn where the real quad goes. */
            ctx->PSSetShaderResources(0, 1, &srv);
            const UINT q0[4] = {qx, qy, goff, 0xffu};
            ctx->UpdateSubresource(cb, 0, nullptr, q0, 0, 0);
            ctx->Draw(4, 0);
        }
        D3D11_BOX box = {ringOff, 0, 0, ringOff + CH, 1, 1};
        ctx->CopySubresourceRegion(glyphs, 0, goff, 0, 0, ring, 0, &box);
        ringOff += CH;

        ctx->PSSetShaderResources(0, 1, &srv);
        const UINT q[4] = {qx, qy, goff, (UINT)k};
        ctx->UpdateSubresource(cb, 0, nullptr, q, 0, 0);
        ctx->Draw(4, 0);
        if (flushEach) ctx->Flush();
        for (UINT y = 0; y < Q; ++y)
            for (UINT x = 0; x < Q; ++x) {
                unsigned char *e = &expect[((size_t)(qy + y) * RT + qx + x) * 4];
                const unsigned char v = chunk[y * Q + x];
                e[0] = v; e[1] = (unsigned char)(255 - v); e[2] = (unsigned char)k; e[3] = 255;
            }
    }

    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) { std::printf("FAIL Map READ 0x%08lx\n", (unsigned long)hr); return 1; }
    unsigned badQuads = 0, badPix = 0;
    int firstBad = -1;
    for (int k = 0; k < rounds; ++k) {
        const UINT qx = (UINT)(k % (RT / Q)) * Q, qy = (UINT)(k / (RT / Q)) * Q;
        unsigned b = 0;
        for (UINT y = 0; y < Q; ++y)
            for (UINT x = 0; x < Q; ++x)
                if (std::memcmp((const unsigned char *)m.pData + (qy + y) * m.RowPitch + (qx + x) * 4,
                                &expect[((size_t)(qy + y) * RT + qx + x) * 4], 4))
                    ++b;
        if (b) { ++badQuads; badPix += b; if (firstBad < 0) firstBad = k; }
    }
    ctx->Unmap(staging, 0);
    std::printf("%s rounds=%d flush=%d prime=%d: %u/%d bad quads, %u bad pixels, first bad round %d\n",
                warp ? "warp" : "hw", rounds, flushEach ? 1 : 0, prime ? 1 : 0, badQuads, rounds, badPix, firstBad);
    return badQuads ? 3 : 0;
}

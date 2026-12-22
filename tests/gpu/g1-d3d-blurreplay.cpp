/* SPDX-License-Identifier: GPL-2.0-or-later */
// Replays the horizontal pass of Direct2D's Gaussian blur (the draw that
// wrote nothing on the A7Z, 2026-12-11) with a line-by-line HLSL copy of
// D2D's shaders (TGSI from SUNXI_DRAWLOG dump mode) and the draw's own
// vertices and VS constants (SUNXI_DUMPDIR: d4_vb0.bin at offset 1440,
// d4_cb0.bin). The source is a solid 512x512 texture, so every tap returns
// the same colour and the output must be close to it (weights sum to ~1).
//
// usage: g1-d3d-blurreplay.exe hw|warp dumpdir [variant] [clamp|border|wrap|mirror] [linear|point|lmp] [rt|static] [whole|six] [scissor|-] [over|-] [keeprt|-] [pre|pre2|-] [upd|upd2|-] [nooverwrite|-] [sepcb|-] [cb256|-] [depthless|-] [pingpong|-] [noclear|-] [manysmp|-] [bloatMB]
//   variant 0: D2D's shaders; 1: PS returns the first tap only;
//           2: PS returns IN[0] (the first varying) as a colour.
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

static std::vector<BYTE> readFile(const char *dir, const char *name)
{
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\%s", dir, name);
    std::vector<BYTE> data;
    FILE *f = std::fopen(path, "rb");
    if (!f) return data;
    std::fseek(f, 0, SEEK_END);
    data.resize((size_t)std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
    std::fclose(f);
    return data;
}

// D2D's blur VS, TGSI line by line (IMM[0] = {-0.5, 0, -1, 0}).
static const char *kVs =
    "cbuffer C : register(b0) { float4 c[8]; }\n"
    "struct VI { float4 p : P0; float4 a : P1; float4 b : P2; };\n"
    "struct VO { float4 pos : SV_Position; float4 o1 : TEXCOORD1; float4 o2 : TEXCOORD2; float4 o3 : TEXCOORD3;\n"
    "            float4 o4 : TEXCOORD4; float4 o5 : TEXCOORD5; float4 o6 : TEXCOORD6; float4 o7 : TEXCOORD7; };\n"
    "VO main(VI i) { VO o; float4 t;\n"
    "  o.pos = i.p;\n"
    "  t.xy = i.a.xy + float2(-0.5, -0.5);\n"
    "  t.zw = float2(-1, -1) + c[0].yz;\n"
    "  t.xy = t.xy * t.zw + i.a.xy;\n"
    "  t.zw = t.xy + c[2].xy; t.zw = t.zw - i.a.xy; o.o1.xy = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy - c[3].xy; t.zw = t.zw - i.a.xy; o.o1.zw = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy + c[3].xy; t.zw = t.zw - i.a.xy; o.o2.xy = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy - c[4].xy; t.zw = t.zw - i.a.xy; o.o2.zw = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy + c[4].xy; t.zw = t.zw - i.a.xy; o.o3.xy = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy - c[5].xy; t.zw = t.zw - i.a.xy; o.o3.zw = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy + c[5].xy; t.zw = t.zw - i.a.xy; o.o4.xy = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy - c[6].xy; t.zw = t.zw - i.a.xy; o.o4.zw = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy + c[6].xy; t.zw = t.zw - i.a.xy; o.o5.xy = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy - c[7].xy; t.zw = t.zw - i.a.xy; o.o5.zw = t.zw * i.b.zw + i.b.xy;\n"
    "  t.zw = t.xy + c[7].xy;\n"
    "  t.xy = t.xy - c[2].xy; t.xy = t.xy - i.a.xy; o.o7.xy = t.xy * i.b.zw + i.b.xy;\n"
    "  t.xy = t.zw - i.a.xy; o.o6.xy = t.xy * i.b.zw + i.b.xy;\n"
    "  o.o6.zw = 0; o.o7.zw = 0;\n"
    "  return o; }\n";

// D2D's 12-tap PS; c[k].z are the weights (same constants as the VS here).
static const char *kPs[] = {
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "cbuffer C : register(b0) { float4 c[8]; }\n"
    "struct VO { float4 pos : SV_Position; float4 o1 : TEXCOORD1; float4 o2 : TEXCOORD2; float4 o3 : TEXCOORD3;\n"
    "            float4 o4 : TEXCOORD4; float4 o5 : TEXCOORD5; float4 o6 : TEXCOORD6; float4 o7 : TEXCOORD7; };\n"
    "float4 main(VO i) : SV_Target { float4 r;\n"
    "  r = t.Sample(s, i.o2.xy) * c[3].z;\n"
    "  r = t.Sample(s, i.o1.xy) * c[2].z + r;\n"
    "  r = t.Sample(s, i.o3.xy) * c[4].z + r;\n"
    "  r = t.Sample(s, i.o4.xy) * c[5].z + r;\n"
    "  r = t.Sample(s, i.o5.xy) * c[6].z + r;\n"
    "  r = t.Sample(s, i.o6.xy) * c[7].z + r;\n"
    "  r = t.Sample(s, i.o7.xy) * c[2].z + r;\n"
    "  r = t.Sample(s, i.o1.zw) * c[3].z + r;\n"
    "  r = t.Sample(s, i.o2.zw) * c[4].z + r;\n"
    "  r = t.Sample(s, i.o3.zw) * c[5].z + r;\n"
    "  r = t.Sample(s, i.o4.zw) * c[6].z + r;\n"
    "  r = t.Sample(s, i.o5.zw) * c[7].z + r;\n"
    "  return r; }\n",
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "struct VO { float4 pos : SV_Position; float4 o1 : TEXCOORD1; float4 o2 : TEXCOORD2; float4 o3 : TEXCOORD3;\n"
    "            float4 o4 : TEXCOORD4; float4 o5 : TEXCOORD5; float4 o6 : TEXCOORD6; float4 o7 : TEXCOORD7; };\n"
    "float4 main(VO i) : SV_Target { return t.Sample(s, i.o1.xy); }\n",
    "struct VO { float4 pos : SV_Position; float4 o1 : TEXCOORD1; float4 o2 : TEXCOORD2; float4 o3 : TEXCOORD3;\n"
    "            float4 o4 : TEXCOORD4; float4 o5 : TEXCOORD5; float4 o6 : TEXCOORD6; float4 o7 : TEXCOORD7; };\n"
    "float4 main(VO i) : SV_Target { return float4(i.o1.xy, i.o1.zw); }\n",
};

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) { std::printf("usage: %s hw|warp dumpdir [variant]\n", argv[0]); return 2; }
    const bool warp = !std::strcmp(argv[1], "warp");
    const int variant = argc > 3 ? std::atoi(argv[3]) : 0;
    if (variant < 0 || variant > 2) return 2;
    std::vector<BYTE> vb = readFile(argv[2], "d4_vb0.bin"), cb = readFile(argv[2], "d4_cb0.bin");
    if (vb.size() < 1440 + 6 * 48 || cb.size() < 128) { std::printf("FAIL dump files\n"); return 1; }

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
        FAILED(D3DCompile(kPs[variant], std::strlen(kPs[variant]), "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err))) {
        std::printf("FAIL compile %s\n", err ? (const char *)err->GetBufferPointer() : "");
        return 1;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    const D3D11_INPUT_ELEMENT_DESC el[] = {
        {"P", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"P", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"P", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout *layout = nullptr;
    hr = dev->CreateInputLayout(el, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout);
    if (FAILED(hr)) { std::printf("FAIL layout 0x%08lx\n", (unsigned long)hr); return 1; }

    D3D11_BUFFER_DESC bd = {};
    // argv[7] "whole": upload D2D's whole vertex buffer and bind it at
    // offset 1440 like D2D did, instead of a 6-vertex buffer at offset 0.
    const bool wholeVb = argc > 7 && !std::strcmp(argv[7], "whole");
    // argv[13] "nooverwrite" (with "whole"): a dynamic VB filled with
    // Map(DISCARD) minus the blur's six vertices, referenced by a draw, then
    // those vertices appended with Map(NO_OVERWRITE) (Direct2D's pattern).
    const bool noOverwrite = wholeVb && argc > 13 && !std::strcmp(argv[13], "nooverwrite");
    bd.ByteWidth = wholeVb ? (UINT)vb.size() : 6 * 48; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    if (noOverwrite) { bd.Usage = D3D11_USAGE_DYNAMIC; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; }
    D3D11_SUBRESOURCE_DATA vinit = {vb.data() + (wholeVb ? 0 : 1440), 0, 0};
    ID3D11Buffer *vbuf = nullptr, *cbuf = nullptr;
    dev->CreateBuffer(&bd, noOverwrite ? nullptr : &vinit, &vbuf);
    bd.CPUAccessFlags = 0; bd.Usage = D3D11_USAGE_DEFAULT;
    // argv[15] "cb256": the whole 256-byte constant buffer Direct2D binds (default 128, what the shaders read).
    const bool cb256 = argc > 15 && !std::strcmp(argv[15], "cb256") && cb.size() >= 256;
    bd.ByteWidth = cb256 ? 256 : 128; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    // argv[12] "upd": create the constants as zeros and write the real ones
    // with UpdateSubresource just before the draw, as Direct2D does.
    // "upd2": draw once with zero weights, then update and draw again.
    const bool upd2 = argc > 12 && !std::strcmp(argv[12], "upd2");
    const bool updCb = argc > 12 && (!std::strcmp(argv[12], "upd") || upd2);
    std::vector<BYTE> zeros(256, 0);
    D3D11_SUBRESOURCE_DATA cinit = {updCb ? zeros.data() : cb.data(), 0, 0};
    dev->CreateBuffer(&bd, &cinit, &cbuf);
    // argv[14] "sepcb": separate VS and PS constant buffers, each holding only
    // what its stage reads (VS: c0 and .xy of c2..7; PS: .z of c2..7), so a
    // stage that reads the other stage's buffer gets zeros.
    ID3D11Buffer *cbufPs = cbuf;
    if (argc > 14 && !std::strcmp(argv[14], "sepcb")) {
        std::vector<BYTE> vsOnly(cb.begin(), cb.begin() + 128), psOnly(128, 0);
        for (unsigned k = 2; k < 8; ++k) {
            std::memset(&vsOnly[k * 16 + 8], 0, 4);              // .z
            std::memcpy(&psOnly[k * 16 + 8], &cb[k * 16 + 8], 4); // .z only
        }
        D3D11_SUBRESOURCE_DATA vinit2 = {vsOnly.data(), 0, 0}, pinit2 = {psOnly.data(), 0, 0};
        cbuf->Release();
        dev->CreateBuffer(&bd, &vinit2, &cbuf);
        dev->CreateBuffer(&bd, &pinit2, &cbufPs);
        std::printf("separate VS/PS constant buffers\n");
    }

    // argv[20] N (MB): allocate N MB of 1024x1024 BGRA render targets first, so the
    // pass's textures get the higher GPU addresses a busy client like D2D sees.
    if (argc > 20 && std::atoi(argv[20]) > 0) {
        D3D11_TEXTURE2D_DESC bd2 = {};
        bd2.Width = 1024; bd2.Height = 1024; bd2.MipLevels = 1; bd2.ArraySize = 1;
        bd2.Format = DXGI_FORMAT_B8G8R8A8_UNORM; bd2.SampleDesc.Count = 1;
        bd2.Usage = D3D11_USAGE_DEFAULT; bd2.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        const int count = std::atoi(argv[20]) / 4;
        int made = 0;
        for (int i = 0; i < count; ++i) {
            ID3D11Texture2D *t = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&bd2, nullptr, &t))) {
                ID3D11RenderTargetView *v = nullptr;
                dev->CreateRenderTargetView(t, nullptr, &v);
                const float c0[4] = {0, 0, 0, 0};
                if (v) ctx->ClearRenderTargetView(v, c0);   // make it really allocated
                ++made;
            }
        }
        ctx->Flush();
        std::printf("bloat: %d x 4 MB render targets\n", made);
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 512; td.Height = 512; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    // argv[6] "rt": the source is a render target filled by a draw just
    // before the blur (D2D's intermediate), instead of initial data.
    const bool srcRt = argc > 6 && !std::strcmp(argv[6], "rt");
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (srcRt ? D3D11_BIND_RENDER_TARGET : 0);
    std::vector<unsigned> texels(512 * 512, 0xff3264c8u);  // BGRA bytes c8 64 32 ff = (B200, G100, R50)
    D3D11_SUBRESOURCE_DATA tinit = {texels.data(), 512 * 4, 0};
    ID3D11Texture2D *src = nullptr;
    dev->CreateTexture2D(&td, srcRt ? nullptr : &tinit, &src);
    ID3D11ShaderResourceView *srv = nullptr;
    dev->CreateShaderResourceView(src, nullptr, &srv);
    ID3D11RenderTargetView *srcRtvOut = nullptr;   // for "pingpong"
    ID3D11VertexShader *fillVsOut = nullptr;
    if (srcRt) {
        static const char *kFillVs =
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "  float2 p = float2((id << 1) & 2, id & 2);\n"
            "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n";
        static const char *kFillPs = "float4 main() : SV_Target { return float4(50.0, 100.0, 200.0, 255.0) / 255.0; }\n";
        ID3DBlob *fvb = nullptr, *fpb = nullptr;
        if (FAILED(D3DCompile(kFillVs, std::strlen(kFillVs), "fvs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &fvb, &err)) ||
            FAILED(D3DCompile(kFillPs, std::strlen(kFillPs), "fps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &fpb, &err))) {
            std::printf("FAIL compile fill\n");
            return 1;
        }
        ID3D11VertexShader *fvs = nullptr;
        ID3D11PixelShader *fps = nullptr;
        dev->CreateVertexShader(fvb->GetBufferPointer(), fvb->GetBufferSize(), nullptr, &fvs);
        dev->CreatePixelShader(fpb->GetBufferPointer(), fpb->GetBufferSize(), nullptr, &fps);
        ID3D11RenderTargetView *srcRtv = nullptr;
        dev->CreateRenderTargetView(src, nullptr, &srcRtv);
        srcRtvOut = srcRtv;
        fillVsOut = fvs;
        const float zero[4] = {0, 0, 0, 0};
        ctx->ClearRenderTargetView(srcRtv, zero);
        ctx->OMSetRenderTargets(1, &srcRtv, nullptr);
        D3D11_VIEWPORT fvp = {0, 0, 512, 512, 0, 1};
        ctx->RSSetViewports(1, &fvp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(fvs, nullptr, 0);
        ctx->PSSetShader(fps, nullptr, 0);
        ctx->Draw(3, 0);
        // argv[10] "keeprt": leave the source bound as the render target
        // until the blur pass rebinds the targets (Direct2D's order).
        if (!(argc > 10 && !std::strcmp(argv[10], "keeprt"))) {
            ID3D11RenderTargetView *none = nullptr;
            ctx->OMSetRenderTargets(1, &none, nullptr);
        }
        std::printf("source filled by a draw%s\n", argc > 10 && !std::strcmp(argv[10], "keeprt") ? ", RT kept" : "");
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = (argc > 5 && !std::strcmp(argv[5], "point")) ? D3D11_FILTER_MIN_MAG_MIP_POINT :
                (argc > 5 && !std::strcmp(argv[5], "lmp")) ? D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    // argv[4]: clamp (default) | border (transparent black border) | wrap | mirror
    const char *addr = argc > 4 ? argv[4] : "clamp";
    const D3D11_TEXTURE_ADDRESS_MODE am = !std::strcmp(addr, "border") ? D3D11_TEXTURE_ADDRESS_BORDER :
                                          !std::strcmp(addr, "wrap") ? D3D11_TEXTURE_ADDRESS_WRAP :
                                          !std::strcmp(addr, "mirror") ? D3D11_TEXTURE_ADDRESS_MIRROR :
                                          D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressU = sd.AddressV = sd.AddressW = am;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    std::printf("sampler %s %s\n", addr, sd.Filter == D3D11_FILTER_MIN_MAG_MIP_POINT ? "point" : "linear");
    ID3D11SamplerState *smp = nullptr;
    dev->CreateSamplerState(&sd, &smp);

    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = nullptr, *staging = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);

    const float clear[4] = {0, 0, 0, 0};
    // argv[18] "noclear": never clear the target (Direct2D's fresh intermediates).
    if (!(argc > 18 && !std::strcmp(argv[18], "noclear")))
        ctx->ClearRenderTargetView(rtv, clear);
    else
        std::printf("target not cleared\n");
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0, 0, 512, 512, 0, 1};
    ctx->RSSetViewports(1, &vp);
    if (noOverwrite) {
        D3D11_MAPPED_SUBRESOURCE vm;
        if (FAILED(ctx->Map(vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &vm))) { std::printf("FAIL map discard\n"); return 1; }
        std::memcpy(vm.pData, vb.data(), vb.size());
        std::memset((BYTE *)vm.pData + 1440, 0, 6 * 48);
        ctx->Unmap(vbuf, 0);
        const UINT s48 = 48, o0 = 0;
        ctx->IASetVertexBuffers(0, 1, &vbuf, &s48, &o0);
        std::printf("VB written with DISCARD (blur vertices zeroed)\n");
    }
    // argv[11] "pre": like D2D's 12-vertex pass before the blur, first draw a
    // magenta full-screen triangle into the same target with a trivial
    // shader pair; a blur pass that fails then leaves magenta.
    // argv[16] "depthless": Direct2D's effect passes bind a depth-stencil state with
    // depth test LESS + write while no depth buffer is bound (D3D: no test).
    if (argc > 16 && !std::strcmp(argv[16], "depthless")) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = TRUE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; dd.DepthFunc = D3D11_COMPARISON_LESS;
        ID3D11DepthStencilState *dss = nullptr;
        dev->CreateDepthStencilState(&dd, &dss);
        ctx->OMSetDepthStencilState(dss, 1);
        std::printf("depth LESS + write, no depth buffer\n");
    }
    const bool pre2 = argc > 11 && !std::strcmp(argv[11], "pre2");
    if (argc > 11 && (!std::strcmp(argv[11], "pre") || pre2)) {
        static const char *kPreVs =
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "  float2 p = float2((id << 1) & 2, id & 2);\n"
            "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n";
        // "pre2": the pre-draw also samples the source with the blur's view and sampler.
        const char *kPrePs = pre2 ? "Texture2D t : register(t0); SamplerState s : register(s0);\n"
                                    "float4 main(float4 p : SV_Position) : SV_Target { return float4(1, 0, 1, 1) + t.Sample(s, p.xy / 512) * 0.001; }\n"
                                  : "float4 main() : SV_Target { return float4(1, 0, 1, 1); }\n";
        ID3DBlob *pvb = nullptr, *ppb = nullptr;
        if (FAILED(D3DCompile(kPreVs, std::strlen(kPreVs), "pvs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &pvb, &err)) ||
            FAILED(D3DCompile(kPrePs, std::strlen(kPrePs), "pps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &ppb, &err))) {
            std::printf("FAIL compile pre\n");
            return 1;
        }
        ID3D11VertexShader *pvs = nullptr;
        ID3D11PixelShader *pps = nullptr;
        dev->CreateVertexShader(pvb->GetBufferPointer(), pvb->GetBufferSize(), nullptr, &pvs);
        dev->CreatePixelShader(ppb->GetBufferPointer(), ppb->GetBufferSize(), nullptr, &pps);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(pvs, nullptr, 0);
        ctx->PSSetShader(pps, nullptr, 0);
        if (pre2) { ctx->PSSetShaderResources(0, 1, &srv); ctx->PSSetSamplers(0, 1, &smp); }
        ctx->Draw(3, 0);
        std::printf("pre-draw magenta\n");
    }
    if (noOverwrite) {
        D3D11_MAPPED_SUBRESOURCE vm;
        if (FAILED(ctx->Map(vbuf, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &vm))) { std::printf("FAIL map no-overwrite\n"); return 1; }
        std::memcpy((BYTE *)vm.pData + 1440, vb.data() + 1440, 6 * 48);
        ctx->Unmap(vbuf, 0);
        std::printf("blur vertices appended with NO_OVERWRITE\n");
    }
    const UINT stride = 48, offset = wholeVb ? 1440 : 0;
    ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    if (updCb) {
        ctx->UpdateSubresource(cbuf, 0, nullptr, cb.data(), 0, 0);
        std::printf("constants written by UpdateSubresource\n");
    }
    ctx->VSSetConstantBuffers(0, 1, &cbuf);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cbufPs);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &smp);
    // argv[19] "manysmp": samplers on PS slots 0-15 (slot 0 the real one) and
    // the source view on slots 0-3, as a client that binds whole tables does.
    if (argc > 19 && !std::strcmp(argv[19], "manysmp")) {
        ID3D11SamplerState *table[16] = {smp};
        for (unsigned i = 1; i < 16; ++i) {
            D3D11_SAMPLER_DESC sd2 = sd;
            sd2.AddressU = (i & 1) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_MIRROR;
            sd2.AddressV = (i & 2) ? D3D11_TEXTURE_ADDRESS_BORDER : D3D11_TEXTURE_ADDRESS_CLAMP;
            sd2.Filter = (i & 4) ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd2.MipLODBias = (float)(i & 8);
            dev->CreateSamplerState(&sd2, &table[i]);
        }
        ctx->PSSetSamplers(0, 16, table);
        ID3D11ShaderResourceView *views[4] = {srv, srv, srv, srv};
        ctx->PSSetShaderResources(0, 4, views);
        std::printf("16 samplers and 4 views bound\n");
    }
    // argv[8] "scissor": D2D's rasterizer state (no culling, scissor 0,0-512,512).
    if (argc > 8 && !std::strcmp(argv[8], "scissor")) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE; rd.ScissorEnable = TRUE;
        ID3D11RasterizerState *rs = nullptr;
        dev->CreateRasterizerState(&rd, &rs);
        ctx->RSSetState(rs);
        const D3D11_RECT sc = {0, 0, 512, 512};
        ctx->RSSetScissorRects(1, &sc);
        std::printf("scissor on\n");
    }
    // argv[9] "over": premultiplied source-over blending.
    if (argc > 9 && !std::strcmp(argv[9], "over")) {
        D3D11_BLEND_DESC bld = {};
        bld.RenderTarget[0].BlendEnable = TRUE;
        bld.RenderTarget[0].SrcBlend = bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bld.RenderTarget[0].DestBlend = bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bld.RenderTarget[0].BlendOp = bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ID3D11BlendState *bs = nullptr;
        dev->CreateBlendState(&bld, &bs);
        const float bf[4] = {0, 0, 0, 0};
        ctx->OMSetBlendState(bs, bf, 0xffffffff);
        std::printf("blend over\n");
    }
    if (upd2) {
        // Same batch: weights 0 first (writes transparent), then the real ones.
        ctx->UpdateSubresource(cbuf, 0, nullptr, zeros.data(), 0, 0);
        ctx->Draw(6, 0);
        ctx->UpdateSubresource(cbuf, 0, nullptr, cb.data(), 0, 0);
        std::printf("drew with zero weights, then updated\n");
    }
    ctx->Draw(6, 0);
    // argv[17] "pingpong" (with "rt"): like Direct2D's next pass, render into
    // the source right after the blur read it (write-after-read). A missing
    // dependency lets that write overtake the blur's reads.
    if (argc > 17 && !std::strcmp(argv[17], "pingpong") && srcRtvOut) {
        static const char *kMagPs = "float4 main() : SV_Target { return float4(1, 0, 1, 1); }\n";
        ID3DBlob *mpb = nullptr;
        ID3D11PixelShader *mps = nullptr;
        if (FAILED(D3DCompile(kMagPs, std::strlen(kMagPs), "mps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &mpb, &err))) {
            std::printf("FAIL compile pingpong\n");
            return 1;
        }
        dev->CreatePixelShader(mpb->GetBufferPointer(), mpb->GetBufferSize(), nullptr, &mps);
        ID3D11ShaderResourceView *noSrv = nullptr;
        ctx->PSSetShaderResources(0, 1, &noSrv);
        ctx->OMSetRenderTargets(1, &srcRtvOut, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(fillVsOut, nullptr, 0);
        ctx->PSSetShader(mps, nullptr, 0);
        ctx->Draw(3, 0);
        std::printf("source overwritten with magenta after the blur\n");
    }
    ctx->CopyResource(staging, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { std::printf("FAIL map\n"); return 1; }
    // Inside the quad: NDC x -1..-0.42, y 0.37..0.95 -> pixels x 0..148, y 13..161.
    const int pts[][2] = {{20, 40}, {77, 87}, {140, 150}, {300, 300}};
    for (const auto &pt : pts) {
        const unsigned char *p = (const unsigned char *)m.pData + pt[1] * m.RowPitch + pt[0] * 4;
        std::printf("%s v%d (%d,%d): BGRA (%u, %u, %u, %u)\n", warp ? "warp" : "hw", variant, pt[0], pt[1], p[0], p[1], p[2], p[3]);
    }
    ctx->Unmap(staging, 0);
    return 0;
}

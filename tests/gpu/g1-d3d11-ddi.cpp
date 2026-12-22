/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless check of the D3D11.1 user-mode DDI of the sunxi GPU driver
// (stage 0: the D3D11 runtime drives the d3d10umd frontend through
// D3D11_1DDI_DEVICEFUNCS at feature levels 10_0 / 10_1), or of WARP for
// comparison. One line per check, then PASS or FAIL; exit code 0 / 1.
//
// usage: g1-d3d11-ddi.exe [hw|warp] [out.txt]
//   hw (default): the adapter whose description contains "Allwinner"
//   out.txt: also write the lines to this file
//
// build: aarch64-w64-mingw32-clang++ -O2 -static tools/g1-d3d11-ddi.cpp
//        -ld3d11 -ldxgi -ld3dcompiler -ldxguid -o g1-d3d11-ddi.exe
//
// Which DDI did the runtime choose? User mode cannot ask directly. What
// tells them apart:
//  - ID3D11Device1 is there with either DDI (the Windows 8+ runtime always
//    has it), so its presence alone says nothing;
//  - the D3D11_OPTIONS answers do: the runtime can only report the D3D11.1
//    features that need the driver (ClearView, CopyWithOverlap,
//    ConstantBufferOffsetting, ConstantBufferPartialUpdate,
//    MapNoOverwriteOnDynamicConstantBuffer, DiscardAPIsSeenByDriver,
//    FlagsForUpdateAndCopySeenByDriver) when the driver implements the
//    D3D11.1 DDI. Expected FALSE with the D3D10.1 DDI. The reliable test is
//    the difference between two runs: one as installed (the driver offers
//    the D3D10.x DDI only unless asked), one with the environment variable
//    SUNXI_D3D_DDI=11 set for this process (or C:\ProgramData\sunxi\d3d11ddi
//    present, which is for every new process). The driver also traces
//    "D3D11 DDI 0x000b000f ..." from D3D11FillDxgiFuncs.
//  - OutputMergerLogicOp, DriverConcurrentCreates, DriverCommandLists,
//    TileBasedDeferredRenderer and ComputeShaders_Plus_RawAndStructuredBuffers
//    are FALSE in both cases on the sunxi driver (the driver says so).
// The constant buffer offset and ClearView checks below run only where the
// runtime reports the feature; on the D3D10.1 DDI they are "skipped".
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static FILE *g_out;
static bool g_fail;

static void line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::printf("%s\n", buf);
    std::fflush(stdout);
    if (g_out) {
        std::fprintf(g_out, "%s\n", buf);
        std::fflush(g_out);
    }
}

static void check(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char buf[900];
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    line("%s: %s", ok ? "OK  " : "FAIL", buf);
    if (!ok) g_fail = true;
}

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

static const char *levelName(D3D_FEATURE_LEVEL l)
{
    switch (l) {
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    default: return "other";
    }
}

template <class T> static void release(T *&p)
{
    if (p) p->Release();
    p = nullptr;
}

// One triangle per draw, from SV_VertexID: x in [-0.9, -0.1] in clip space,
// moved right by offset.x; colour and offset come from constant buffer b0.
static const char kVs[] =
    "cbuffer C : register(b0) { float4 color; float4 offset; };\n"
    "struct V { float4 pos : SV_Position; float4 color : COLOR0; };\n"
    "V main(uint id : SV_VertexID) {\n"
    "  float2 p[3] = { float2(-0.9, -0.9), float2(-0.9, 0.9), float2(-0.1, 0.0) };\n"
    "  V v; v.pos = float4(p[id] + offset.xy, 0.5, 1.0); v.color = color; return v;\n"
    "}\n";
static const char kPs[] =
    "float4 main(float4 pos : SV_Position, float4 color : COLOR0) : SV_Target { return color; }\n";

struct Rgba { unsigned r, g, b, a; };

static Rgba toRgba(const float c[4])
{
    Rgba v;
    v.r = (unsigned)(c[0] * 255.0f + 0.5f);
    v.g = (unsigned)(c[1] * 255.0f + 0.5f);
    v.b = (unsigned)(c[2] * 255.0f + 0.5f);
    v.a = (unsigned)(c[3] * 255.0f + 0.5f);
    return v;
}

static bool closeTo(const unsigned char *px, Rgba e)
{
    return std::abs((int)px[0] - (int)e.r) <= 2 && std::abs((int)px[1] - (int)e.g) <= 2 &&
           std::abs((int)px[2] - (int)e.b) <= 2 && std::abs((int)px[3] - (int)e.a) <= 2;
}

// Copies tex (RGBA8, w x h) to a staging texture and checks one pixel per
// entry of the list.
struct Probe { int x, y; Rgba expect; const char *what; };

static void readBack(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, UINT w, UINT h,
                     const Probe *probes, int count, const char *label)
{
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    HRESULT hr = dev->CreateTexture2D(&sd, nullptr, &staging);
    check(SUCCEEDED(hr), "%s: create staging texture (0x%08lx)", label, (unsigned long)hr);
    if (FAILED(hr)) return;
    ctx->CopyResource(staging, tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    check(SUCCEEDED(hr), "%s: map staging texture (0x%08lx)", label, (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        for (int i = 0; i < count; ++i) {
            const unsigned char *px = (const unsigned char *)m.pData + probes[i].y * m.RowPitch + probes[i].x * 4;
            check(closeTo(px, probes[i].expect), "%s: pixel (%d,%d) %s = %u,%u,%u,%u, expected %u,%u,%u,%u", label,
                  probes[i].x, probes[i].y, probes[i].what, px[0], px[1], px[2], px[3], probes[i].expect.r,
                  probes[i].expect.g, probes[i].expect.b, probes[i].expect.a);
        }
        ctx->Unmap(staging, 0);
    }
    staging->Release();
}

static ID3D11Texture2D *makeTarget(ID3D11Device *dev, UINT w, UINT h, ID3D11RenderTargetView **rtv)
{
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *tex = nullptr;
    *rtv = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) return nullptr;
    if (FAILED(dev->CreateRenderTargetView(tex, nullptr, rtv))) {
        tex->Release();
        return nullptr;
    }
    return tex;
}

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    if (argc > 1 && std::strcmp(argv[1], "warp") && std::strcmp(argv[1], "hw")) {
        std::printf("usage: %s [hw|warp] [out.txt]\n", argv[0]);
        return 2;
    }
    if (argc > 2) g_out = std::fopen(argv[2], "w");
    line("g1-d3d11-ddi on %s", warp ? "WARP" : "the Allwinner adapter");

    // 1. Device: ask for everything from 11_1 down; the sunxi driver
    // reports 3D pipeline levels 10_0 and 10_1 only.
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR");
    if (!warp && !adapter) adapter = findAdapter(L"Allwinner");
    if (!warp && !adapter) {
        check(false, "no adapter with \"PowerVR\" or \"Allwinner\" in its description");
        line("FAIL");
        return 1;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels,
                                   4, D3D11_SDK_VERSION, &dev, &level, &ctx);
    check(SUCCEEDED(hr), "D3D11CreateDevice {11_1,11_0,10_1,10_0} (0x%08lx)", (unsigned long)hr);
    if (FAILED(hr)) {
        release(adapter);
        line("FAIL");
        return 1;
    }
    if (warp)
        check(true, "feature level %s", levelName(level));
    else
        check(level == D3D_FEATURE_LEVEL_10_1, "feature level %s (expected 10_1)", levelName(level));

    // 2. ID3D11Device1 / ID3D11DeviceContext1.
    ID3D11Device1 *dev1 = nullptr;
    ID3D11DeviceContext1 *ctx1 = nullptr;
    hr = dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&dev1);
    check(SUCCEEDED(hr), "ID3D11Device1 %s (0x%08lx)", SUCCEEDED(hr) ? "present" : "absent", (unsigned long)hr);
    if (FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1))) ctx1 = nullptr;
    line("info: ID3D11DeviceContext1 %s", ctx1 ? "present" : "absent");

    // 3. Feature answers (see the header comment for what they say about
    // the DDI).
    D3D11_FEATURE_DATA_THREADING th = {};
    hr = dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof th);
    check(SUCCEEDED(hr), "THREADING: DriverConcurrentCreates=%d DriverCommandLists=%d (0x%08lx)",
          th.DriverConcurrentCreates, th.DriverCommandLists, (unsigned long)hr);
    D3D11_FEATURE_DATA_D3D11_OPTIONS opt = {};
    hr = dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opt, sizeof opt);
    check(SUCCEEDED(hr),
          "D3D11_OPTIONS: OutputMergerLogicOp=%d UAVOnlyRenderingForcedSampleCount=%d DiscardAPIsSeenByDriver=%d "
          "FlagsForUpdateAndCopySeenByDriver=%d ClearView=%d CopyWithOverlap=%d ConstantBufferPartialUpdate=%d "
          "ConstantBufferOffsetting=%d MapNoOverwriteOnDynamicConstantBuffer=%d MapNoOverwriteOnDynamicBufferSRV=%d "
          "MultisampleRTVWithForcedSampleCountOne=%d SAD4ShaderInstructions=%d ExtendedDoublesShaderInstructions=%d "
          "ExtendedResourceSharing=%d (0x%08lx)",
          opt.OutputMergerLogicOp, opt.UAVOnlyRenderingForcedSampleCount, opt.DiscardAPIsSeenByDriver,
          opt.FlagsForUpdateAndCopySeenByDriver, opt.ClearView, opt.CopyWithOverlap, opt.ConstantBufferPartialUpdate,
          opt.ConstantBufferOffsetting, opt.MapNoOverwriteOnDynamicConstantBuffer, opt.MapNoOverwriteOnDynamicBufferSRV,
          opt.MultisampleRTVWithForcedSampleCountOne, opt.SAD4ShaderInstructions,
          opt.ExtendedDoublesShaderInstructions, opt.ExtendedResourceSharing, (unsigned long)hr);
    D3D11_FEATURE_DATA_ARCHITECTURE_INFO arch = {};
    hr = dev->CheckFeatureSupport(D3D11_FEATURE_ARCHITECTURE_INFO, &arch, sizeof arch);
    check(SUCCEEDED(hr), "ARCHITECTURE_INFO: TileBasedDeferredRenderer=%d (0x%08lx)", arch.TileBasedDeferredRenderer,
          (unsigned long)hr);
    D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS x4 = {};
    hr = dev->CheckFeatureSupport(D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, &x4, sizeof x4);
    check(SUCCEEDED(hr), "D3D10_X_HARDWARE_OPTIONS: ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x=%d (0x%08lx)",
          x4.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x, (unsigned long)hr);
    if (!warp) {
        check(!opt.OutputMergerLogicOp && !th.DriverCommandLists && !arch.TileBasedDeferredRenderer &&
                  !x4.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x,
              "sunxi answers: no logic op, no driver command lists, not TBDR, no compute on 4.x");
        const bool ddi11_1 = opt.ClearView && opt.CopyWithOverlap && opt.ConstantBufferOffsetting &&
                             opt.DiscardAPIsSeenByDriver && opt.FlagsForUpdateAndCopySeenByDriver;
        line("info: D3D11_OPTIONS look like the %s DDI (ClearView, CopyWithOverlap, ConstantBufferOffsetting, "
             "DiscardAPIsSeenByDriver, FlagsForUpdateAndCopySeenByDriver all %s)",
             ddi11_1 ? "D3D11.1" : "D3D10.x (or a partial D3D11.1)", ddi11_1 ? "TRUE" : "not all TRUE");
    }

    // 4. Render: clear, two triangles, ClearView of a rectangle.
    const UINT W = 256, H = 256;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11Texture2D *target = makeTarget(dev, W, H, &rtv);
    check(target != nullptr, "256x256 RGBA8 render target");
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    hr = D3DCompile(kVs, sizeof kVs - 1, "vs", nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, &err);
    if (SUCCEEDED(hr)) hr = D3DCompile(kPs, sizeof kPs - 1, "ps", nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, &err);
    if (FAILED(hr) && err) line("info: compiler: %s", (const char *)err->GetBufferPointer());
    release(err);
    if (SUCCEEDED(hr)) hr = dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    check(SUCCEEDED(hr), "compile (vs_4_0 / ps_4_0) and create shaders (0x%08lx)", (unsigned long)hr);

    // Constant buffers: cbPlain has the yellow triangle at offset 0;
    // cbOffset has a red one in constants 0..15 and the green one in 16..31
    // (a window has to start at a multiple of 16 constants).
    const float yellow[4] = {1.0f, 1.0f, 0.0f, 1.0f}, green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f}, blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f}, orange[4] = {1.0f, 0.5f, 0.0f, 1.0f};
    float plain[8] = {yellow[0], yellow[1], yellow[2], yellow[3], 0.0f, 0.0f, 0.0f, 0.0f};
    float offs[32 * 4] = {};
    std::memcpy(&offs[0], red, sizeof red);
    std::memcpy(&offs[16 * 4], green, sizeof green);
    offs[17 * 4 + 0] = 1.0f;   // offset.x: the right half
    ID3D11Buffer *cbPlain = nullptr, *cbOffset = nullptr;
    {
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.ByteWidth = sizeof plain;
        D3D11_SUBRESOURCE_DATA init = {plain, 0, 0};
        hr = dev->CreateBuffer(&bd, &init, &cbPlain);
        if (SUCCEEDED(hr)) {
            bd.ByteWidth = sizeof offs;
            init.pSysMem = offs;
            hr = dev->CreateBuffer(&bd, &init, &cbOffset);
        }
        check(SUCCEEDED(hr), "constant buffers (0x%08lx)", (unsigned long)hr);
    }
    ID3D11RasterizerState *rs = nullptr;
    {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        dev->CreateRasterizerState(&rd, &rs);
    }

    bool offsetDrawn = false, clearViewDone = false;
    if (target && vs && ps && cbPlain && cbOffset) {
        ctx->ClearRenderTargetView(rtv, blue);
        D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(rs);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);

        ctx->VSSetConstantBuffers(0, 1, &cbPlain);
        ctx->Draw(3, 0);
        line("info: drew the left triangle (VSSetConstantBuffers)");

        if (ctx1 && opt.ConstantBufferOffsetting) {
            const UINT first = 16, num = 16;
            ctx1->VSSetConstantBuffers1(0, 1, &cbOffset, &first, &num);
            ctx->Draw(3, 0);
            offsetDrawn = true;
            line("info: drew the right triangle (VSSetConstantBuffers1, first constant 16)");
        } else {
            line("skip: VSSetConstantBuffers1 with an offset (ConstantBufferOffsetting FALSE or no context1)");
        }

        if (ctx1 && opt.ClearView) {
            const D3D11_RECT rect = {200, 200, 240, 240};
            ctx1->ClearView(rtv, magenta, &rect, 1);
            clearViewDone = true;
            line("info: ClearView of (200,200)-(240,240)");
        } else {
            line("skip: ClearView (D3D11_OPTIONS.ClearView FALSE or no context1)");
        }
        ctx->OMSetRenderTargets(0, nullptr, nullptr);

        Probe probes[6];
        int n = 0;
        probes[n++] = {10, 10, toRgba(blue), "background"};
        probes[n++] = {40, 128, toRgba(yellow), "left triangle"};
        probes[n++] = {168, 128, offsetDrawn ? toRgba(green) : toRgba(blue),
                       offsetDrawn ? "right triangle" : "background (no right triangle)"};
        probes[n++] = {220, 220, clearViewDone ? toRgba(magenta) : toRgba(blue),
                       clearViewDone ? "inside ClearView rect" : "background (no ClearView)"};
        probes[n++] = {195, 220, toRgba(blue), "left of ClearView rect"};
        probes[n++] = {245, 245, toRgba(blue), "below-right of ClearView rect"};
        readBack(dev, ctx, target, W, H, probes, n, "render");
    }

    // 5. DiscardView: on a scratch target (the contents of a discarded view
    // are undefined), only that the call goes through.
    if (ctx1) {
        ID3D11RenderTargetView *scratchRtv = nullptr;
        ID3D11Texture2D *scratch = makeTarget(dev, 64, 64, &scratchRtv);
        if (scratch) {
            ctx->ClearRenderTargetView(scratchRtv, red);
            ctx1->DiscardView(scratchRtv);
            ctx1->DiscardResource(scratch);
            ctx->Flush();
            hr = dev->GetDeviceRemovedReason();
            check(hr == S_OK, "DiscardView / DiscardResource (device removed reason 0x%08lx)", (unsigned long)hr);
        } else {
            check(false, "scratch target for DiscardView");
        }
        release(scratchRtv);
        release(scratch);
    } else {
        line("skip: DiscardView (no ID3D11DeviceContext1)");
    }

    // 6. Video: not offered at this stage.
    ID3D11VideoDevice *video = nullptr;
    hr = dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&video);
    line("info: ID3D11VideoDevice %s (0x%08lx; absent is expected from the sunxi driver at stage 0)",
         SUCCEEDED(hr) ? "present" : "absent", (unsigned long)hr);
    release(video);

    // 7. Deferred context: the runtime emulates it (no driver command
    // lists); a clear recorded there must land when executed.
    {
        ID3D11DeviceContext *dc = nullptr;
        hr = dev->CreateDeferredContext(0, &dc);
        check(SUCCEEDED(hr), "CreateDeferredContext (0x%08lx)", (unsigned long)hr);
        ID3D11RenderTargetView *rtv2 = nullptr;
        ID3D11Texture2D *t2 = makeTarget(dev, 16, 16, &rtv2);
        if (dc && t2) {
            ctx->ClearRenderTargetView(rtv2, blue);
            dc->ClearRenderTargetView(rtv2, orange);
            ID3D11CommandList *cl = nullptr;
            hr = dc->FinishCommandList(FALSE, &cl);
            check(SUCCEEDED(hr), "FinishCommandList (0x%08lx)", (unsigned long)hr);
            if (cl) {
                ctx->ExecuteCommandList(cl, FALSE);
                cl->Release();
                const Probe probes[] = {{8, 8, toRgba(orange), "deferred clear"}};
                readBack(dev, ctx, t2, 16, 16, probes, 1, "deferred");
            }
        }
        release(rtv2);
        release(t2);
        release(dc);
    }

    hr = dev->GetDeviceRemovedReason();
    check(hr == S_OK, "device not removed at the end (0x%08lx)", (unsigned long)hr);

    release(rs);
    release(cbOffset);
    release(cbPlain);
    release(ps);
    release(vs);
    release(psb);
    release(vsb);
    release(rtv);
    release(target);
    release(ctx1);
    release(dev1);
    release(ctx);
    release(dev);
    release(adapter);

    line("%s", g_fail ? "FAIL" : "PASS");
    if (g_out) std::fclose(g_out);
    return g_fail ? 1 : 0;
}

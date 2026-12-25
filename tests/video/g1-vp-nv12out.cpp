/* SPDX-License-Identifier: GPL-2.0-or-later */
// The D3D11 video processor with an NV12 target: a browser scales video into
// an NV12 swap chain as soon as the screen takes NV12 overlays. sunxi_gpu
// 1.0.0.739 refused the output view (E_INVALIDARG), and Edge restarted its
// GPU process over it: every page lost its WebGL context.
//
// Cases: B8G8R8A8 -> NV12 (four colours), NV12 -> NV12 with the same colour
// space (values must pass unchanged but for the filter, 2 steps), NV12 -> NV12 scaled, a destination
// rectangle over a YCbCr and an RGB background, and the back buffer of an
// NV12 flip swap chain for composition. Every result is read back.
//
// usage: g1-vp-nv12out.exe hw|warp
#include <windows.h>
#include <d3d11_1.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11VideoDevice *g_vd;
static ID3D11VideoContext *g_vc;
static int g_bad;

struct Img { unsigned w, h; std::vector<unsigned char> d; };

static Img solidNv12(unsigned w, unsigned h, int y, int u, int v)
{
    Img i{w, h, std::vector<unsigned char>(w * h * 3 / 2)};
    std::memset(i.d.data(), y, w * h);
    for (unsigned k = 0; k < w * h / 2; k += 2) { i.d[w * h + k] = (unsigned char)u; i.d[w * h + k + 1] = (unsigned char)v; }
    return i;
}

static ID3D11Texture2D *makeTex(DXGI_FORMAT f, unsigned w, unsigned h, const void *data, unsigned pitch, UINT bind)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.BindFlags = bind;
    D3D11_SUBRESOURCE_DATA s = {data, pitch, 0};
    ID3D11Texture2D *t = nullptr;
    const HRESULT hr = g_dev->CreateTexture2D(&d, data ? &s : nullptr, &t);
    if (FAILED(hr)) std::printf("  CreateTexture2D(%d) 0x%08lx\n", (int)f, (unsigned long)hr);
    return t;
}

static Img readNv12(ID3D11Texture2D *t)
{
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    Img i{d.Width, d.Height, std::vector<unsigned char>(d.Width * d.Height * 3 / 2)};
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D *s = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &s))) return i;
    g_ctx->CopyResource(s, t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(s, 0, D3D11_MAP_READ, 0, &m))) {
        for (unsigned y = 0; y < d.Height * 3 / 2; ++y)
            std::memcpy(&i.d[y * d.Width], (const char *)m.pData + y * m.RowPitch, d.Width);
        g_ctx->Unmap(s, 0);
    }
    s->Release();
    return i;
}

struct Opts { const RECT *dst = nullptr; const D3D11_VIDEO_COLOR *bg = nullptr; BOOL bgYcc = FALSE; bool cs = true; };

static HRESULT blt(ID3D11Texture2D *src, ID3D11Texture2D *dst, const Opts &o)
{
    D3D11_TEXTURE2D_DESC sd, dd;
    src->GetDesc(&sd); dst->GetDesc(&dd);
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate.Numerator = cd.OutputFrameRate.Numerator = 60;
    cd.InputFrameRate.Denominator = cd.OutputFrameRate.Denominator = 1;
    cd.InputWidth = sd.Width; cd.InputHeight = sd.Height; cd.OutputWidth = dd.Width; cd.OutputHeight = dd.Height;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    ID3D11VideoProcessorEnumerator *en = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    HRESULT hr = g_vd->CreateVideoProcessorEnumerator(&cd, &en);
    if (FAILED(hr)) return hr;
    UINT sup = 0;
    en->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &sup);
    if (!(sup & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) std::printf("  NV12 output not reported (0x%x)\n", sup);
    hr = g_vd->CreateVideoProcessor(en, 0, &vp);
    if (FAILED(hr)) return hr;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {D3D11_VPOV_DIMENSION_TEXTURE2D, {}};
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id = {};
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ID3D11VideoProcessorOutputView *ov = nullptr;
    ID3D11VideoProcessorInputView *iv = nullptr;
    hr = g_vd->CreateVideoProcessorOutputView(dst, en, &od, &ov);
    if (SUCCEEDED(hr)) hr = g_vd->CreateVideoProcessorInputView(src, en, &id, &iv);
    if (SUCCEEDED(hr)) {
        if (o.cs) {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs = {};
            cs.YCbCr_Matrix = 1; cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            g_vc->VideoProcessorSetStreamColorSpace(vp, 0, &cs);
            g_vc->VideoProcessorSetOutputColorSpace(vp, &cs);
        }
        g_vc->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
        if (o.dst) g_vc->VideoProcessorSetStreamDestRect(vp, 0, TRUE, o.dst);
        if (o.bg) g_vc->VideoProcessorSetOutputBackgroundColor(vp, o.bgYcc, o.bg);
        D3D11_VIDEO_PROCESSOR_STREAM st = {};
        st.Enable = TRUE; st.pInputSurface = iv;
        hr = g_vc->VideoProcessorBlt(vp, ov, 0, 1, &st);
    }
    if (iv) iv->Release();
    if (ov) ov->Release();
    vp->Release(); en->Release();
    return hr;
}

static void at(const Img &i, unsigned x, unsigned y, int o[3])
{
    const unsigned c = i.w * i.h + (y / 2) * i.w + (x & ~1u);
    o[0] = i.d[y * i.w + x]; o[1] = i.d[c]; o[2] = i.d[c + 1];
}

static void expect(const char *what, const Img &i, unsigned x, unsigned y, int ey, int eu, int ev, int tol)
{
    int o[3];
    at(i, x, y, o);
    const bool ok = std::abs(o[0] - ey) <= tol && std::abs(o[1] - eu) <= tol && std::abs(o[2] - ev) <= tol;
    if (!ok) { ++g_bad; std::printf("  %s (%u,%u): %d %d %d, expected %d %d %d\n", what, x, y, o[0], o[1], o[2], ey, eu, ev); }
}

static void bt709(int r, int g, int b, int o[3])
{
    const double R = r / 255.0, G = g / 255.0, B = b / 255.0, Y = 0.2126 * R + 0.7152 * G + 0.0722 * B;
    o[0] = (int)std::lround(16 + 219 * Y);
    o[1] = (int)std::lround(128 + 224 * (B - Y) / 1.8556);
    o[2] = (int)std::lround(128 + 224 * (R - Y) / 1.5748);
}

static bool step(const char *name, HRESULT hr)
{
    std::printf("%s: 0x%08lx\n", name, (unsigned long)hr);
    if (FAILED(hr)) ++g_bad;
    return SUCCEEDED(hr);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    HRESULT hr = D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx);
    if (FAILED(hr) || FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&g_vd))) || FAILED(g_ctx->QueryInterface(IID_PPV_ARGS(&g_vc)))) {
        std::printf("FAIL no video device 0x%08lx\n", (unsigned long)hr);
        return 1;
    }
    const UINT rt = D3D11_BIND_RENDER_TARGET;

    {   // four colours in quadrants of 64x64 each, same size
        static const unsigned col[4] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffc08040};
        std::vector<unsigned> px(128 * 128);
        for (unsigned y = 0; y < 128; ++y) for (unsigned x = 0; x < 128; ++x) px[y * 128 + x] = col[(y / 64) * 2 + x / 64];
        ID3D11Texture2D *s = makeTex(DXGI_FORMAT_B8G8R8A8_UNORM, 128, 128, px.data(), 512, D3D11_BIND_SHADER_RESOURCE | rt);
        ID3D11Texture2D *d = makeTex(DXGI_FORMAT_NV12, 128, 128, nullptr, 0, rt);
        if (s && d && step("BGRA to NV12", blt(s, d, Opts()))) {
            const Img r = readNv12(d);
            for (unsigned q = 0; q < 4; ++q) {
                int e[3];
                bt709((col[q] >> 16) & 255, (col[q] >> 8) & 255, col[q] & 255, e);
                for (unsigned y = 4; y < 60; y += 13) for (unsigned x = 4; x < 60; x += 11)
                    expect("colour", r, (q & 1) * 64 + x, (q >> 1) * 64 + y, e[0], e[1], e[2], 2);
            }
        } else ++g_bad;
    }
    {   // a pattern, NV12 to NV12 unscaled: unchanged, whatever the colour space
        Img p{192, 96, std::vector<unsigned char>(192 * 144)};
        for (unsigned y = 0; y < 144; ++y) for (unsigned x = 0; x < 192; ++x)
            p.d[y * 192 + x] = y < 96 ? (unsigned char)(16 + (x * 3 + y * 5) % 220) : (unsigned char)(90 + ((x & 1) ? y / 2 : x / 4) % 80);
        ID3D11Texture2D *s = makeTex(DXGI_FORMAT_NV12, 192, 96, p.d.data(), 192, D3D11_BIND_SHADER_RESOURCE | rt);
        for (int cs = 0; cs < 2; ++cs) {
            ID3D11Texture2D *d = makeTex(DXGI_FORMAT_NV12, 192, 96, nullptr, 0, rt);
            Opts o; o.cs = cs != 0;
            if (s && d && step(cs ? "NV12 to NV12, BT.709" : "NV12 to NV12, no colour space", blt(s, d, o))) {
                const Img r = readNv12(d);
                unsigned wrong = 0, worst = 0;
                for (size_t k = 0; k < r.d.size(); ++k) { const unsigned e = (unsigned)std::abs(r.d[k] - p.d[k]); if (e > 2) ++wrong; if (e > worst) worst = e; }
                std::printf("  %u of %zu bytes differ by more than 2, worst %u\n", wrong, r.d.size(), worst);
                if (wrong) ++g_bad;
            } else ++g_bad;
        }
    }
    {   // scaled 1920x1080 to 1280x720, as the browser does
        const Img p = solidNv12(1920, 1080, 120, 90, 200);
        ID3D11Texture2D *s = makeTex(DXGI_FORMAT_NV12, 1920, 1080, p.d.data(), 1920, D3D11_BIND_SHADER_RESOURCE | rt);
        ID3D11Texture2D *d = makeTex(DXGI_FORMAT_NV12, 1280, 720, nullptr, 0, rt);
        if (s && d && step("NV12 1080p to 720p", blt(s, d, Opts()))) {
            const Img r = readNv12(d);
            for (unsigned y = 0; y < 720; y += 79) for (unsigned x = 0; x < 1280; x += 97) expect("scaled", r, x, y, 120, 90, 200, 1);
            expect("scaled", r, 1279, 719, 120, 90, 200, 1);
        } else ++g_bad;

        const RECT rc = {320, 180, 960, 540};
        D3D11_VIDEO_COLOR ycc = {}, rgb = {};
        ycc.YCbCr.Y = 60 / 255.0f; ycc.YCbCr.Cb = 160 / 255.0f; ycc.YCbCr.Cr = 70 / 255.0f; ycc.YCbCr.A = 1;
        rgb.RGBA.R = 1; rgb.RGBA.G = 0.5f; rgb.RGBA.B = 0; rgb.RGBA.A = 1;
        int e[3];
        bt709(255, 128, 0, e);
        for (int k = 0; k < 2; ++k) {
            Opts o; o.dst = &rc; o.bg = k ? &rgb : &ycc; o.bgYcc = k ? FALSE : TRUE;
            if (s && d && step(k ? "rectangle on an RGB background" : "rectangle on a YCbCr background", blt(s, d, o))) {
                const Img r = readNv12(d);
                expect("inside", r, 640, 360, 120, 90, 200, 1);
                expect("inside", r, 322, 182, 120, 90, 200, 1);
                for (unsigned q = 0; q < 4; ++q)
                    expect("background", r, (q & 1) ? 1200 : 40, (q >> 1) ? 700 : 20, k ? e[0] : 60, k ? e[1] : 160, k ? e[2] : 70, 2);
                expect("background", r, 316, 360, k ? e[0] : 60, k ? e[1] : 160, k ? e[2] : 70, 2);
            } else ++g_bad;
        }
    }
    if (!warp) {    // the browser's swap chain
        IDXGIDevice *xd = nullptr; IDXGIAdapter *ad = nullptr; IDXGIFactoryMedia *f = nullptr; HANDLE surf = nullptr;
        g_dev->QueryInterface(IID_PPV_ARGS(&xd)); xd->GetAdapter(&ad); ad->GetParent(IID_PPV_ARGS(&f));
        DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &surf);
        DXGI_SWAP_CHAIN_DESC1 sc = {};
        sc.Width = 1280; sc.Height = 720; sc.Format = DXGI_FORMAT_NV12; sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sc.BufferCount = 2; sc.Scaling = DXGI_SCALING_STRETCH;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sc.Flags = DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO;
        IDXGISwapChain1 *ch = nullptr;
        if (step("NV12 swap chain", f->CreateSwapChainForCompositionSurfaceHandle(g_dev, surf, &sc, nullptr, &ch))) {
            for (int n = 0; n < 6; ++n) {
                const Img p = solidNv12(640, 360, 40 + 30 * n, 100 + 5 * n, 150 - 5 * n);
                ID3D11Texture2D *s = makeTex(DXGI_FORMAT_NV12, 640, 360, p.d.data(), 640, D3D11_BIND_SHADER_RESOURCE | rt), *b = nullptr;
                ch->GetBuffer(0, IID_PPV_ARGS(&b));
                hr = blt(s, b, Opts());
                if (FAILED(hr)) { step("swap chain blt", hr); break; }
                const Img r = readNv12(b);
                expect("back buffer", r, 5, 5, 40 + 30 * n, 100 + 5 * n, 150 - 5 * n, 1);
                expect("back buffer", r, 1277, 717, 40 + 30 * n, 100 + 5 * n, 150 - 5 * n, 1);
                b->Release(); s->Release();
                hr = ch->Present(1, 0);
                if (FAILED(hr)) { step("Present", hr); break; }
            }
        }
    }
    std::printf("%s: %d wrong\n", g_bad ? "FAIL" : "PASS", g_bad);
    return g_bad ? 1 : 0;
}

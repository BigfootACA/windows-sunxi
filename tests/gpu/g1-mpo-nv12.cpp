/* SPDX-License-Identifier: MIT */
/*
 * g1-mpo-nv12.cpp - Hardware verification for DE352 MPO3 NV12 YUV->RGB CCSC
 * and ASU/VSU8 hardware scaling on Windows 11 ARM64 (sunxi_gpu).
 *
 * Tests:
 *   1. IDXGIOutput2::SupportsOverlays()
 *   2. IDXGIOutput3::CheckOverlaySupport(DXGI_FORMAT_NV12) -> DIRECT | SCALING
 *   3. IDXGIOutput3::CheckOverlaySupport(DXGI_FORMAT_B8G8R8A8_UNORM) -> DIRECT | SCALING
 *   4. IDXGIOutput4::CheckOverlayColorSpaceSupport(NV12, YCBCR_STUDIO_G22_LEFT_P709)
 *   5. Live Flip-Model DXGI_FORMAT_NV12 SwapChain (640x360 -> 1280x720 2x scaled
 *      or custom --src/--dst) with BT.709 Studio 8-bar test pattern.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif
#include <d3d11.h>
#include <dxgi1_4.h>
#include <dcomp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>

static int g_pass = 0, g_fail = 0;
static void report(bool ok, const char *name, const char *detail)
{
    printf("[%s] %-48s %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    fflush(stdout);
    if (ok) ++g_pass; else ++g_fail;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(h, m, w, l);
}

/* BT.709 Studio (Y:16..235, Cb/Cr:16..240) 8 standard color bars:
 * White, Yellow, Cyan, Green, Magenta, Red, Blue, Black */
struct YuvColor { uint8_t y, u, v; };
static const YuvColor kBt709Bars[8] = {
    { 235, 128, 128 }, /* White   (255,255,255) */
    { 219,  16, 138 }, /* Yellow  (255,255,  0) */
    { 188, 154,  16 }, /* Cyan    (  0,255,255) */
    { 173,  42,  26 }, /* Green   (  0,255,  0) */
    {  78, 214, 230 }, /* Magenta (255,  0,255) */
    {  63, 102, 240 }, /* Red     (255,  0,  0) */
    {  32, 240, 118 }, /* Blue    (  0,  0,255) */
    {  16, 128, 128 }, /* Black   (  0,  0,  0) */
};

static void fillNv12Bars(uint8_t *base, UINT pitch, UINT w, UINT h, UINT frame)
{
    uint8_t *yPlane = base;
    uint8_t *uvPlane = base + (size_t)pitch * h;
    const UINT barW = w / 8u;
    const UINT scanX = (frame * 8u) % w;

    for (UINT y = 0; y < h; ++y) {
        uint8_t *row = yPlane + (size_t)y * pitch;
        const bool inBand = (y >= h * 3u / 4u && y < h * 3u / 4u + 24u);
        for (UINT x = 0; x < w; ++x) {
            UINT bi = (barW ? x / barW : 0u);
            if (bi > 7u) bi = 7u;
            uint8_t yv = kBt709Bars[bi].y;
            if (inBand && x >= scanX && x < scanX + 32u) yv = 235u;
            row[x] = yv;
        }
    }
    for (UINT y = 0; y < h / 2u; ++y) {
        uint8_t *row = uvPlane + (size_t)y * pitch;
        for (UINT x = 0; x < w; x += 2u) {
            UINT bi = (barW ? x / barW : 0u);
            if (bi > 7u) bi = 7u;
            row[x + 0u] = kBt709Bars[bi].u;
            row[x + 1u] = kBt709Bars[bi].v;
        }
    }
}

int main(int argc, char **argv)
{
    typedef BOOL (WINAPI *PFN_SetDpiAware)(HANDLE);
    HMODULE hUser = GetModuleHandleA("user32.dll");
    if (hUser) {
        auto pfn = (PFN_SetDpiAware)GetProcAddress(hUser, "SetProcessDpiAwarenessContext");
        if (pfn) pfn((HANDLE)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
    }
    UINT srcW = 640, srcH = 360;
    UINT dstW = 1280, dstH = 720;
    UINT frames = 90;
    bool fullscreen = false;
    bool useBgra = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--src") && i + 1 < argc) {
            sscanf(argv[++i], "%ux%u", &srcW, &srcH);
        } else if (!strcmp(argv[i], "--dst") && i + 1 < argc) {
            sscanf(argv[++i], "%ux%u", &dstW, &dstH);
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            frames = (UINT)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--fullscreen")) {
            fullscreen = true;
        } else if (!strcmp(argv[i], "--bgra")) {
            useBgra = true;
        }
    }

    IDXGIFactory4 *fac = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&fac);
    if (FAILED(hr) || !fac) { printf("CreateDXGIFactory1 failed 0x%08lx\n", hr); return 1; }

    IDXGIAdapter1 *adp = nullptr;
    fac->EnumAdapters1(0, &adp);
    DXGI_ADAPTER_DESC1 ad = {};
    adp->GetDesc1(&ad);
    printf("Adapter: %ls (src=%ux%u dst=%ux%u frames=%u%s)\n",
           ad.Description, srcW, srcH, dstW, dstH, frames, fullscreen ? " FULLSCREEN" : "");

    const D3D_FEATURE_LEVEL fls[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_10_0;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    hr = D3D11CreateDevice(adp, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                           fls, 3, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr) || !dev) { printf("D3D11CreateDevice failed 0x%08lx\n", hr); return 1; }
    printf("Device FeatureLevel: 0x%x\n", (unsigned)fl);

    IDXGIOutput *out0 = nullptr;
    adp->EnumOutputs(0, &out0);
    IDXGIOutput2 *out2 = nullptr;
    IDXGIOutput3 *out3 = nullptr;
    IDXGIOutput4 *out4 = nullptr;
    if (out0) {
        out0->QueryInterface(__uuidof(IDXGIOutput2), (void **)&out2);
        out0->QueryInterface(__uuidof(IDXGIOutput3), (void **)&out3);
        out0->QueryInterface(__uuidof(IDXGIOutput4), (void **)&out4);
    }

    char msg[160];
    BOOL supOv = out2 ? out2->SupportsOverlays() : FALSE;
    snprintf(msg, sizeof(msg), "SupportsOverlays=%d", (int)supOv);
    report(supOv == TRUE, "IDXGIOutput2::SupportsOverlays", msg);

    UINT nv12Flags = 0, bgraFlags = 0, csFlags = 0;
    HRESULT hrNv12 = out3 ? out3->CheckOverlaySupport(DXGI_FORMAT_NV12, dev, &nv12Flags) : E_NOINTERFACE;
    snprintf(msg, sizeof(msg), "hr=0x%08lx flags=0x%x (DIRECT=%d SCALING=%d)",
             hrNv12, nv12Flags,
             (nv12Flags & DXGI_OVERLAY_SUPPORT_FLAG_DIRECT) ? 1 : 0,
             (nv12Flags & DXGI_OVERLAY_SUPPORT_FLAG_SCALING) ? 1 : 0);
    report(SUCCEEDED(hrNv12) &&
           (nv12Flags & DXGI_OVERLAY_SUPPORT_FLAG_SCALING),
           "CheckOverlaySupport(DXGI_FORMAT_NV12)", msg);

    HRESULT hrBgra = out3 ? out3->CheckOverlaySupport(DXGI_FORMAT_B8G8R8A8_UNORM, dev, &bgraFlags) : E_NOINTERFACE;
    snprintf(msg, sizeof(msg), "hr=0x%08lx flags=0x%x (DIRECT=%d SCALING=%d)",
             hrBgra, bgraFlags,
             (bgraFlags & DXGI_OVERLAY_SUPPORT_FLAG_DIRECT) ? 1 : 0,
             (bgraFlags & DXGI_OVERLAY_SUPPORT_FLAG_SCALING) ? 1 : 0);
    report(SUCCEEDED(hrBgra) &&
           (bgraFlags & DXGI_OVERLAY_SUPPORT_FLAG_SCALING),
           "CheckOverlaySupport(B8G8R8A8_UNORM)", msg);

    HRESULT hrCs = out4 ? out4->CheckOverlayColorSpaceSupport(
        DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, dev, &csFlags) : E_NOINTERFACE;
    snprintf(msg, sizeof(msg), "hr=0x%08lx flags=0x%x", hrCs, csFlags);
    report(SUCCEEDED(hrCs) && (csFlags & DXGI_OVERLAY_COLOR_SPACE_SUPPORT_FLAG_PRESENT),
           "CheckOverlayColorSpace(NV12 BT.709 Studio)", msg);

    UINT fmtSup = 0;
    HRESULT hrFmt = dev->CheckFormatSupport(DXGI_FORMAT_NV12, &fmtSup);
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fmt2 = { DXGI_FORMAT_NV12, 0 };
    dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fmt2, sizeof(fmt2));
    snprintf(msg, sizeof(msg), "hr=0x%08lx sup1=0x%08x sup2=0x%08x (MPO=%d)",
             hrFmt, fmtSup, fmt2.OutFormatSupport2,
             (fmt2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_MULTIPLANE_OVERLAY) ? 1 : 0);
    report(SUCCEEDED(hrFmt) && (fmtSup & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) &&
           (fmt2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_MULTIPLANE_OVERLAY),
           "D3D11 CheckFormatSupport(NV12 + MPO)", msg);

    /* Create visible borderless DirectComposition window for NV12 Composition SwapChain */
    WNDCLASSA wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "SunxiMpoNv12Wnd";
    RegisterClassA(&wc);
    int winX = fullscreen ? 0 : 240;
    int winY = fullscreen ? 0 : 180;
    int winW = fullscreen ? GetSystemMetrics(SM_CXSCREEN) : (int)dstW;
    int winH = fullscreen ? GetSystemMetrics(SM_CYSCREEN) : (int)dstH;
    HWND hwnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP,
                                wc.lpszClassName, "Sunxi DE352 NV12 MPO3",
                                WS_POPUP | WS_VISIBLE, winX, winY, winW, winH,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    IDXGIDevice *dxgiDev = nullptr;
    dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgiDev);
    IDCompositionDevice *dcompDev = nullptr;
    IDCompositionTarget *dcompTarget = nullptr;
    IDCompositionVisual *dcompVisual = nullptr;
    IUnknown *dcompSurf = nullptr;
    HANDLE hSurf = nullptr;
    HRESULT hrDc = DCompositionCreateDevice(dxgiDev, __uuidof(IDCompositionDevice), (void **)&dcompDev);
    if (SUCCEEDED(hrDc) && dcompDev) {
        dcompDev->CreateTargetForHwnd(hwnd, TRUE, &dcompTarget);
        dcompDev->CreateVisual(&dcompVisual);
        typedef HRESULT (WINAPI *PFN_DCompCreateSurfHandle)(DWORD, SECURITY_ATTRIBUTES *, HANDLE *);
        HMODULE hDcomp = LoadLibraryA("dcomp.dll");
        auto pfnCreateSurf = hDcomp ? (PFN_DCompCreateSurfHandle)GetProcAddress(hDcomp, "DCompositionCreateSurfaceHandle") : nullptr;
        if (pfnCreateSurf) {
            pfnCreateSurf(0x0003 /* COMPOSITIONOBJECT_ALL_ACCESS */, nullptr, &hSurf);
        }
    }

    IDXGIFactoryMedia *facMedia = nullptr;
    fac->QueryInterface(__uuidof(IDXGIFactoryMedia), (void **)&facMedia);

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = srcW;
    scd.Height = srcH;
    scd.Format = useBgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_NV12;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 3;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scd.Flags = useBgra ? 0u : DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO;

    IDXGISwapChain1 *sc1 = nullptr;
    hr = E_FAIL;
    if (useBgra) {
        hr = fac->CreateSwapChainForComposition(dev, &scd, nullptr, &sc1);
        if (SUCCEEDED(hr) && sc1) { dcompSurf = sc1; dcompSurf->AddRef(); }
    } else if (facMedia && hSurf) {
        hr = facMedia->CreateSwapChainForCompositionSurfaceHandle(dev, hSurf, &scd, nullptr, &sc1);
        if (FAILED(hr)) {
            scd.Flags = 0;
            hr = facMedia->CreateSwapChainForCompositionSurfaceHandle(dev, hSurf, &scd, nullptr, &sc1);
        }
        if (FAILED(hr)) {
            scd.BufferUsage = DXGI_USAGE_SHADER_INPUT;
            scd.Flags = DXGI_SWAP_CHAIN_FLAG_YUV_VIDEO;
            hr = facMedia->CreateSwapChainForCompositionSurfaceHandle(dev, hSurf, &scd, nullptr, &sc1);
        }
        if (SUCCEEDED(hr) && sc1 && dcompDev && hSurf) {
            dcompDev->CreateSurfaceFromHandle(hSurf, &dcompSurf);
        }
    }
    snprintf(msg, sizeof(msg), "hr=0x%08lx sc=%p dc=0x%08lx surf=%p fmt=%s (%ux%u -> %dx%d)",
             hr, (void *)sc1, hrDc, (void *)dcompSurf, useBgra ? "BGRA" : "NV12", srcW, srcH, winW, winH);
    report(SUCCEEDED(hr) && sc1 && dcompVisual && dcompTarget && dcompSurf,
           "CreateSwapChainForCompositionSurfaceHandle(NV12)", msg);

    if (sc1 && dcompVisual && dcompTarget && dcompSurf) {
        D2D_MATRIX_3X2_F mat = {};
        mat._11 = (float)winW / (float)srcW;
        mat._22 = (float)winH / (float)srcH;
        HRESULT hrC1 = dcompVisual->SetContent(dcompSurf);
        HRESULT hrC2 = dcompVisual->SetTransform(mat);
        HRESULT hrC3 = dcompTarget->SetRoot(dcompVisual);
        HRESULT hrC4 = dcompDev->Commit();
        printf("DComp bind: SetContent=0x%08lx SetTransform=0x%08lx SetRoot=0x%08lx Commit=0x%08lx\n",
               hrC1, hrC2, hrC3, hrC4);

        IDXGISwapChain3 *sc3 = nullptr;
        sc1->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&sc3);
        if (sc3 && !useBgra) {
            HRESULT hrSetCs = sc3->SetColorSpace1(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
            snprintf(msg, sizeof(msg), "SetColorSpace1(BT709_STUDIO) hr=0x%08lx", hrSetCs);
            report(SUCCEEDED(hrSetCs), "SwapChain3::SetColorSpace1(BT.709 Studio)", msg);
        }
        if (sc3) sc3->Release();

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = srcW;
        td.Height = srcH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = useBgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Texture2D *stg = nullptr;
        hr = dev->CreateTexture2D(&td, nullptr, &stg);
        D3D11_TEXTURE2D_DESC rbd = td;
        rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *rb = nullptr;
        dev->CreateTexture2D(&rbd, nullptr, &rb);
        UINT presOk = 0;
        HRESULT lastPresHr = S_OK;
        HRESULT mapHr = E_FAIL, getBufHr = E_FAIL;
        UINT mapPitch = 0;
        unsigned rbY0 = 999, rbY1 = 999, rbU1 = 999, rbV1 = 999;
        static const uint32_t kBgraBars[8] = {
            0xFFFFFFFFu, 0xFFFFFF00u, 0xFF00FFFFu, 0xFF00FF00u,
            0xFFFF00FFu, 0xFFFF0000u, 0xFF0000FFu, 0xFF000000u,
        };
        if (SUCCEEDED(hr) && stg) {
            for (UINT f = 0; f < frames; ++f) {
                MSG m;
                while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageA(&m);
                }
                D3D11_MAPPED_SUBRESOURCE mr = {};
                mapHr = ctx->Map(stg, 0, D3D11_MAP_WRITE, 0, &mr);
                if (SUCCEEDED(mapHr)) {
                    mapPitch = mr.RowPitch;
                    if (useBgra) {
                        const UINT bw = srcW / 8u;
                        for (UINT y = 0; y < srcH; ++y) {
                            uint32_t *row = (uint32_t *)((uint8_t *)mr.pData + (size_t)y * mr.RowPitch);
                            for (UINT x = 0; x < srcW; ++x) {
                                UINT bi = bw ? x / bw : 0u;
                                if (bi > 7u) bi = 7u;
                                row[x] = kBgraBars[bi];
                            }
                        }
                    } else {
                        fillNv12Bars((uint8_t *)mr.pData, mr.RowPitch, srcW, srcH, f);
                    }
                    ctx->Unmap(stg, 0);
                }
                ID3D11Texture2D *bb = nullptr;
                getBufHr = sc1->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
                if (SUCCEEDED(getBufHr) && bb) {
                    ctx->CopyResource(bb, stg);
                    if (f == 0 && rb && !useBgra) {
                        ctx->CopyResource(rb, bb);
                        D3D11_MAPPED_SUBRESOURCE rm = {};
                        if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &rm))) {
                            const uint8_t *p = (const uint8_t *)rm.pData;
                            rbY0 = p[10];
                            rbY1 = p[srcW / 8u + 10];
                            const uint8_t *uv = p + (size_t)rm.RowPitch * srcH;
                            rbU1 = uv[srcW / 8u + 10];
                            rbV1 = uv[srcW / 8u + 11];
                            ctx->Unmap(rb, 0);
                        }
                    }
                    bb->Release();
                }
                lastPresHr = sc1->Present(1, 0);
                if (SUCCEEDED(lastPresHr)) ++presOk;
                else break;
            }
            stg->Release();
        }
        if (rb) rb->Release();
        snprintf(msg, sizeof(msg), "presented=%u/%u lastHr=0x%08lx pitch=%u rb=(Y0=%u Y1=%u U1=%u V1=%u)",
                 presOk, frames, lastPresHr, mapPitch, rbY0, rbY1, rbU1, rbV1);
        report(presOk == frames && SUCCEEDED(mapHr) && SUCCEEDED(getBufHr) && (useBgra || (rbY0 == 235u && rbY1 == 219u)),
               "NV12 Scaled SwapChain Present Loop", msg);
    }
    if (sc1) sc1->Release();
    if (dcompSurf) dcompSurf->Release();
    if (hSurf) CloseHandle(hSurf);
    if (facMedia) facMedia->Release();
    if (dcompVisual) dcompVisual->Release();
    if (dcompTarget) dcompTarget->Release();
    if (dcompDev) dcompDev->Release();
    if (dxgiDev) dxgiDev->Release();

    DestroyWindow(hwnd);
    if (out4) out4->Release();
    if (out3) out3->Release();
    if (out2) out2->Release();
    if (out0) out0->Release();
    ctx->Release();
    dev->Release();
    adp->Release();
    fac->Release();
    printf("SUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

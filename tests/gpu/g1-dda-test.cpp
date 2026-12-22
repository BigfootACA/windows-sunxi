/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-dda-test.cpp — DXGI Desktop Duplication API (DDA) + Zero-Copy GPU Sampling
 *                   & BT.709 RGB->NV12 Compute Pipeline Verification (#76)
 * Works on both 64-bit ARM64 and 32-bit x86 (WOW64) in Session 1.
 *
 * Tests:
 *   D0: IDXGIOutput1::DuplicateOutput on live PowerVR BXM-4-64 MC1 desktop
 *   D1: Live DWM desktop frame capture + DirtyRects/MoveRects metadata check
 *   D2: Zero-copy GPU SRV sampling of duplicated desktop texture -> verify
 *       captured pixels match our live test window (R=0x22, G=0x99, B=0xEE)
 *   D3: Zero-copy GPU BT.709 RGB->NV12 (Y + UV) Compute Shader directly on
 *       duplicated 4K desktop texture -> verify BT.709 Y/U/V values
 *   D4: Sustained 30-frame animated DDA capture + GPU NV12 CS loop (throughput,
 *       zero errors, clean ReleaseFrame)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vector>

using Microsoft::WRL::ComPtr;

static COLORREF g_WndColor = RGB(0x22, 0x99, 0xEE);

static LRESULT CALLBACK DdaWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        HBRUSH br = CreateSolidBrush(g_WndColor);
        FillRect(hdc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND CreateColorWindow(int x, int y, int w, int h) {
    static bool reg = false;
    HINSTANCE hi = GetModuleHandleA(NULL);
    if (!reg) {
        WNDCLASSA wc = {};
        wc.lpfnWndProc = DdaWndProc;
        wc.hInstance = hi;
        wc.lpszClassName = "SunxiDdaTestWnd";
        RegisterClassA(&wc);
        reg = true;
    }
    HWND hwnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                                "SunxiDdaTestWnd", "SunxiDdaTest",
                                WS_POPUP | WS_VISIBLE,
                                x, y, w, h, NULL, NULL, hi, NULL);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    return hwnd;
}

static void PumpMsgs() {
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
}

/* Compute shader: directly samples duplicated desktop SRV (BGRA8) at (offX, offY)
 * and outputs:
 *   - 64x64 RGBA8 crop (for exact color verification)
 *   - BT.709 NV12 Y (half-res or full-res tile) and interleaved UV */
static const char kCropCsHlsl[] = R"(
Texture2D<float4> DesktopTex : register(t0);
RWTexture2D<float4> OutCrop  : register(u0);
cbuffer Params : register(b0) {
    uint OffX;
    uint OffY;
    uint OutW;
    uint OutH;
};
[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= OutW || dtid.y >= OutH) return;
    float4 c = DesktopTex.Load(int3(OffX + dtid.x, OffY + dtid.y, 0));
    OutCrop[dtid.xy] = c;
}
)";

/* BT.709 Studio-range RGB -> NV12 Compute Shader packed into R32_UINT UAVs:
 *   OutY4  (DstW/4 x DstH, R32_UINT): 4 horizontal Y bytes packed per uint
 *   OutUV2 (DstW/4 x DstH/2, R32_UINT): 2 interleaved (U,V) pairs packed per uint
 * Standard D3D11 FL 11_0/11_1 32-bit typed UAVs (4x fewer UAV stores). */
static const char kNv12CsHlsl[] = R"(
Texture2D<float4> DesktopTex : register(t0);
RWTexture2D<uint> OutY4      : register(u0);
RWTexture2D<uint> OutUV2     : register(u1);
cbuffer Params : register(b0) {
    uint SrcW;
    uint SrcH;
    uint DstW;
    uint DstH;
};
uint ToByte(float v) {
    return (uint)clamp(round(v), 0.0, 255.0);
}
[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    uint qx = dtid.x; /* 4 output pixels horizontally */
    uint cy = dtid.y; /* 2 output pixels vertically */
    if (qx * 4 >= DstW || cy * 2 >= DstH) return;

    uint yRow0 = 0;
    uint yRow1 = 0;
    float3 sumLeft = float3(0.0, 0.0, 0.0);
    float3 sumRight = float3(0.0, 0.0, 0.0);

    [unroll]
    for (uint dx = 0; dx < 4; ++dx) {
        uint ox = qx * 4 + dx;
        uint sx = (ox * SrcW) / DstW;
        uint sy0 = ((cy * 2 + 0) * SrcH) / DstH;
        uint sy1 = ((cy * 2 + 1) * SrcH) / DstH;
        float3 c0 = DesktopTex.Load(int3(sx, sy0, 0)).rgb;
        float3 c1 = DesktopTex.Load(int3(sx, sy1, 0)).rgb;
        uint y0 = ToByte(16.0 + 219.0 * dot(c0, float3(0.2126, 0.7152, 0.0722)));
        uint y1 = ToByte(16.0 + 219.0 * dot(c1, float3(0.2126, 0.7152, 0.0722)));
        yRow0 |= (y0 << (dx * 8));
        yRow1 |= (y1 << (dx * 8));
        if (dx < 2) sumLeft += c0 + c1;
        else        sumRight += c0 + c1;
    }
    OutY4[uint2(qx, cy * 2 + 0)] = yRow0;
    OutY4[uint2(qx, cy * 2 + 1)] = yRow1;

    float3 aL = sumLeft * 0.25;
    float3 aR = sumRight * 0.25;
    uint u0 = ToByte(128.0 + 224.0 * (-0.1146 * aL.r - 0.3854 * aL.g + 0.5000 * aL.b));
    uint v0 = ToByte(128.0 + 224.0 * ( 0.5000 * aL.r - 0.4542 * aL.g - 0.0458 * aL.b));
    uint u1 = ToByte(128.0 + 224.0 * (-0.1146 * aR.r - 0.3854 * aR.g + 0.5000 * aR.b));
    uint v1 = ToByte(128.0 + 224.0 * ( 0.5000 * aR.r - 0.4542 * aR.g - 0.0458 * aR.b));
    OutUV2[uint2(qx, cy)] = u0 | (v0 << 8) | (u1 << 16) | (v1 << 24);
}
)";

static bool CompileCs(ID3D11Device *dev, const char *src, ComPtr<ID3D11ComputeShader> &outCs) {
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, "main", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        printf("  D3DCompile failed hr=0x%08lx: %s\n", (unsigned long)hr,
               err ? (const char *)err->GetBufferPointer() : "");
        return false;
    }
    hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &outCs);
    return SUCCEEDED(hr);
}

int main() {
    int pass = 0, fail = 0;
    printf("=== g1-dda-test (#76 DXGI Desktop Duplication + Zero-Copy NV12 CS) [%u-bit] ===\n",
           (unsigned)(sizeof(void *) * 8));

    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        printf("FAIL: CreateDXGIFactory1\n");
        return 1;
    }

    ComPtr<IDXGIAdapter1> adp;
    ComPtr<IDXGIOutput> out0;
    DXGI_ADAPTER_DESC1 adesc = {};
    for (UINT i = 0; fac->EnumAdapters1(i, &adp) == S_OK; ++i) {
        adp->GetDesc1(&adesc);
        if (!(adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && adp->EnumOutputs(0, &out0) == S_OK)
            break;
        adp.Reset();
    }
    if (!adp || !out0) {
        printf("FAIL: no hardware adapter with active output (must run in Session 1)\n");
        return 1;
    }

    D3D_FEATURE_LEVEL reqLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL gotFl = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(adp.Get(), D3D_DRIVER_TYPE_UNKNOWN, NULL, 0,
                                   reqLevels, 2, D3D11_SDK_VERSION, &dev, &gotFl, &ctx);
    if (FAILED(hr)) {
        printf("FAIL: D3D11CreateDevice hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    /* Wake display and keep it awake during capture test */
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    mouse_event(MOUSEEVENTF_MOVE, 12, 12, 0, 0);
    Sleep(50);
    mouse_event(MOUSEEVENTF_MOVE, (DWORD)-12, (DWORD)-12, 0, 0);

    ComPtr<IDXGIOutput1> out1;
    ComPtr<IDXGIOutputDuplication> dupl;
    hr = out0.As(&out1);
    if (SUCCEEDED(hr)) hr = out1->DuplicateOutput(dev.Get(), &dupl);
    DXGI_OUTDUPL_DESC ddesc = {};
    if (SUCCEEDED(hr) && dupl) dupl->GetDesc(&ddesc);

    bool d0Ok = SUCCEEDED(hr) && dupl && ddesc.ModeDesc.Width > 0 && ddesc.ModeDesc.Height > 0;
    printf("[%s] D0_DuplicateOutput_Init         hr=0x%08lx fl=0x%x mode=%ux%u fmt=%u\n",
           d0Ok ? "PASS" : "FAIL", (unsigned long)hr, (unsigned)gotFl,
           ddesc.ModeDesc.Width, ddesc.ModeDesc.Height, (unsigned)ddesc.ModeDesc.Format);
    if (d0Ok) pass++; else { fail++; printf("\nSUMMARY: %d PASS, %d FAIL\n", pass, fail); return 1; }

    /* Show a bright topmost D3D11 swapchain window at (120, 120) size 256x256
     * so DWM actively composites every frame regardless of idle screen state. */
    const int wx = 120, wy = 120, ww = 256, wh = 256;
    HWND hwnd = CreateColorWindow(wx, wy, ww, wh);
    ComPtr<IDXGIFactory2> fac2;
    ComPtr<IDXGISwapChain1> wndSc;
    ComPtr<ID3D11RenderTargetView> wndRtv;
    if (SUCCEEDED(fac.As(&fac2))) {
        DXGI_SWAP_CHAIN_DESC1 scd = {};
        scd.Width = ww; scd.Height = wh;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (SUCCEEDED(fac2->CreateSwapChainForHwnd(dev.Get(), hwnd, &scd, NULL, NULL, &wndSc))) {
            ComPtr<ID3D11Texture2D> bb;
            if (SUCCEEDED(wndSc->GetBuffer(0, IID_PPV_ARGS(&bb))))
                dev->CreateRenderTargetView(bb.Get(), NULL, &wndRtv);
        }
    }
    auto drawWndColor = [&](BYTE cr, BYTE cg, BYTE cb) {
        g_WndColor = RGB(cr, cg, cb);
        if (wndSc && wndRtv) {
            float col[4] = { cr / 255.0f, cg / 255.0f, cb / 255.0f, 1.0f };
            ctx->ClearRenderTargetView(wndRtv.Get(), col);
            wndSc->Present(0, 0);
        } else {
            InvalidateRect(hwnd, NULL, TRUE);
            UpdateWindow(hwnd);
        }
        PumpMsgs();
    };
    SetWindowPos(hwnd, HWND_TOPMOST, wx, wy, ww, wh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    for (int i = 0; i < 6; ++i) {
        drawWndColor(0x22, 0x99, 0xEE);
        Sleep(35);
    }
    /* Drain any initial pre-window stale frame so D1/D2 always capture our live topmost window */
    {
        ComPtr<IDXGIResource> warmRes;
        DXGI_OUTDUPL_FRAME_INFO warmFi = {};
        if (SUCCEEDED(dupl->AcquireNextFrame(100, &warmFi, &warmRes))) {
            warmRes.Reset();
            dupl->ReleaseFrame();
        }
    }

    /* Acquire a real updated desktop frame (retry on WAIT_TIMEOUT and ACCESS_LOST) */
    ComPtr<IDXGIResource> deskRes;
    ComPtr<ID3D11Texture2D> deskTex;
    DXGI_OUTDUPL_FRAME_INFO finfo = {};
    UINT dirtyCount = 0, moveCount = 0;
    bool gotFrame = false;
    HRESULT lastAcqHr = S_OK;
    DWM_TIMING_INFO dti0 = {}, dti1 = {};
    dti0.cbSize = sizeof(dti0); dti1.cbSize = sizeof(dti1);
    HRESULT hrDti0 = DwmGetCompositionTimingInfo(NULL, &dti0);
    for (int attempt = 0; attempt < 25; ++attempt) {
        drawWndColor(0x22, 0x99, 0xEE);
        if ((attempt & 3) == 1) mouse_event(MOUSEEVENTF_MOVE, 4, 0, 0, 0);
        if ((attempt & 3) == 3) mouse_event(MOUSEEVENTF_MOVE, (DWORD)-4, 0, 0, 0);
        hr = dupl->AcquireNextFrame(250, &finfo, &deskRes);
        lastAcqHr = hr;
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            dupl.Reset();
            Sleep(100);
            if (FAILED(out1->DuplicateOutput(dev.Get(), &dupl)) || !dupl) break;
            continue;
        }
        if (FAILED(hr)) break;
        if (finfo.LastPresentTime.QuadPart != 0 || attempt >= 5) {
            if (finfo.TotalMetadataBufferSize > 0) {
                std::vector<uint8_t> meta(finfo.TotalMetadataBufferSize);
                UINT mb = 0;
                if (SUCCEEDED(dupl->GetFrameMoveRects((UINT)meta.size(), (DXGI_OUTDUPL_MOVE_RECT *)meta.data(), &mb)))
                    moveCount = mb / sizeof(DXGI_OUTDUPL_MOVE_RECT);
                UINT db = 0;
                if (SUCCEEDED(dupl->GetFrameDirtyRects((UINT)meta.size(), (RECT *)meta.data(), &db)))
                    dirtyCount = db / sizeof(RECT);
            }
            if (SUCCEEDED(deskRes.As(&deskTex))) gotFrame = true;
            break;
        }
        deskRes.Reset();
        dupl->ReleaseFrame();
    }
    HRESULT hrDti1 = DwmGetCompositionTimingInfo(NULL, &dti1);
    printf("  diag: wndSc=%d dtiHr=(0x%08lx,0x%08lx) cRef=(%llu->%llu) cFrm=(%llu->%llu) mouseT=%lld\n",
           wndSc ? 1 : 0, (unsigned long)hrDti0, (unsigned long)hrDti1,
           (unsigned long long)dti0.cRefresh, (unsigned long long)dti1.cRefresh,
           (unsigned long long)dti0.cFrame, (unsigned long long)dti1.cFrame,
           (long long)finfo.LastMouseUpdateTime.QuadPart);

    D3D11_TEXTURE2D_DESC td = {};
    if (gotFrame) deskTex->GetDesc(&td);
    bool d1Ok = gotFrame && td.Width == ddesc.ModeDesc.Width && td.Height == ddesc.ModeDesc.Height;
    printf("[%s] D1_LiveCapture_And_Metadata     got=%d hr=0x%08lx tex=%ux%u fmt=%u dirty=%u move=%u pres=%lld\n",
           d1Ok ? "PASS" : "FAIL", (int)gotFrame, (unsigned long)lastAcqHr, td.Width, td.Height, (unsigned)td.Format,
           dirtyCount, moveCount, (long long)finfo.LastPresentTime.QuadPart);
    if (d1Ok) pass++; else fail++;

    ComPtr<ID3D11ComputeShader> csCrop, csNv12;
    bool csOk = CompileCs(dev.Get(), kCropCsHlsl, csCrop) && CompileCs(dev.Get(), kNv12CsHlsl, csNv12);

    /* D2: Zero-copy GPU SRV sampling directly from duplicated desktop texture */
    if (d1Ok && csOk) {
        ComPtr<ID3D11ShaderResourceView> srv;
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = td.Format;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        hr = dev->CreateShaderResourceView(deskTex.Get(), &srvd, &srv);

        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width = 64; cd.Height = 64; cd.MipLevels = 1; cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        cd.SampleDesc.Count = 1;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> cropTex;
        ComPtr<ID3D11UnorderedAccessView> cropUav;
        if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&cd, NULL, &cropTex);
        if (SUCCEEDED(hr)) hr = dev->CreateUnorderedAccessView(cropTex.Get(), NULL, &cropUav);

        uint32_t cbData[4] = { (uint32_t)(wx + 64), (uint32_t)(wy + 64), 64u, 64u };
        D3D11_BUFFER_DESC cbd = { sizeof(cbData), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        D3D11_SUBRESOURCE_DATA cbs = { cbData, 0, 0 };
        ComPtr<ID3D11Buffer> cb;
        if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&cbd, &cbs, &cb);

        int r = -1, g = -1, b = -1, a = -1;
        int matchPx = 0;
        if (SUCCEEDED(hr)) {
            ID3D11ShaderResourceView *srvs[1] = { srv.Get() };
            ID3D11UnorderedAccessView *uavs[1] = { cropUav.Get() };
            ID3D11Buffer *cbsArr[1] = { cb.Get() };
            ctx->CSSetShader(csCrop.Get(), NULL, 0);
            ctx->CSSetShaderResources(0, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, NULL);
            ctx->CSSetConstantBuffers(0, 1, cbsArr);
            ctx->Dispatch(8, 8, 1);
            ID3D11ShaderResourceView *nullS[1] = { NULL };
            ID3D11UnorderedAccessView *nullU[1] = { NULL };
            ctx->CSSetShaderResources(0, 1, nullS);
            ctx->CSSetUnorderedAccessViews(0, 1, nullU, NULL);

            D3D11_TEXTURE2D_DESC sd = cd;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stag;
            dev->CreateTexture2D(&sd, NULL, &stag);
            ctx->CopyResource(stag.Get(), cropTex.Get());
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (SUCCEEDED(ctx->Map(stag.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                const uint8_t *p0 = (const uint8_t *)map.pData + 32 * map.RowPitch + 32 * 4;
                r = p0[0]; g = p0[1]; b = p0[2]; a = p0[3];
                for (int y = 0; y < 64; ++y) {
                    const uint8_t *row = (const uint8_t *)map.pData + y * map.RowPitch;
                    for (int x = 0; x < 64; ++x) {
                        if (abs((int)row[x*4+0] - 0x22) <= 4 &&
                            abs((int)row[x*4+1] - 0x99) <= 4 &&
                            abs((int)row[x*4+2] - 0xEE) <= 4)
                            matchPx++;
                    }
                }
                ctx->Unmap(stag.Get(), 0);
            }
        }
        bool d2Ok = SUCCEEDED(hr) && matchPx >= 3900; /* >=95% of 4096 pixels match our window */
        printf("[%s] D2_ZeroCopy_GPU_Desktop_Sample  hr=0x%08lx px=(%d,%d,%d,%d) match=%d/4096\n",
               d2Ok ? "PASS" : "FAIL", (unsigned long)hr, r, g, b, a, matchPx);
        if (d2Ok) pass++; else fail++;
    } else {
        printf("[FAIL] D2_ZeroCopy_GPU_Desktop_Sample  skipped (d1=%d cs=%d)\n", (int)d1Ok, (int)csOk);
        fail++;
    }

    /* Prepare 1920x1080 packed NV12 GPU UAV targets (Y4=480x1080 R32_UINT, UV2=480x540 R32_UINT) */
    const uint32_t nvW = 1920, nvH = 1080;
    ComPtr<ID3D11Texture2D> texY, texUV, stagY, stagUV;
    ComPtr<ID3D11UnorderedAccessView> uavY, uavUV;
    ComPtr<ID3D11Buffer> nvCb;
    bool nvInit = false;
    if (d1Ok && csOk) {
        D3D11_TEXTURE2D_DESC yd = {};
        yd.Width = nvW / 4; yd.Height = nvH; yd.MipLevels = 1; yd.ArraySize = 1;
        yd.Format = DXGI_FORMAT_R32_UINT; yd.SampleDesc.Count = 1;
        yd.Usage = D3D11_USAGE_DEFAULT; yd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        D3D11_TEXTURE2D_DESC uvd = yd;
        uvd.Width = nvW / 4; uvd.Height = nvH / 2; uvd.Format = DXGI_FORMAT_R32_UINT;

        HRESULT h1 = dev->CreateTexture2D(&yd, NULL, &texY);
        HRESULT h2 = dev->CreateTexture2D(&uvd, NULL, &texUV);
        HRESULT h3 = SUCCEEDED(h1) ? dev->CreateUnorderedAccessView(texY.Get(), NULL, &uavY) : h1;
        HRESULT h4 = SUCCEEDED(h2) ? dev->CreateUnorderedAccessView(texUV.Get(), NULL, &uavUV) : h2;

        yd.Usage = D3D11_USAGE_STAGING; yd.BindFlags = 0; yd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        uvd.Usage = D3D11_USAGE_STAGING; uvd.BindFlags = 0; uvd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT h5 = dev->CreateTexture2D(&yd, NULL, &stagY);
        HRESULT h6 = dev->CreateTexture2D(&uvd, NULL, &stagUV);

        uint32_t nvParams[4] = { td.Width, td.Height, nvW, nvH };
        D3D11_BUFFER_DESC cbd = { sizeof(nvParams), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        D3D11_SUBRESOURCE_DATA cbs = { nvParams, 0, 0 };
        HRESULT h7 = dev->CreateBuffer(&cbd, &cbs, &nvCb);
        nvInit = SUCCEEDED(h1) && SUCCEEDED(h2) && SUCCEEDED(h3) && SUCCEEDED(h4) &&
                 SUCCEEDED(h5) && SUCCEEDED(h6) && SUCCEEDED(h7);
    }

    /* D3: Zero-copy 4K Desktop SRV -> 1080p BT.709 NV12 Compute Shader verification */
    int d3Y = -1;
    if (d1Ok && nvInit) {
        ComPtr<ID3D11ShaderResourceView> srv;
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = td.Format;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        hr = dev->CreateShaderResourceView(deskTex.Get(), &srvd, &srv);
        if (SUCCEEDED(hr)) {
            ID3D11ShaderResourceView *srvs[1] = { srv.Get() };
            ID3D11UnorderedAccessView *uavs[2] = { uavY.Get(), uavUV.Get() };
            ID3D11Buffer *cbsArr[1] = { nvCb.Get() };
            ctx->CSSetShader(csNv12.Get(), NULL, 0);
            ctx->CSSetShaderResources(0, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, NULL);
            ctx->CSSetConstantBuffers(0, 1, cbsArr);
            ctx->Dispatch((nvW / 4 + 7) / 8, (nvH / 2 + 7) / 8, 1);
            ID3D11ShaderResourceView *nullS[1] = { NULL };
            ID3D11UnorderedAccessView *nullU[2] = { NULL, NULL };
            ctx->CSSetShaderResources(0, 1, nullS);
            ctx->CSSetUnorderedAccessViews(0, 2, nullU, NULL);

            ctx->CopyResource(stagY.Get(), texY.Get());
            ctx->CopyResource(stagUV.Get(), texUV.Get());
            D3D11_MAPPED_SUBRESOURCE mY = {}, mUV = {};
            int yv = -1, uv_u = -1, uv_v = -1;
            uint32_t oy = (uint32_t)((wy + wh / 2) * nvH / td.Height);
            uint32_t ox = (uint32_t)((wx + ww / 2) * nvW / td.Width);
            if (SUCCEEDED(ctx->Map(stagY.Get(), 0, D3D11_MAP_READ, 0, &mY))) {
                yv = ((const uint8_t *)mY.pData)[oy * mY.RowPitch + ox];
                ctx->Unmap(stagY.Get(), 0);
            }
            if (SUCCEEDED(ctx->Map(stagUV.Get(), 0, D3D11_MAP_READ, 0, &mUV))) {
                const uint8_t *p = (const uint8_t *)mUV.pData + (oy / 2) * mUV.RowPitch + (ox / 2) * 2;
                uv_u = p[0]; uv_v = p[1];
                ctx->Unmap(stagUV.Get(), 0);
            }
            d3Y = yv;
            bool d3Ok = abs(yv - 131) <= 5 && abs(uv_u - 177) <= 5 && abs(uv_v - 72) <= 5;
            printf("[%s] D3_ZeroCopy_4K_To_1080p_NV12_CS yuv=(%d,%d,%d) exp=(131,177,72) at (%u,%u)\n",
                   d3Ok ? "PASS" : "FAIL", yv, uv_u, uv_v, ox, oy);
            if (d3Ok) pass++; else fail++;
        } else {
            printf("[FAIL] D3_ZeroCopy_4K_To_1080p_NV12_CS srv hr=0x%08lx\n", (unsigned long)hr);
            fail++;
        }
    } else {
        printf("[FAIL] D3_ZeroCopy_4K_To_1080p_NV12_CS skipped (nvInit=%d)\n", (int)nvInit);
        fail++;
    }

    /* Release first frame before D4 sustained loop */
    deskTex.Reset();
    deskRes.Reset();
    if (gotFrame) dupl->ReleaseFrame();

    /* D4: Sustained 30-frame live desktop capture + 1080p NV12 GPU Compute loop + SLC coherency check */
    if (d1Ok && nvInit) {
        ComPtr<ID3D11Query> qDone;
        D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
        dev->CreateQuery(&qd, &qDone);

        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        int captured = 0, errors = 0;
        double gpuCsMs = 0.0;
        for (int i = 0; i < 30; ++i) {
            /* Animate window color strongly toward bright yellow RGB(240, 220, 30) (Y~207)
             * to verify live multi-frame G2D->SLC coherency. */
            const BYTE cr = (i < 15) ? (BYTE)(0x22 + i * 10) : 240;
            const BYTE cg = (i < 15) ? (BYTE)(0x99 + i * 4) : 220;
            const BYTE cb = (i < 15) ? (BYTE)(0xEE - i * 8) : 30;
            drawWndColor(cr, cg, cb);

            ComPtr<IDXGIResource> r;
            DXGI_OUTDUPL_FRAME_INFO fi = {};
            hr = dupl->AcquireNextFrame(250, &fi, &r);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                continue;
            }
            if (FAILED(hr)) {
                errors++;
                break;
            }
            ComPtr<ID3D11Texture2D> ft;
            if (SUCCEEDED(r.As(&ft))) {
                LARGE_INTEGER g0, g1;
                QueryPerformanceCounter(&g0);
                ComPtr<ID3D11ShaderResourceView> srv;
                D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
                srvd.Format = td.Format;
                srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvd.Texture2D.MipLevels = 1;
                if (SUCCEEDED(dev->CreateShaderResourceView(ft.Get(), &srvd, &srv))) {
                    ID3D11ShaderResourceView *srvs[1] = { srv.Get() };
                    ID3D11UnorderedAccessView *uavs[2] = { uavY.Get(), uavUV.Get() };
                    ID3D11Buffer *cbsArr[1] = { nvCb.Get() };
                    ctx->CSSetShader(csNv12.Get(), NULL, 0);
                    ctx->CSSetShaderResources(0, 1, srvs);
                    ctx->CSSetUnorderedAccessViews(0, 2, uavs, NULL);
                    ctx->CSSetConstantBuffers(0, 1, cbsArr);
                    ctx->Dispatch((nvW / 4 + 7) / 8, (nvH / 2 + 7) / 8, 1);
                    ID3D11ShaderResourceView *nullS[1] = { NULL };
                    ID3D11UnorderedAccessView *nullU[2] = { NULL, NULL };
                    ctx->CSSetShaderResources(0, 1, nullS);
                    ctx->CSSetUnorderedAccessViews(0, 2, nullU, NULL);
                    ctx->End(qDone.Get());
                    ctx->Flush();
                    BOOL done = FALSE;
                    while (ctx->GetData(qDone.Get(), &done, sizeof(done), 0) == S_FALSE)
                        SwitchToThread();
                    QueryPerformanceCounter(&g1);
                    gpuCsMs += (double)(g1.QuadPart - g0.QuadPart) * 1000.0 / (double)freq.QuadPart;
                    captured++;
                } else {
                    errors++;
                }
            } else {
                errors++;
            }
            ft.Reset();
            r.Reset();
            dupl->ReleaseFrame();
        }
        QueryPerformanceCounter(&t1);
        double totalMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        double avgCs = captured ? (gpuCsMs / captured) : 0.0;
        double capFps = (totalMs > 0.1) ? (captured * 1000.0 / totalMs) : 0.0;

        /* Verify final frame Y moved from ~131 (blue) to ~207 (yellow) -> proves live G2D->SLC coherency */
        int lastY = -1;
        ctx->CopyResource(stagY.Get(), texY.Get());
        D3D11_MAPPED_SUBRESOURCE mY = {};
        uint32_t oy = (uint32_t)((wy + wh / 2) * nvH / td.Height);
        uint32_t ox = (uint32_t)((wx + ww / 2) * nvW / td.Width);
        if (SUCCEEDED(ctx->Map(stagY.Get(), 0, D3D11_MAP_READ, 0, &mY))) {
            lastY = ((const uint8_t *)mY.pData)[oy * mY.RowPitch + ox];
            ctx->Unmap(stagY.Get(), 0);
        }
        bool coherent = (lastY > d3Y + 40 && abs(lastY - 207) <= 12);
        bool d4Ok = errors == 0 && captured >= 20 && coherent;
        printf("[%s] D4_Sustained_30f_DDA_NV12_Loop  captured=%d/30 errors=%d total=%.1fms (%.1f FPS) avgGpuNv12=%.2fms/f Y:%d->%d(exp~207)\n",
               d4Ok ? "PASS" : "FAIL", captured, errors, totalMs, capFps, avgCs, d3Y, lastY);
        if (d4Ok) pass++; else fail++;
    } else {
        printf("[FAIL] D4_Sustained_30f_DDA_NV12_Loop  skipped\n");
        fail++;
    }

    DestroyWindow(hwnd);
    dupl.Reset();
    printf("\nSUMMARY: %d PASS, %d FAIL\n", pass, fail);
    return fail ? 1 : 0;
}

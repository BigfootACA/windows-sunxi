/* SPDX-License-Identifier: MIT */
/*
 * g1-hdr10-test.cpp - Real GPU hardware test on CM-A7 for:
 *   #72: DXGI Output6 colorimetry, VRR AllowTearing, D3D11 & D3D12 HDR10
 *        R10G10B10A2_UNORM (ST.2084/BT.2020 + HDRMetaData) and scRGB
 *        R16G16B16A16_FLOAT (>1.0 linear FP16) SwapChain4 + Present + Readback.
 *   #73: Honest reporting audit for non-native BXM-4-64 D3D12 shader/pipeline
 *        features (WaveOps, DepthBoundsTest, VRS, MeshShader, SamplerFeedback).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

static int gPass = 0, gFail = 0;

static void Check(const char *name, bool ok, const char *detail) {
    printf("[%s] %-42s %s\n", ok ? "PASS" : "FAIL", name, detail);
    fflush(stdout);
    if (ok) gPass++; else gFail++;
}

static float HalfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 1u;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) f = s << 31;
        else {
            e = 127 - 14;
            while ((m & 0x400u) == 0) { m <<= 1; e--; }
            m &= 0x3FFu;
            f = (s << 31) | (e << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | (0xFFu << 23) | (m << 13);
    } else {
        f = (s << 31) | ((e + (127 - 15)) << 23) | (m << 13);
    }
    float out = 0.0f;
    memcpy(&out, &f, 4);
    return out;
}

static HWND MakeTestWindow(const char *title) {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "SunxiHdr10TestWnd";
    RegisterClassA(&wc);
    HWND h = CreateWindowA("SunxiHdr10TestWnd", title, WS_OVERLAPPEDWINDOW,
                           80, 80, 320, 240, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(h, SW_SHOWNOACTIVATE);
    UpdateWindow(h);
    return h;
}

static void WaitD3D12(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 &v, HANDLE ev) {
    ++v;
    q->Signal(f, v);
    if (f->GetCompletedValue() < v) {
        f->SetEventOnCompletion(v, ev);
        WaitForSingleObject(ev, 5000);
    }
}

int main() {
    printf("=== g1-hdr10-test (#72 HDR10/10-bit/FP16 Scanout & VRR + #73 Honest Caps Audit) ===\n");
    ComPtr<IDXGIFactory6> fac;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&fac));
    if (FAILED(hr)) { Check("H0_Factory", false, "CreateDXGIFactory2 failed"); return 1; }

    ComPtr<IDXGIAdapter1> adp;
    for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        adp->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp.Reset();
    }
    if (!adp) { Check("H0_Adapter", false, "No HW adapter"); return 1; }

    BOOL allowTearing = FALSE;
    HRESULT hrTear = fac->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
    ComPtr<IDXGIOutput> out0;
    ComPtr<IDXGIOutput6> out6;
    DXGI_OUTPUT_DESC1 od1 = {};
    HRESULT hrOut = adp->EnumOutputs(0, &out0);
    if (SUCCEEDED(hrOut) && SUCCEEDED(out0.As(&out6))) {
        out6->GetDesc1(&od1);
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "bpc=%u cs=%d maxLum=%.1f allowTearing=%d (hr=0x%08lx)",
             od1.BitsPerColor, (int)od1.ColorSpace, od1.MaxLuminance, allowTearing, (unsigned long)hrTear);
    Check("H0_Output6_And_VRR_AllowTearing", SUCCEEDED(hrOut) && SUCCEEDED(hrTear) && allowTearing, msg);

    HWND hwnd = MakeTestWindow("g1-hdr10-test");

    /* ---- H1 & H2: D3D11 R10G10B10A2_UNORM (HDR10) & R16G16B16A16_FLOAT (scRGB) ---- */
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    hr = D3D11CreateDevice(adp.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                           nullptr, 0, D3D11_SDK_VERSION, &d11, &fl, &ctx11);
    if (FAILED(hr)) { Check("H1_D3D11Device", false, "D3D11CreateDevice failed"); return 1; }

    UINT fmt10Sup = 0, fmt16Sup = 0;
    d11->CheckFormatSupport(DXGI_FORMAT_R10G10B10A2_UNORM, &fmt10Sup);
    d11->CheckFormatSupport(DXGI_FORMAT_R16G16B16A16_FLOAT, &fmt16Sup);
    printf("  D3D11 FormatSupport: R10G10B10A2=0x%08x  R16G16B16A16F=0x%08x\n", fmt10Sup, fmt16Sup);

    /* H1: D3D11 R10G10B10A2_UNORM HDR10 SwapChain4 */
    {
        DXGI_SWAP_CHAIN_DESC1 scd = {};
        scd.Width = 256; scd.Height = 256;
        scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        ComPtr<IDXGISwapChain1> sc1;
        ComPtr<IDXGISwapChain4> sc4;
        HRESULT hrSc = fac->CreateSwapChainForHwnd(d11.Get(), hwnd, &scd, nullptr, nullptr, &sc1);
        UINT csSup = 0;
        HRESULT hrCs = E_FAIL, hrMeta = E_FAIL, hrPres = E_FAIL;
        uint32_t r10 = 0, g10 = 0, b10 = 0, a2 = 0;
        if (SUCCEEDED(hrSc) && SUCCEEDED(sc1.As(&sc4))) {
            sc4->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &csSup);
            hrCs = sc4->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            DXGI_HDR_METADATA_HDR10 meta = {};
            meta.RedPrimary[0] = 34000; meta.RedPrimary[1] = 16000;
            meta.GreenPrimary[0] = 13250; meta.GreenPrimary[1] = 34500;
            meta.BluePrimary[0] = 7500; meta.BluePrimary[1] = 3000;
            meta.WhitePoint[0] = 15635; meta.WhitePoint[1] = 16450;
            meta.MaxMasteringLuminance = 10000000; meta.MinMasteringLuminance = 50;
            meta.MaxContentLightLevel = 1000; meta.MaxFrameAverageLightLevel = 400;
            hrMeta = sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(meta), &meta);

            ComPtr<ID3D11Texture2D> bb;
            sc4->GetBuffer(0, IID_PPV_ARGS(&bb));
            ComPtr<ID3D11RenderTargetView> rtv;
            d11->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
            float col[4] = { 0.75f, 0.50f, 0.25f, 1.0f };
            ctx11->ClearRenderTargetView(rtv.Get(), col);

            D3D11_TEXTURE2D_DESC sd = {};
            bb->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stg;
            d11->CreateTexture2D(&sd, nullptr, &stg);
            ctx11->CopyResource(stg.Get(), bb.Get());
            ctx11->Flush();
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (SUCCEEDED(ctx11->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                uint32_t px = ((const uint32_t *)map.pData)[0];
                r10 = px & 0x3FFu; g10 = (px >> 10) & 0x3FFu; b10 = (px >> 20) & 0x3FFu; a2 = (px >> 30) & 3u;
                ctx11->Unmap(stg.Get(), 0);
            }
            hrPres = sc4->Present(0, allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        }
        bool ok = SUCCEEDED(hrSc) && SUCCEEDED(hrPres) &&
                  abs((int)r10 - 767) <= 2 && abs((int)g10 - 512) <= 2 && abs((int)b10 - 256) <= 2 && a2 == 3;
        snprintf(msg, sizeof(msg), "sc=0x%08lx csSup=0x%x setCs=0x%08lx meta=0x%08lx pres=0x%08lx rgba10=(%u,%u,%u,%u)",
                 (unsigned long)hrSc, csSup, (unsigned long)hrCs, (unsigned long)hrMeta, (unsigned long)hrPres, r10, g10, b10, a2);
        Check("H1_D3D11_HDR10_R10G10B10A2_SwapChain", ok, msg);
    }

    /* H2: D3D11 R16G16B16A16_FLOAT scRGB (>1.0) SwapChain4 */
    {
        DXGI_SWAP_CHAIN_DESC1 scd = {};
        scd.Width = 256; scd.Height = 256;
        scd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        ComPtr<IDXGISwapChain1> sc1;
        ComPtr<IDXGISwapChain4> sc4;
        HRESULT hrSc = fac->CreateSwapChainForHwnd(d11.Get(), hwnd, &scd, nullptr, nullptr, &sc1);
        UINT csSup = 0;
        HRESULT hrCs = E_FAIL, hrPres = E_FAIL;
        float r = 0, g = 0, b = 0, a = 0;
        if (SUCCEEDED(hrSc) && SUCCEEDED(sc1.As(&sc4))) {
            sc4->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &csSup);
            hrCs = sc4->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
            ComPtr<ID3D11Texture2D> bb;
            sc4->GetBuffer(0, IID_PPV_ARGS(&bb));
            ComPtr<ID3D11RenderTargetView> rtv;
            d11->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
            float col[4] = { 2.5f, 1.25f, 0.5f, 1.0f };
            ctx11->ClearRenderTargetView(rtv.Get(), col);

            D3D11_TEXTURE2D_DESC sd = {};
            bb->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stg;
            d11->CreateTexture2D(&sd, nullptr, &stg);
            ctx11->CopyResource(stg.Get(), bb.Get());
            ctx11->Flush();
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (SUCCEEDED(ctx11->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                const uint16_t *px = (const uint16_t *)map.pData;
                r = HalfToFloat(px[0]); g = HalfToFloat(px[1]); b = HalfToFloat(px[2]); a = HalfToFloat(px[3]);
                ctx11->Unmap(stg.Get(), 0);
            }
            hrPres = sc4->Present(0, allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        }
        bool ok = SUCCEEDED(hrSc) && SUCCEEDED(hrPres) &&
                  fabsf(r - 2.5f) < 0.02f && fabsf(g - 1.25f) < 0.02f && fabsf(b - 0.5f) < 0.02f && fabsf(a - 1.0f) < 0.02f;
        snprintf(msg, sizeof(msg), "sc=0x%08lx csSup=0x%x setCs=0x%08lx pres=0x%08lx fp16=(%.2f,%.2f,%.2f,%.2f)",
                 (unsigned long)hrSc, csSup, (unsigned long)hrCs, (unsigned long)hrPres, r, g, b, a);
        Check("H2_D3D11_scRGB_FP16_SwapChain", ok, msg);
    }

    /* ---- H3, H4, H5: D3D12 HDR10 + FP16 SwapChain4 & #73 Honest Caps Audit ---- */
    ComPtr<ID3D12Device> d12;
    hr = D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d12));
    if (SUCCEEDED(hr)) {
        D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ComPtr<ID3D12CommandQueue> q12;
        d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12));
        ComPtr<ID3D12CommandAllocator> ca;
        ComPtr<ID3D12GraphicsCommandList> cl;
        d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca));
        d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr, IID_PPV_ARGS(&cl));
        cl->Close();
        ComPtr<ID3D12Fence> fence;
        d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        UINT64 fv = 0;

        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 4;
        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));

        /* H3: D3D12 R10G10B10A2_UNORM HDR10 */
        {
            DXGI_SWAP_CHAIN_DESC1 scd = {};
            scd.Width = 256; scd.Height = 256;
            scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = 2;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scd.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

            ComPtr<IDXGISwapChain1> sc1;
            ComPtr<IDXGISwapChain4> sc4;
            HRESULT hrSc = fac->CreateSwapChainForHwnd(q12.Get(), hwnd, &scd, nullptr, nullptr, &sc1);
            HRESULT hrCs = E_FAIL, hrPres = E_FAIL;
            uint32_t r10 = 0, g10 = 0, b10 = 0, a2 = 0;
            if (SUCCEEDED(hrSc) && SUCCEEDED(sc1.As(&sc4))) {
                hrCs = sc4->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                UINT idx = sc4->GetCurrentBackBufferIndex();
                ComPtr<ID3D12Resource> bb;
                sc4->GetBuffer(idx, IID_PPV_ARGS(&bb));
                auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
                d12->CreateRenderTargetView(bb.Get(), nullptr, rtvH);

                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
                UINT numRows = 0; UINT64 rowSz = 0, totalSz = 0;
                auto bbDesc = bb->GetDesc();
                d12->GetCopyableFootprints(&bbDesc, 0, 1, 0, &fp, &numRows, &rowSz, &totalSz);
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = totalSz; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ComPtr<ID3D12Resource> rb;
                d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

                ca->Reset(); cl->Reset(ca.Get(), nullptr);
                float col[4] = { 0.75f, 0.50f, 0.25f, 1.0f };
                cl->ClearRenderTargetView(rtvH, col, 0, nullptr);
                D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
                dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
                src.pResource = bb.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
                cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                cl->Close();
                ID3D12CommandList *ls[] = { cl.Get() };
                q12->ExecuteCommandLists(1, ls);
                WaitD3D12(q12.Get(), fence.Get(), fv, ev);

                uint32_t *p = nullptr;
                rb->Map(0, nullptr, (void **)&p);
                uint32_t px = p[0];
                r10 = px & 0x3FFu; g10 = (px >> 10) & 0x3FFu; b10 = (px >> 20) & 0x3FFu; a2 = (px >> 30) & 3u;
                rb->Unmap(0, nullptr);
                hrPres = sc4->Present(0, allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            }
            bool ok = SUCCEEDED(hrSc) && SUCCEEDED(hrPres) &&
                      abs((int)r10 - 767) <= 2 && abs((int)g10 - 512) <= 2 && abs((int)b10 - 256) <= 2 && a2 == 3;
            snprintf(msg, sizeof(msg), "sc=0x%08lx setCs=0x%08lx pres=0x%08lx rgba10=(%u,%u,%u,%u)",
                     (unsigned long)hrSc, (unsigned long)hrCs, (unsigned long)hrPres, r10, g10, b10, a2);
            Check("H3_D3D12_HDR10_R10G10B10A2_SwapChain", ok, msg);
        }

        /* H4: D3D12 R16G16B16A16_FLOAT scRGB */
        {
            DXGI_SWAP_CHAIN_DESC1 scd = {};
            scd.Width = 256; scd.Height = 256;
            scd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = 2;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scd.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

            ComPtr<IDXGISwapChain1> sc1;
            ComPtr<IDXGISwapChain4> sc4;
            HRESULT hrSc = fac->CreateSwapChainForHwnd(q12.Get(), hwnd, &scd, nullptr, nullptr, &sc1);
            HRESULT hrCs = E_FAIL, hrPres = E_FAIL;
            float r = 0, g = 0, b = 0, a = 0;
            if (SUCCEEDED(hrSc) && SUCCEEDED(sc1.As(&sc4))) {
                hrCs = sc4->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                UINT idx = sc4->GetCurrentBackBufferIndex();
                ComPtr<ID3D12Resource> bb;
                sc4->GetBuffer(idx, IID_PPV_ARGS(&bb));
                auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
                d12->CreateRenderTargetView(bb.Get(), nullptr, rtvH);

                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
                UINT numRows = 0; UINT64 rowSz = 0, totalSz = 0;
                auto bbDesc = bb->GetDesc();
                d12->GetCopyableFootprints(&bbDesc, 0, 1, 0, &fp, &numRows, &rowSz, &totalSz);
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = totalSz; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ComPtr<ID3D12Resource> rb;
                d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

                ca->Reset(); cl->Reset(ca.Get(), nullptr);
                float col[4] = { 3.0f, 1.5f, 0.25f, 1.0f };
                cl->ClearRenderTargetView(rtvH, col, 0, nullptr);
                D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
                dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
                src.pResource = bb.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
                cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                cl->Close();
                ID3D12CommandList *ls[] = { cl.Get() };
                q12->ExecuteCommandLists(1, ls);
                WaitD3D12(q12.Get(), fence.Get(), fv, ev);

                uint16_t *p = nullptr;
                rb->Map(0, nullptr, (void **)&p);
                r = HalfToFloat(p[0]); g = HalfToFloat(p[1]); b = HalfToFloat(p[2]); a = HalfToFloat(p[3]);
                rb->Unmap(0, nullptr);
                hrPres = sc4->Present(0, allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            }
            bool ok = SUCCEEDED(hrSc) && SUCCEEDED(hrPres) &&
                      fabsf(r - 3.0f) < 0.02f && fabsf(g - 1.5f) < 0.02f && fabsf(b - 0.25f) < 0.02f && fabsf(a - 1.0f) < 0.02f;
            snprintf(msg, sizeof(msg), "sc=0x%08lx setCs=0x%08lx pres=0x%08lx fp16=(%.2f,%.2f,%.2f,%.2f)",
                     (unsigned long)hrSc, (unsigned long)hrCs, (unsigned long)hrPres, r, g, b, a);
            Check("H4_D3D12_scRGB_FP16_SwapChain", ok, msg);
        }

        /* H5: #73 Honest non-RT advanced feature reporting audit */
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 o2 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {};
        d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1));
        d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o2, sizeof(o2));
        d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
        d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6));
        d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7));
        bool honest = (!o1.WaveOps && !o2.DepthBoundsTestSupported &&
                       o5.RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED &&
                       o6.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED &&
                       o7.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED &&
                       o7.SamplerFeedbackTier == D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED);
        snprintf(msg, sizeof(msg), "WaveOps=%d DepthBounds=%d RT=%d VRS=%d Mesh=%d SampFb=%d RP=%d",
                 o1.WaveOps, o2.DepthBoundsTestSupported, (int)o5.RaytracingTier,
                 (int)o6.VariableShadingRateTier, (int)o7.MeshShaderTier, (int)o7.SamplerFeedbackTier,
                 (int)o5.RenderPassesTier);
        Check("H5_HonestAdvancedCapsAudit_73", honest && o5.RenderPassesTier == 2, msg);

        CloseHandle(ev);
    } else {
        Check("H3_D3D12Device", false, "D3D12CreateDevice failed");
    }

    DestroyWindow(hwnd);
    printf("\nSUMMARY: %d PASS, %d FAIL\n", gPass, gFail);
    return gFail ? 1 : 0;
}

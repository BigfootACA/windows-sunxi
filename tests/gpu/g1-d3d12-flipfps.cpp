/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d12-flipfps.cpp: present rate of a Direct3D 12 window by number of back
 * buffers, on the hardware driver and on WARP. Each frame clears the back buffer
 * and presents without vsync. "each" waits for the GPU after every present, as
 * simple samples do; "ring" waits only before a buffer is used again. "covered": a
 * translucent window lies over a corner, so DWM composes the window instead of giving
 * it a display plane of its own (which keeps a buffer until the next vertical blank).
 *
 *   g1-d3d12-flipfps.exe out.txt [seconds=2] [width=640] [height=480] [case=-1: all]     in the desktop session
 *   aarch64-w64-mingw32-clang++ -O2 -std=c++17 -static g1-d3d12-flipfps.cpp -ld3d12 -ldxgi -ldxguid -luser32 -lgdi32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

static FILE *g_out;

static double Now()
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart / (double)f.QuadPart;
}

struct Result { HRESULT hr; int frames; double seconds, worst; };

static Result Run(IDXGIFactory5 *factory, IDXGIAdapter *adapter, UINT buffers, bool ring, bool tearing, bool covered, double seconds, UINT w, UINT h)
{
    Result r = {};
    ID3D12Device *dev = nullptr;
    r.hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (FAILED(r.hr)) return r;
    HWND win = CreateWindowW(L"STATIC", L"d3d12 flip", WS_POPUP | WS_VISIBLE, 100, 100, (int)w, (int)h, nullptr, nullptr, nullptr, nullptr);
    HWND lid = nullptr;
    if (covered) {
        lid = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 80, 80, 90, 90, nullptr, nullptr, nullptr, nullptr);
        SetLayeredWindowAttributes(lid, 0, 140, LWA_ALPHA);
        ShowWindow(lid, SW_SHOWNOACTIVATE);
        UpdateWindow(lid);
    }
    ID3D12CommandQueue *q = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = w; sd.Height = h; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = buffers; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    IDXGISwapChain1 *sc1 = nullptr;
    IDXGISwapChain3 *sc = nullptr;
    r.hr = factory->CreateSwapChainForHwnd(q, win, &sd, nullptr, nullptr, &sc1);
    if (SUCCEEDED(r.hr)) r.hr = sc1->QueryInterface(IID_PPV_ARGS(&sc));
    ID3D12DescriptorHeap *heap = nullptr;
    ID3D12Resource *bb[8] = {};
    ID3D12CommandAllocator *ca[8] = {};
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 at[8] = {}, serial = 0;
    if (SUCCEEDED(r.hr)) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (UINT i = 0; i < buffers; ++i) {
            sc->GetBuffer(i, IID_PPV_ARGS(&bb[i]));
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += i * inc;
            dev->CreateRenderTargetView(bb[i], nullptr, rtv);
            dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca[i]));
        }
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca[0], nullptr, IID_PPV_ARGS(&cl));
        cl->Close();
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        double start = Now();
        const double warm = start + 0.7;   /* DWM settles on how it shows a new window */
        bool counting = false;
        double last = start;
        while (!counting || Now() - start < seconds) {
            if (!counting && Now() >= warm) { counting = true; start = last = Now(); r.frames = 0; r.worst = 0.0; }
            const UINT i = sc->GetCurrentBackBufferIndex();
            if (at[i] && fence->GetCompletedValue() < at[i]) { fence->SetEventOnCompletion(at[i], ev); WaitForSingleObject(ev, 2000); }
            ca[i]->Reset();
            cl->Reset(ca[i], nullptr);
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = bb[i];
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            cl->ResourceBarrier(1, &b);
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += i * inc;
            const float c[4] = {(r.frames & 63) / 63.0f, 0.4f, 0.2f, 1.0f};
            cl->ClearRenderTargetView(rtv, c, 0, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            cl->ResourceBarrier(1, &b);
            cl->Close();
            ID3D12CommandList *lists[] = {cl};
            q->ExecuteCommandLists(1, lists);
            r.hr = sc->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            if (FAILED(r.hr)) break;
            q->Signal(fence, ++serial);
            at[i] = serial;
            if (!ring) { fence->SetEventOnCompletion(serial, ev); WaitForSingleObject(ev, 2000); }
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            const double t = Now();
            if (t - last > r.worst) r.worst = t - last;
            last = t;
            ++r.frames;
        }
        r.seconds = Now() - start;
        fence->SetEventOnCompletion(serial, ev);
        WaitForSingleObject(ev, 2000);
    }
    if (cl) cl->Release();
    for (UINT i = 0; i < 8; ++i) { if (bb[i]) bb[i]->Release(); if (ca[i]) ca[i]->Release(); }
    if (fence) fence->Release();
    if (heap) heap->Release();
    if (sc) sc->Release();
    if (sc1) sc1->Release();
    if (q) q->Release();
    dev->Release();
    CloseHandle(ev);
    if (lid) DestroyWindow(lid);
    DestroyWindow(win);
    return r;
}

int main(int argc, char **argv)
{
    if (argc < 2 || !(g_out = fopen(argv[1], "w"))) return 1;
    const double seconds = argc > 2 ? atof(argv[2]) : 2.0;
    const UINT w = argc > 3 ? (UINT)atoi(argv[3]) : 640u, h = argc > 4 ? (UINT)atoi(argv[4]) : 480u;
    IDXGIFactory5 *factory = nullptr;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return 1;
    IDXGIAdapter *hw = nullptr, *warp = nullptr;
    IDXGIAdapter1 *a = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        a->GetDesc1(&d);
        if (!hw && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) hw = a; else a->Release();
    }
    factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
    BOOL tear = FALSE;
    factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear));
    fprintf(g_out, "tearing supported %d\n", tear);
    const struct { bool warp; UINT n; bool ring, tear, cover; } cases[] = {
        {false, 2, false, false}, {false, 2, true, false}, {false, 3, false, false}, {false, 3, true, false},
        {false, 4, true, false}, {false, 2, false, true}, {false, 2, false, false, true}, {false, 2, true, false, true},
        {false, 3, true, false, true}, {true, 2, false, false}, {true, 2, true, false}, {true, 3, true, false},
    };
    const int only = argc > 5 ? atoi(argv[5]) : -1;
    int index = -1;
    for (const auto &c : cases) {
        if (++index != only && only >= 0) continue;
        if ((c.tear && !tear) || !(c.warp ? warp : hw)) continue;
        const Result r = Run(factory, c.warp ? warp : hw, c.n, c.ring, c.tear, c.cover, seconds, w, h);
        fprintf(g_out, "%-8s %u buffers %-4s%s%s: %6.1f fps, worst frame %.1f ms, hr 0x%08lx\n", c.warp ? "WARP" : "hardware", c.n,
                c.ring ? "ring" : "each", c.tear ? " tearing" : "", c.cover ? " covered" : "", r.seconds > 0 ? r.frames / r.seconds : 0.0, r.worst * 1000.0, r.hr);
        fflush(g_out);
    }
    fclose(g_out);
    return 0;
}

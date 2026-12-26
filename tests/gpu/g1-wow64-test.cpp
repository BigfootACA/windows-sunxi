/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-wow64-test.cpp - 32-bit x86 (WOW64) end-to-end GPU hardware test
 * for sunxi_gpu on Radxa CM-A7 (Windows 11 ARM64 + PowerVR BXM-4-64 MC1).
 *
 * Verifies that 32-bit x86 processes running under WOW64 get real PowerVR
 * hardware acceleration across D3D9, D3D11, D3D12 (incl. RenderPass Tier 2),
 * OpenGL (WGL ICD), OpenCL ICD, and Vulkan ICD (if registered).
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <dxgi1_4.h>
#include <d3d11.h>
#include <d3d12.h>
#include <GL/gl.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

/* The same tests for an emulated x64 process, which uses the ARM64X libraries. */
#ifdef _WIN64
#define ARCH_NAME "x64"
#define REG_WOW(name) name
#define VULKAN_DLL L"vulkan_powervr_mesa.dll"
#else
#define ARCH_NAME "32-bit x86 (WOW64)"
#define REG_WOW(name) name L"Wow"
#define VULKAN_DLL L"vulkan_powervr_mesa_x86.dll"
#endif

static int g_Pass = 0;
static int g_Fail = 0;

static void Record(bool ok, const char *name, const char *detail)
{
    if (ok) {
        g_Pass++;
        std::printf("[PASS] %-28s %s\n", name, detail);
    } else {
        g_Fail++;
        std::printf("[FAIL] %-28s %s\n", name, detail);
    }
    std::fflush(stdout);
}

static bool CloseU8(uint8_t a, uint8_t b, int tol = 3)
{
    return std::abs((int)a - (int)b) <= tol;
}

static bool ReadClassRegString(const wchar_t *valueName, std::wstring &out)
{
    const wchar_t *base = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    HKEY hBase = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, base, 0, KEY_READ | KEY_WOW64_64KEY, &hBase) != ERROR_SUCCESS)
        return false;
    bool found = false;
    for (DWORD i = 0; i < 16 && !found; ++i) {
        wchar_t sub[32];
        DWORD subLen = 32;
        if (RegEnumKeyExW(hBase, i, sub, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hBase, sub, 0, KEY_READ | KEY_WOW64_64KEY, &hSub) != ERROR_SUCCESS)
            continue;
        wchar_t buf[1024] = {};
        DWORD cb = sizeof(buf), type = 0;
        if (RegQueryValueExW(hSub, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_MULTI_SZ) && buf[0] != 0) {
            out = buf;
            found = true;
        }
        RegCloseKey(hSub);
    }
    RegCloseKey(hBase);
    return found;
}

// ---------------------------------------------------------------------------
// W0: Confirm 32-bit x86 PE32 running under WOW64 on ARM64
// ---------------------------------------------------------------------------
static void Test_W0_Arch()
{
    typedef BOOL (WINAPI *PFN_IsWow64Process2)(HANDLE, USHORT *, USHORT *);
    auto pIsWow64_2 = reinterpret_cast<PFN_IsWow64Process2>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
    USHORT procMach = 0, natMach = 0;
    BOOL ok2 = pIsWow64_2 ? pIsWow64_2(GetCurrentProcess(), &procMach, &natMach) : FALSE;
    char msg[256];
    std::snprintf(msg, sizeof(msg), "ptr=%zuB procMachine=0x%04x nativeMachine=0x%04x",
                  sizeof(void *), procMach, natMach);
#ifdef _WIN64
    Record(ok2 && procMach == 0 && natMach == 0xAA64, "W0_x64_ProcessArch", msg);
#else
    Record(sizeof(void *) == 4 && ok2 && procMach == 0x014c && natMach == 0xAA64,
           "W0_WOW64_ProcessArch", msg);
#endif
}

// ---------------------------------------------------------------------------
// W1: 32-bit D3D9Ex Hardware Clear + Readback
// ---------------------------------------------------------------------------
static void Test_W1_D3D9()
{
    IDirect3D9Ex *d3d = nullptr;
    HRESULT hr = Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d);
    if (FAILED(hr) || !d3d) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "Direct3DCreate9Ex failed hr=0x%08lx", (unsigned long)hr);
        Record(false, "W1_D3D9_Hardware", msg);
        return;
    }
    D3DADAPTER_IDENTIFIER9 ident = {};
    d3d->GetAdapterIdentifier(0, 0, &ident);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SunxiWow64D3D9Wnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"wow64_d3d9", WS_OVERLAPPEDWINDOW,
                              0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);

    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.hDeviceWindow = hwnd;

    IDirect3DDevice9Ex *dev = nullptr;
    hr = d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, hwnd,
                             D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES,
                             &pp, nullptr, &dev);
    if (FAILED(hr) || !dev) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "desc='%s' CreateDeviceEx failed hr=0x%08lx", ident.Description, (unsigned long)hr);
        Record(false, "W1_D3D9_Hardware", msg);
        DestroyWindow(hwnd);
        d3d->Release();
        return;
    }

    IDirect3DSurface9 *rt = nullptr, *sys = nullptr;
    hr = dev->CreateRenderTarget(64, 64, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr);
    if (SUCCEEDED(hr))
        hr = dev->CreateOffscreenPlainSurface(64, 64, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);

    uint8_t b = 0, g = 0, r = 0, a = 0;
    if (SUCCEEDED(hr)) {
        dev->SetRenderTarget(0, rt);
        dev->BeginScene();
        hr = dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0xFF, 0x22, 0x99, 0xEE), 1.0f, 0);
        dev->EndScene();
        if (SUCCEEDED(hr)) hr = dev->GetRenderTargetData(rt, sys);
        if (SUCCEEDED(hr)) {
            D3DLOCKED_RECT lr = {};
            hr = sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
            if (SUCCEEDED(hr)) {
                const uint8_t *p = reinterpret_cast<const uint8_t *>(lr.pBits) + 32 * lr.Pitch + 32 * 4;
                b = p[0]; g = p[1]; r = p[2]; a = p[3];
                sys->UnlockRect();
            }
        }
    }
    bool isPvr = (std::strstr(ident.Description, "PowerVR") != nullptr);
    bool pxOk = SUCCEEDED(hr) && CloseU8(r, 0x22) && CloseU8(g, 0x99) && CloseU8(b, 0xEE) && CloseU8(a, 0xFF);
    char msg[256];
    std::snprintf(msg, sizeof(msg), "desc='%s' hr=0x%08lx rgba=(%u,%u,%u,%u)",
                  ident.Description, (unsigned long)hr, r, g, b, a);
    Record(isPvr && pxOk, "W1_D3D9_Hardware", msg);

    if (sys) sys->Release();
    if (rt) rt->Release();
    dev->Release();
    DestroyWindow(hwnd);
    d3d->Release();
}

// ---------------------------------------------------------------------------
// W2: 32-bit D3D11 Hardware Clear + CopyResource + Readback
// ---------------------------------------------------------------------------
static void Test_W2_D3D11()
{
    IDXGIFactory1 *fac = nullptr;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    IDXGIAdapter1 *adp = nullptr;
    DXGI_ADAPTER_DESC1 desc = {};
    if (SUCCEEDED(hr)) hr = fac->EnumAdapters1(0, &adp);
    if (SUCCEEDED(hr) && adp) adp->GetDesc1(&desc);

    D3D_FEATURE_LEVEL req[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL gotFl = D3D_FEATURE_LEVEL_9_1;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    if (SUCCEEDED(hr)) {
        hr = D3D11CreateDevice(adp, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                               req, 4, D3D11_SDK_VERSION, &dev, &gotFl, &ctx);
    }
    if (FAILED(hr) || !dev) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "desc='%ls' D3D11CreateDevice hr=0x%08lx", desc.Description, (unsigned long)hr);
        Record(false, "W2_D3D11_Hardware", msg);
        if (adp) adp->Release();
        if (fac) fac->Release();
        return;
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rtTex = nullptr, *stgTex = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    hr = dev->CreateTexture2D(&td, nullptr, &rtTex);
    if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(rtTex, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&td, nullptr, &stgTex);

    uint8_t r = 0, g = 0, b = 0, a = 0;
    if (SUCCEEDED(hr)) {
        const float clr[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
        ctx->ClearRenderTargetView(rtv, clr);
        ctx->CopyResource(stgTex, rtTex);
        D3D11_MAPPED_SUBRESOURCE map = {};
        hr = ctx->Map(stgTex, 0, D3D11_MAP_READ, 0, &map);
        if (SUCCEEDED(hr)) {
            const uint8_t *p = reinterpret_cast<const uint8_t *>(map.pData) + 32 * map.RowPitch + 32 * 4;
            r = p[0]; g = p[1]; b = p[2]; a = p[3];
            ctx->Unmap(stgTex, 0);
        }
    }
    bool isPvr = (std::wcsstr(desc.Description, L"PowerVR") != nullptr);
    bool pxOk = SUCCEEDED(hr) && CloseU8(r, 64) && CloseU8(g, 191) && CloseU8(b, 128) && CloseU8(a, 255);
    char msg[256];
    std::snprintf(msg, sizeof(msg), "desc='%ls' fl=0x%x rgba=(%u,%u,%u,%u)",
                  desc.Description, (unsigned)gotFl, r, g, b, a);
    Record(isPvr && gotFl >= D3D_FEATURE_LEVEL_10_0 && pxOk, "W2_D3D11_Hardware", msg);

    if (stgTex) stgTex->Release();
    if (rtv) rtv->Release();
    if (rtTex) rtTex->Release();
    ctx->Release();
    dev->Release();
    adp->Release();
    fac->Release();
}

// ---------------------------------------------------------------------------
// W3: 32-bit D3D12 Hardware + Native RenderPass Tier 2 + Readback
// ---------------------------------------------------------------------------
static void Test_W3_D3D12()
{
    IDXGIFactory4 *fac = nullptr;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    IDXGIAdapter1 *adp = nullptr;
    DXGI_ADAPTER_DESC1 desc = {};
    if (SUCCEEDED(hr)) hr = fac->EnumAdapters1(0, &adp);
    if (SUCCEEDED(hr) && adp) adp->GetDesc1(&desc);

    ID3D12Device4 *dev = nullptr;
    if (SUCCEEDED(hr)) hr = D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
    if (FAILED(hr) || !dev) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "desc='%ls' D3D12CreateDevice hr=0x%08lx", desc.Description, (unsigned long)hr);
        Record(false, "W3_D3D12_RenderPassT2", msg);
        if (adp) adp->Release();
        if (fac) fac->Release();
        return;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opt5 = {};
    HRESULT hr5 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opt5, sizeof(opt5));
    D3D12_FEATURE_DATA_D3D12_OPTIONS opt0 = {};
    dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opt0, sizeof(opt0));

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *q = nullptr;
    ID3D12CommandAllocator *ca = nullptr;
    ID3D12GraphicsCommandList4 *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    ID3D12DescriptorHeap *rtvHeap = nullptr;
    ID3D12Resource *rt = nullptr, *rb = nullptr;

    hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    if (SUCCEEDED(hr)) hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca));
    if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl));
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    if (SUCCEEDED(hr)) hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));

    D3D12_HEAP_PROPERTIES hpDef = {}; hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = 64; rd.Height = 64; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (SUCCEEDED(hr))
        hr = dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rd,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt));

    D3D12_HEAP_PROPERTIES hpRb = {}; hpRb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rbd = {};
    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = 256 * 64; rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
    rbd.SampleDesc.Count = 1;
    rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (SUCCEEDED(hr))
        hr = dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &rbd,
                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

    uint8_t r = 0, g = 0, b = 0, a = 0;
    if (SUCCEEDED(hr)) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(rt, nullptr, rtvH);

        D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt = {};
        rpRt.cpuDescriptor = rtvH;
        rpRt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
        rpRt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rpRt.BeginningAccess.Clear.ClearValue.Color[0] = 0.50f;
        rpRt.BeginningAccess.Clear.ClearValue.Color[1] = 0.25f;
        rpRt.BeginningAccess.Clear.ClearValue.Color[2] = 0.75f;
        rpRt.BeginningAccess.Clear.ClearValue.Color[3] = 1.00f;
        rpRt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

        cl->BeginRenderPass(1, &rpRt, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
        cl->EndRenderPass();

        D3D12_RESOURCE_BARRIER bar = {};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar.Transition.pResource = rt;
        bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &bar);

        D3D12_TEXTURE_COPY_LOCATION srcLoc = {}, dstLoc = {};
        srcLoc.pResource = rt;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.pResource = rb;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dstLoc.PlacedFootprint.Footprint.Width = 64;
        dstLoc.PlacedFootprint.Footprint.Height = 64;
        dstLoc.PlacedFootprint.Footprint.Depth = 1;
        dstLoc.PlacedFootprint.Footprint.RowPitch = 256;
        cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        hr = cl->Close();
        if (SUCCEEDED(hr)) {
            ID3D12CommandList *lists[] = { cl };
            q->ExecuteCommandLists(1, lists);
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            q->Signal(fence, 1);
            if (fence->GetCompletedValue() < 1) {
                fence->SetEventOnCompletion(1, ev);
                WaitForSingleObject(ev, 5000);
            }
            CloseHandle(ev);

            void *ptr = nullptr;
            D3D12_RANGE rng = { 0, 256 * 64 };
            hr = rb->Map(0, &rng, &ptr);
            if (SUCCEEDED(hr) && ptr) {
                const uint8_t *p = reinterpret_cast<const uint8_t *>(ptr) + 32 * 256 + 32 * 4;
                r = p[0]; g = p[1]; b = p[2]; a = p[3];
                D3D12_RANGE empty = { 0, 0 };
                rb->Unmap(0, &empty);
            }
        }
    }

    bool isPvr = (std::wcsstr(desc.Description, L"PowerVR") != nullptr);
    bool pxOk = SUCCEEDED(hr) && CloseU8(r, 128) && CloseU8(g, 64) && CloseU8(b, 191) && CloseU8(a, 255);
    char msg[256];
    std::snprintf(msg, sizeof(msg), "desc='%ls' rpTier=%d tiled=%d rgba=(%u,%u,%u,%u)",
                  desc.Description, (int)opt5.RenderPassesTier, (int)opt0.TiledResourcesTier, r, g, b, a);
    Record(isPvr && SUCCEEDED(hr5) && opt5.RenderPassesTier == D3D12_RENDER_PASS_TIER_2 && pxOk,
           "W3_D3D12_RenderPassT2", msg);

    if (rb) rb->Release();
    if (rt) rt->Release();
    if (rtvHeap) rtvHeap->Release();
    if (fence) fence->Release();
    if (cl) cl->Release();
    if (ca) ca->Release();
    if (q) q->Release();
    dev->Release();
    adp->Release();
    fac->Release();
}

// ---------------------------------------------------------------------------
// W4: 32-bit OpenGL (WGL ICD) Hardware Context + Clear + ReadPixels
// ---------------------------------------------------------------------------
static void Test_W4_OpenGL()
{
    WNDCLASSW wc = {};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SunxiWow64GlWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"wow64_gl", WS_OVERLAPPEDWINDOW,
                              0, 0, 128, 128, nullptr, nullptr, wc.hInstance, nullptr);
    HDC hdc = GetDC(hwnd);

    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    int pf = ChoosePixelFormat(hdc, &pfd);
    BOOL setOk = (pf != 0) && SetPixelFormat(hdc, pf, &pfd);
    HGLRC rc = setOk ? wglCreateContext(hdc) : nullptr;
    BOOL curOk = rc && wglMakeCurrent(hdc, rc);

    const char *vendor = curOk ? reinterpret_cast<const char *>(glGetString(GL_VENDOR)) : nullptr;
    const char *renderer = curOk ? reinterpret_cast<const char *>(glGetString(GL_RENDERER)) : nullptr;
    const char *version = curOk ? reinterpret_cast<const char *>(glGetString(GL_VERSION)) : nullptr;

    uint8_t px[4] = {};
    if (curOk) {
        glViewport(0, 0, 64, 64);
        glClearColor(0.75f, 0.50f, 0.25f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
        glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }

    bool isPvr = renderer && version &&
                 std::strstr(renderer, "GDI Generic") == nullptr &&
                 (std::strstr(renderer, "PowerVR") != nullptr ||
                  std::strstr(renderer, "BXM") != nullptr ||
                  std::strstr(renderer, "Expej") != nullptr) &&
                 (version[0] >= '4');
    bool pxOk = curOk && CloseU8(px[0], 191) && CloseU8(px[1], 128) && CloseU8(px[2], 64) && CloseU8(px[3], 255);
    char msg[300];
    std::snprintf(msg, sizeof(msg), "renderer='%s' ver='%s' vendor='%s' rgba=(%u,%u,%u,%u)",
                  renderer ? renderer : "(null)", version ? version : "(null)",
                  vendor ? vendor : "(null)", px[0], px[1], px[2], px[3]);
    Record(isPvr && pxOk, "W4_OpenGL_WGL_ICD", msg);

    if (curOk) wglMakeCurrent(nullptr, nullptr);
    if (rc) wglDeleteContext(rc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
}

// ---------------------------------------------------------------------------
// W5: 32-bit OpenCL ICD (OpenCLDriverNameWow) Hardware CDM Compute Kernel
// ---------------------------------------------------------------------------
static void Test_W5_OpenCL()
{
    std::wstring icdPath;
    if (!ReadClassRegString(REG_WOW(L"OpenCLDriverName"), icdPath)) {
        Record(false, "W5_OpenCL_ICD_CDM", "OpenCL driver name missing in the registry");
        return;
    }
    HMODULE mod = LoadLibraryW(icdPath.c_str());
    if (!mod) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "LoadLibrary(%ls) err=%lu", icdPath.c_str(), GetLastError());
        Record(false, "W5_OpenCL_ICD_CDM", msg);
        return;
    }

    typedef int32_t cl_int;
    typedef uint32_t cl_uint;
    typedef uint64_t cl_bitfield;
    typedef void *cl_platform_id;
    typedef void *cl_device_id;
    typedef void *cl_context;
    typedef void *cl_command_queue;
    typedef void *cl_mem;
    typedef void *cl_program;
    typedef void *cl_kernel;

    auto pGetPlatforms = (cl_int (__stdcall *)(cl_uint, cl_platform_id *, cl_uint *))GetProcAddress(mod, "clIcdGetPlatformIDsKHR");
    auto pGetDevices   = (cl_int (__stdcall *)(cl_platform_id, cl_bitfield, cl_uint, cl_device_id *, cl_uint *))GetProcAddress(mod, "clGetDeviceIDs");
    auto pGetDevInfo   = (cl_int (__stdcall *)(cl_device_id, cl_uint, size_t, void *, size_t *))GetProcAddress(mod, "clGetDeviceInfo");
    auto pCreateCtx    = (cl_context (__stdcall *)(const intptr_t *, cl_uint, const cl_device_id *, void *, void *, cl_int *))GetProcAddress(mod, "clCreateContext");
    auto pCreateQ      = (cl_command_queue (__stdcall *)(cl_context, cl_device_id, cl_bitfield, cl_int *))GetProcAddress(mod, "clCreateCommandQueue");
    auto pCreateBuf    = (cl_mem (__stdcall *)(cl_context, cl_bitfield, size_t, void *, cl_int *))GetProcAddress(mod, "clCreateBuffer");
    auto pCreateProg   = (cl_program (__stdcall *)(cl_context, cl_uint, const char **, const size_t *, cl_int *))GetProcAddress(mod, "clCreateProgramWithSource");
    auto pBuildProg    = (cl_int (__stdcall *)(cl_program, cl_uint, const cl_device_id *, const char *, void *, void *))GetProcAddress(mod, "clBuildProgram");
    auto pCreateKern   = (cl_kernel (__stdcall *)(cl_program, const char *, cl_int *))GetProcAddress(mod, "clCreateKernel");
    auto pSetArg       = (cl_int (__stdcall *)(cl_kernel, cl_uint, size_t, const void *))GetProcAddress(mod, "clSetKernelArg");
    auto pEnqNd        = (cl_int (__stdcall *)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *, const size_t *, cl_uint, const void *, void *))GetProcAddress(mod, "clEnqueueNDRangeKernel");
    auto pReadBuf      = (cl_int (__stdcall *)(cl_command_queue, cl_mem, cl_uint, size_t, size_t, void *, cl_uint, const void *, void *))GetProcAddress(mod, "clEnqueueReadBuffer");
    auto pFinish       = (cl_int (__stdcall *)(cl_command_queue))GetProcAddress(mod, "clFinish");

    cl_platform_id plat = nullptr; cl_uint nPlat = 0;
    cl_device_id dev = nullptr; cl_uint nDev = 0;
    char devName[128] = {}, drvVer[64] = {};
    cl_int st = (pGetPlatforms && pGetDevices && pGetDevInfo) ? pGetPlatforms(1, &plat, &nPlat) : -999;
    if (st == 0 && nPlat > 0) st = pGetDevices(plat, (1ULL << 2) /* CL_DEVICE_TYPE_GPU */, 1, &dev, &nDev);
    if (st == 0 && nDev > 0) pGetDevInfo(dev, 0x102B /* CL_DEVICE_NAME */, sizeof(devName), devName, nullptr);
    if (st == 0 && nDev > 0) pGetDevInfo(dev, 0x102D /* CL_DRIVER_VERSION */, sizeof(drvVer), drvVer, nullptr);

    bool computeOk = false;
    int badCount = -1;
    if (st == 0 && dev && pCreateCtx && pCreateQ && pCreateBuf && pCreateProg && pBuildProg && pCreateKern && pSetArg && pEnqNd && pReadBuf && pFinish) {
        const size_t N = 256;
        std::vector<float> inA(N), outC(N, 0.0f);
        for (size_t i = 0; i < N; ++i) inA[i] = static_cast<float>(i);

        cl_context ctx = pCreateCtx(nullptr, 1, &dev, nullptr, nullptr, &st);
        cl_command_queue q = (st == 0) ? pCreateQ(ctx, dev, 0, &st) : nullptr;
        cl_mem bA = (st == 0) ? pCreateBuf(ctx, (1ULL << 2) | (1ULL << 5) /* READ_ONLY|COPY_HOST_PTR */, N * sizeof(float), inA.data(), &st) : nullptr;
        cl_mem bC = (st == 0) ? pCreateBuf(ctx, (1ULL << 1) /* WRITE_ONLY */, N * sizeof(float), nullptr, &st) : nullptr;

        const char *src = "__kernel void saxpy3(__global const float* a, __global float* c) { int i = get_global_id(0); c[i] = a[i] * 3.0f + 7.0f; }";
        size_t slen = std::strlen(src);
        cl_program prog = (st == 0) ? pCreateProg(ctx, 1, &src, &slen, &st) : nullptr;
        if (st == 0) st = pBuildProg(prog, 1, &dev, nullptr, nullptr, nullptr);
        cl_kernel k = (st == 0) ? pCreateKern(prog, "saxpy3", &st) : nullptr;
        if (st == 0) st = pSetArg(k, 0, sizeof(cl_mem), &bA);
        if (st == 0) st = pSetArg(k, 1, sizeof(cl_mem), &bC);
        if (st == 0) st = pEnqNd(q, k, 1, nullptr, &N, nullptr, 0, nullptr, nullptr);
        if (st == 0) st = pFinish(q);
        if (st == 0) st = pReadBuf(q, bC, 1, 0, N * sizeof(float), outC.data(), 0, nullptr, nullptr);
        if (st == 0) {
            badCount = 0;
            for (size_t i = 0; i < N; ++i) {
                float exp = static_cast<float>(i) * 3.0f + 7.0f;
                if (std::fabs(outC[i] - exp) > 1e-3f) badCount++;
            }
            computeOk = (badCount == 0);
        }
    }
    bool isPvr = (std::strstr(devName, "PowerVR") != nullptr);
    char msg[256];
    std::snprintf(msg, sizeof(msg), "dev='%s' ver='%s' st=%d bad=%d/256", devName, drvVer, (int)st, badCount);
    Record(isPvr && computeOk, "W5_OpenCL_ICD_CDM", msg);
    FreeLibrary(mod);
}

// ---------------------------------------------------------------------------
// W6: 32-bit Vulkan ICD (VulkanDriverNameWow) Physical Device Enumeration
// ---------------------------------------------------------------------------
static void Test_W6_Vulkan()
{
    std::wstring jsonPath;
    if (!ReadClassRegString(REG_WOW(L"VulkanDriverName"), jsonPath)) {
        Record(false, "W6_Vulkan_ICD_Enum", "Vulkan driver name missing in the registry");
        return;
    }
    // The library lies next to the json
    std::wstring dllPath = jsonPath;
    size_t pos = dllPath.find_last_of(L"\\/");
    if (pos != std::wstring::npos)
        dllPath = dllPath.substr(0, pos + 1) + VULKAN_DLL;

    HMODULE mod = LoadLibraryW(dllPath.c_str());
    if (!mod) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "LoadLibrary(%ls) err=%lu", dllPath.c_str(), GetLastError());
        Record(false, "W6_Vulkan_ICD_Enum", msg);
        return;
    }
    typedef void *(__stdcall *PFN_vkGetInstanceProcAddr)(void *, const char *);
    auto pGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(mod, "vk_icdGetInstanceProcAddr"));
    if (!pGipa) {
        Record(false, "W6_Vulkan_ICD_Enum", "vk_icdGetInstanceProcAddr export missing");
        FreeLibrary(mod);
        return;
    }

    typedef int32_t VkResult;
    typedef void *VkInstance;
    typedef void *VkPhysicalDevice;
    struct VkInstanceCreateInfo {
        uint32_t sType; const void *pNext; uint32_t flags; const void *pAppInfo;
        uint32_t nLayers; const char *const *layers; uint32_t nExts; const char *const *exts;
    };
    struct VkPhysicalDeviceProperties {
        uint32_t apiVersion; uint32_t driverVersion; uint32_t vendorID; uint32_t deviceID;
        uint32_t deviceType; char deviceName[256]; uint8_t pad[1024];
    };

    auto pCreateInst = (VkResult (__stdcall *)(const VkInstanceCreateInfo *, const void *, VkInstance *))pGipa(nullptr, "vkCreateInstance");
    VkInstance inst = nullptr;
    VkInstanceCreateInfo ci = {}; ci.sType = 1;
    VkResult vr = pCreateInst ? pCreateInst(&ci, nullptr, &inst) : -999;

    char devName[256] = {};
    uint32_t apiVer = 0;
    uint32_t nDev = 0;
    if (vr == 0 && inst) {
        auto pEnum = (VkResult (__stdcall *)(VkInstance, uint32_t *, VkPhysicalDevice *))pGipa(inst, "vkEnumeratePhysicalDevices");
        auto pProps = (void (__stdcall *)(VkPhysicalDevice, VkPhysicalDeviceProperties *))pGipa(inst, "vkGetPhysicalDeviceProperties");
        auto pDestroy = (void (__stdcall *)(VkInstance, const void *))pGipa(inst, "vkDestroyInstance");
        if (pEnum && pProps) {
            vr = pEnum(inst, &nDev, nullptr);
            if (vr == 0 && nDev > 0) {
                std::vector<VkPhysicalDevice> devs(nDev);
                vr = pEnum(inst, &nDev, devs.data());
                if (vr == 0 && nDev > 0) {
                    VkPhysicalDeviceProperties props = {};
                    pProps(devs[0], &props);
                    apiVer = props.apiVersion;
                    std::memcpy(devName, props.deviceName, 255);
                }
            }
        }
        if (pDestroy) pDestroy(inst, nullptr);
    }
    bool isPvr = (std::strstr(devName, "PowerVR") != nullptr);
    char msg[256];
    std::snprintf(msg, sizeof(msg), "vr=%d nDev=%u dev='%s' api=%u.%u.%u",
                  (int)vr, nDev, devName, (apiVer >> 22) & 0x7F, (apiVer >> 12) & 0x3FF, apiVer & 0xFFF);
    Record(vr == 0 && nDev > 0 && isPvr, "W6_Vulkan_ICD_Enum", msg);
    FreeLibrary(mod);
}

int main(int argc, char **argv)
{
    const char *only = (argc > 1) ? argv[1] : nullptr;
    auto want = [&](const char *tag) { return !only || std::strcmp(only, tag) == 0; };
    std::printf("=== sunxi_gpu " ARCH_NAME " Hardware Acceleration Suite ===\n");
    std::fflush(stdout);
    if (want("W0")) Test_W0_Arch();
    if (want("W1")) Test_W1_D3D9();
    if (want("W2")) Test_W2_D3D11();
    if (want("W3")) Test_W3_D3D12();
    if (want("W4")) Test_W4_OpenGL();
    if (want("W5")) Test_W5_OpenCL();
    if (want("W6")) Test_W6_Vulkan();
    std::printf("=== SUMMARY: %d PASS, %d FAIL ===\n", g_Pass, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}

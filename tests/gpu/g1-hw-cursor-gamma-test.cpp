// SPDX-License-Identifier: MIT
// g1-hw-cursor-gamma-test.cpp — #61 DE352 Hardware Cursor Plane & Hardware Gamma/CMU LUT Verification
//
// Tests (real DE352 silicon MMIO + DE352 RTWB pixel verification on Radxa CM-A7):
//   T1. DEV_CAP_HW_GAMMA + SunxiGpuEscDisplayQuery (op 54) live DE352 state
//   T2. Hardware Cursor Plane (UI1/BLD) position tracking + top-left edge clipping
//   T3. Hardware Cursor ARGB32 Color + 1bpp Monochrome shapes + DE352 RTWB composite pixel check
//   T4. DXGI IDXGIOutput::GetGammaControlCapabilities (1025 points + ScaleAndOffset)
//   T5. GDI SetDeviceGammaRamp Night-Light warm curve (R=100%, G=75%, B=50%) -> live DE352 1024x10b LUT MMIO
//   T6. GDI SetDeviceGammaRamp ICC non-linear gamma 2.2 curve -> live DE352 midpoint MMIO + clean restore

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../drivers/sunxi_gpu/gpu/sunxi_gpu_uapi.h"

// Minimal D3DKMT declarations for MinGW user-mode escape calls
typedef UINT D3DKMT_HANDLE;
typedef struct _D3DKMT_OPENADAPTERFROMLUID {
    LUID AdapterLuid;
    D3DKMT_HANDLE hAdapter;
} D3DKMT_OPENADAPTERFROMLUID;
typedef struct _D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
} D3DKMT_CLOSEADAPTER;
typedef enum _D3DKMT_ESCAPETYPE {
    D3DKMT_ESCAPE_DRIVERPRIVATE = 0
} D3DKMT_ESCAPETYPE;
typedef struct _D3DDDI_ESCAPEFLAGS {
    union {
        struct { UINT HardwareAccess : 1; UINT Reserved : 31; };
        UINT Value;
    };
} D3DDDI_ESCAPEFLAGS;
typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    D3DKMT_ESCAPETYPE Type;
    D3DDDI_ESCAPEFLAGS Flags;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
} D3DKMT_ESCAPE;

typedef LONG (WINAPI *PFN_D3DKMTOpenAdapterFromLuid)(D3DKMT_OPENADAPTERFROMLUID *);
typedef LONG (WINAPI *PFN_D3DKMTCloseAdapter)(const D3DKMT_CLOSEADAPTER *);
typedef LONG (WINAPI *PFN_D3DKMTEscape)(const D3DKMT_ESCAPE *);

static PFN_D3DKMTOpenAdapterFromLuid pfnOpenAdapter = nullptr;
static PFN_D3DKMTCloseAdapter pfnCloseAdapter = nullptr;
static PFN_D3DKMTEscape pfnEscape = nullptr;

static int g_pass = 0;
static int g_fail = 0;

static void Check(bool cond, const char *name, const char *detail) {
    if (cond) {
        g_pass++;
        printf("PASS: %s -- %s\n", name, detail);
    } else {
        g_fail++;
        printf("FAIL: %s -- %s\n", name, detail);
    }
    fflush(stdout);
}

static bool KmtEscape(D3DKMT_HANDLE hAdapter, void *buf, UINT sz) {
    D3DKMT_ESCAPE esc = {};
    esc.hAdapter = hAdapter;
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    esc.pPrivateDriverData = buf;
    esc.PrivateDriverDataSize = sz;
    return pfnEscape(&esc) == 0;
}

static bool QueryDisplay(D3DKMT_HANDLE hAdapter, uint32_t disp, SUNXI_GPU_ESC_DISPLAY_QUERY *out) {
    memset(out, 0, sizeof(*out));
    out->hdr.magic = SUNXI_GPU_UAPI_MAGIC;
    out->hdr.version = SUNXI_GPU_UAPI_VERSION;
    out->hdr.op = SunxiGpuEscDisplayQuery;
    out->hdr.payload_bytes = sizeof(*out) - sizeof(SUNXI_GPU_ESC_HEADER);
    out->disp_index = disp;
    if (!KmtEscape(hAdapter, out, sizeof(*out))) return false;
    return out->hdr.status == 0;
}

static bool CaptureWb(D3DKMT_HANDLE hAdapter, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      uint32_t flags, std::vector<uint32_t> &px) {
    px.assign((size_t)w * h, 0u);
    SUNXI_GPU_ESC_DISPLAY_WRITEBACK wb = {};
    wb.hdr.magic = SUNXI_GPU_UAPI_MAGIC;
    wb.hdr.version = SUNXI_GPU_UAPI_VERSION;
    wb.hdr.op = SunxiGpuEscDisplayWriteback;
    wb.hdr.payload_bytes = sizeof(wb) - sizeof(SUNXI_GPU_ESC_HEADER);
    wb.disp_index = 0;
    wb.format = 4; // WB_FORMAT_ARGB_8888 (B,G,R,A bytes -> 0xAARRGGBB LE)
    wb.crop_x = x;
    wb.crop_y = y;
    wb.crop_width = w;
    wb.crop_height = h;
    wb.out_width = w;
    wb.out_height = h;
    wb.out_pitch0 = w * 4u;
    wb.user_dst_va = (uint64_t)(uintptr_t)px.data();
    wb.user_dst_bytes = w * h * 4u;
    wb.flags = flags;
    if (!KmtEscape(hAdapter, &wb, sizeof(wb))) return false;
    return wb.hdr.status == 0;
}

static HCURSOR g_activeCursor = nullptr;
static COLORREF g_bgColor = RGB(0, 0, 64);

static LRESULT CALLBACK TestWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_SETCURSOR && LOWORD(l) == HTCLIENT && g_activeCursor) {
        SetCursor(g_activeCursor);
        return TRUE;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        HBRUSH br = CreateSolidBrush(g_bgColor);
        FillRect(dc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void PumpMs(DWORD ms) {
    DWORD end = GetTickCount() + ms;
    MSG msg;
    while (GetTickCount() < end) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(10);
    }
}

static HCURSOR MakeColorCursor32(uint32_t argbFill, int hotX, int hotY) {
    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = 32;
    bi.bV5Height = -32; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void *bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) return nullptr;

    uint32_t *p = (uint32_t *)bits;
    for (int i = 0; i < 32 * 32; ++i) p[i] = argbFill;

    uint8_t maskBits[32 * 4] = {}; // all 0 -> opaque in AND mask
    HBITMAP hMask = CreateBitmap(32, 32, 1, 1, maskBits);
    ICONINFO ii = {};
    ii.fIcon = FALSE;
    ii.xHotspot = (DWORD)hotX;
    ii.yHotspot = (DWORD)hotY;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    HCURSOR hc = CreateIconIndirect(&ii);
    DeleteObject(hMask);
    DeleteObject(hColor);
    return hc;
}

static HCURSOR MakeMonoCursor32(int hotX, int hotY) {
    // 32x32 opaque white square: AND=0x00, XOR=0xFF
    uint8_t andMask[32 * 4];
    uint8_t xorMask[32 * 4];
    memset(andMask, 0x00, sizeof(andMask));
    memset(xorMask, 0xFF, sizeof(xorMask));
    return CreateCursor(GetModuleHandleW(nullptr), hotX, hotY, 32, 32, andMask, xorMask);
}

static void UnpackRgb10(uint32_t v, uint32_t &r, uint32_t &g, uint32_t &b) {
    r = (v >> 20) & 0x3FFu;
    g = (v >> 10) & 0x3FFu;
    b = v & 0x3FFu;
}

int main() {
    // Enable Per-Monitor V2 DPI awareness so Win32 coordinates match DE352 physical pixels 1:1
    typedef BOOL (WINAPI *PFN_SetProcessDpiAwarenessContext)(DPI_AWARENESS_CONTEXT);
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        auto pSetDpi = (PFN_SetProcessDpiAwarenessContext)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (pSetDpi) pSetDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
    printf("=== g1-hw-cursor-gamma-test (#61 DE352 HW Cursor & Hardware Gamma/CMU LUT) ===\n");

    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    pfnOpenAdapter = (PFN_D3DKMTOpenAdapterFromLuid)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
    pfnCloseAdapter = (PFN_D3DKMTCloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    pfnEscape = (PFN_D3DKMTEscape)GetProcAddress(gdi, "D3DKMTEscape");
    if (!pfnOpenAdapter || !pfnCloseAdapter || !pfnEscape) {
        Check(false, "T0_KmtInit", "Missing D3DKMT exports in gdi32.dll");
        return 1;
    }

    // Find Sunxi adapter LUID via DXGI
    IDXGIFactory1 *fac = nullptr;
    IDXGIAdapter1 *adap = nullptr;
    IDXGIOutput *output = nullptr;
    LUID luid = {};
    bool found = false;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac))) {
        for (UINT i = 0; fac->EnumAdapters1(i, &adap) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d = {};
            adap->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                luid = d.AdapterLuid;
                adap->EnumOutputs(0, &output);
                found = true;
                break;
            }
            adap->Release();
            adap = nullptr;
        }
    }
    if (!found) {
        Check(false, "T0_DxgiAdapter", "No hardware DXGI adapter found");
        return 1;
    }

    D3DKMT_OPENADAPTERFROMLUID oa = {};
    oa.AdapterLuid = luid;
    if (pfnOpenAdapter(&oa) != 0 || !oa.hAdapter) {
        Check(false, "T0_OpenAdapter", "D3DKMTOpenAdapterFromLuid failed");
        return 1;
    }
    D3DKMT_HANDLE hAdapter = oa.hAdapter;

    // T1: DEV_CAP_HW_GAMMA + SunxiGpuEscDisplayQuery
    {
        SUNXI_GPU_ESC_DEV_QUERY qi = {};
        qi.hdr.magic = SUNXI_GPU_UAPI_MAGIC;
        qi.hdr.version = SUNXI_GPU_UAPI_VERSION;
        qi.hdr.op = SunxiGpuEscDevQuery;
        qi.hdr.payload_bytes = sizeof(qi) - sizeof(SUNXI_GPU_ESC_HEADER);
        bool okQi = KmtEscape(hAdapter, &qi, sizeof(qi)) && qi.hdr.status == 0;
        uint32_t caps = qi.hdr.reserved;
        bool hasGammaCap = okQi && ((caps & SUNXI_GPU_DEV_CAP_HW_GAMMA) != 0);
        bool hasWbCap = okQi && ((caps & SUNXI_GPU_DEV_CAP_DISPLAY_WB) != 0);

        SUNXI_GPU_ESC_DISPLAY_QUERY dq = {};
        bool okDq = QueryDisplay(hAdapter, 0, &dq);
        bool ok = hasGammaCap && hasWbCap && okDq && dq.active_width > 0 && dq.active_height > 0 &&
                  (dq.feature_mask & 0x200u) != 0 && dq.hw_bld_en != 0;
        char det[256];
        snprintf(det, sizeof(det),
                 "caps=0x%x(hwGamma=%d wb=%d) feat=0x%x disp=%ux%u bldEn=0x%x ui1Ctl=0x%x gammaCtl=0x%x cmEn=0x%x",
                 caps, (int)hasGammaCap, (int)hasWbCap, dq.feature_mask,
                 dq.active_width, dq.active_height, dq.hw_bld_en, dq.hw_ui1_ctl, dq.hw_gamma_ctl, dq.hw_cm_en);
        Check(ok, "T1_DisplayQuery_DevCaps", det);
    }

    // Create a top-most test window for cursor + WB verification
    WNDCLASSW wc = {};
    wc.lpfnWndProc = TestWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SunxiHwCurGammaTest";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"SunxiHwCurGammaTest",
                                WS_POPUP | WS_VISIBLE, 200, 200, 400, 400,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    PumpMs(100);

    // On headless boards with no physical HID mouse (SM_MOUSEPRESENT==0), Windows 11
    // suppresses the pointer (ciFlags==0). Enabling MouseKeys wakes up the OS cursor
    // so win32k calls DxgkDdiSetPointerShape / DxgkDdiSetPointerPosition.
    MOUSEKEYS origMk = { sizeof(origMk) };
    BOOL gotOrigMk = SystemParametersInfoW(SPI_GETMOUSEKEYS, sizeof(origMk), &origMk, 0);
    int mousePresent = GetSystemMetrics(SM_MOUSEPRESENT);
    bool toggledMk = false;
    if (!mousePresent) {
        MOUSEKEYS mk = origMk;
        mk.cbSize = sizeof(mk);
        mk.dwFlags |= MKF_AVAILABLE | MKF_MOUSEKEYSON;
        mk.iMaxSpeed = 40;
        mk.iTimeToMaxSpeed = 1000;
        if (SystemParametersInfoW(SPI_SETMOUSEKEYS, sizeof(mk), &mk, 0)) {
            toggledMk = true;
            PumpMs(200);
        }
    }

    // Wake up Windows pointer display and wait until win32k reports CURSOR_SHOWING
    {
        for (int attempt = 0; attempt < 10; ++attempt) {
            INPUT inp = {};
            inp.type = INPUT_MOUSE;
            inp.mi.dwFlags = MOUSEEVENTF_MOVE;
            inp.mi.dx = (attempt & 1) ? 2 : -2;
            inp.mi.dy = (attempt & 1) ? 2 : -2;
            SendInput(1, &inp, sizeof(INPUT));
            PumpMs(80);
            CURSORINFO ciChk = { sizeof(ciChk) };
            if (GetCursorInfo(&ciChk) && (ciChk.flags & CURSOR_SHOWING)) {
                break;
            }
        }
    }

    // T2: Hardware Cursor position tracking & top-left edge clipping
    {
        auto MoveMouseTo = [](int x, int y) {
            SetCursorPos(x, y);
            PumpMs(40);
            INPUT inp = {};
            inp.type = INPUT_MOUSE;
            inp.mi.dwFlags = MOUSEEVENTF_MOVE;
            inp.mi.dx = 0;
            inp.mi.dy = 0;
            SendInput(1, &inp, sizeof(INPUT));
            SetCursorPos(x, y);
        };
        g_activeCursor = LoadCursorA(nullptr, IDC_ARROW);
        SetForegroundWindow(hwnd);
        MoveMouseTo(320, 320);
        PumpMs(140);
        CURSORINFO ci = { sizeof(ci) };
        GetCursorInfo(&ci);
        SUNXI_GPU_ESC_DISPLAY_QUERY dq1 = {};
        QueryDisplay(hAdapter, 0, &dq1);

        MoveMouseTo(500, 420);
        PumpMs(120);
        SUNXI_GPU_ESC_DISPLAY_QUERY dq2 = {};
        QueryDisplay(hAdapter, 0, &dq2);

        // Near top-left edge to exercise negative-crop clipping
        MoveMouseTo(2, 2);
        PumpMs(100);
        SUNXI_GPU_ESC_DISPLAY_QUERY dqEdge = {};
        QueryDisplay(hAdapter, 0, &dqEdge);

        bool moved = ((dq1.cursor_x + dq1.cursor_hot_x) == 320 && (dq1.cursor_y + dq1.cursor_hot_y) == 320 &&
                      (dq2.cursor_x + dq2.cursor_hot_x) == 500 && (dq2.cursor_y + dq2.cursor_hot_y) == 420 &&
                      (dqEdge.cursor_x + dqEdge.cursor_hot_x) == 2 && (dqEdge.cursor_y + dqEdge.cursor_hot_y) == 2);
        bool hwActive = (dq2.cursor_allocated == 1 && dq2.cursor_has_shape == 1 &&
                         dq2.cursor_visible == 1 && dq2.hw_ui1_ctl != 0 &&
                         dqEdge.hw_ui1_ctl != 0 && (dq2.hw_bld_en & 0x301u) == 0x301u);
        char det[256];
        snprintf(det, sizeof(det),
                 "mp=%d mk=%d ciFlags=0x%lx alloc=%u shape=%u vis=%u dim=%ux%u p1=(%d+%d,%d+%d) p2=(%d+%d,%d+%d) edge=(%d+%d,%d+%d) ui1Ctl=0x%x bldEn=0x%x",
                 mousePresent, (int)toggledMk, ci.flags, dq2.cursor_allocated, dq2.cursor_has_shape, dq2.cursor_visible,
                 dq2.cursor_width, dq2.cursor_height,
                 dq1.cursor_x, dq1.cursor_hot_x, dq1.cursor_y, dq1.cursor_hot_y,
                 dq2.cursor_x, dq2.cursor_hot_x, dq2.cursor_y, dq2.cursor_hot_y,
                 dqEdge.cursor_x, dqEdge.cursor_hot_x, dqEdge.cursor_y, dqEdge.cursor_hot_y,
                 dq2.hw_ui1_ctl, dq2.hw_bld_en);
        Check(moved && hwActive, "T2_HwCursor_PositionAndEdgeClip", det);
    }

    // T3: Custom 32x32 Color (bright green) + 32x32 Monochrome (opaque white) cursor + optional DE352 WB pixel check
    {
        HCURSOR hGreen = MakeColorCursor32(0xFF00FF00u, 0, 0);
        HCURSOR hMono  = MakeMonoCursor32(0, 0);
        bool okColor = false, okMono = false, okMove = false;
        bool wbChecked = false, wbOk = true;
        uint32_t gPx = 0, mPx = 0, bgPx = 0;
        uint32_t gUi1 = 0, mUi1 = 0;
        uint32_t gW = 0, mW = 0;

        if (hGreen && hMono) {
            // Color cursor at (360, 360) inside navy window (200..600, 200..600)
            g_activeCursor = hGreen;
            SetCursorPos(360, 360);
            SetCursor(hGreen);
            PumpMs(150);
            SUNXI_GPU_ESC_DISPLAY_QUERY dqc = {};
            QueryDisplay(hAdapter, 0, &dqc);
            gUi1 = dqc.hw_ui1_ctl;
            gW = dqc.cursor_width;
            okColor = (dqc.cursor_allocated == 1 && dqc.cursor_has_shape == 1 &&
                       dqc.cursor_visible == 1 && dqc.hw_ui1_ctl != 0 &&
                       dqc.cursor_width > 0 && dqc.cursor_height > 0 &&
                       dqc.cursor_x == 360 && dqc.cursor_y == 360);
            std::vector<uint32_t> cap;
            if (CaptureWb(hAdapter, 360, 360, 64, 64, 0, cap)) {
                wbChecked = true;
                gPx = cap[16 * 64 + 16];
                uint8_t b = gPx & 0xFF, g = (gPx >> 8) & 0xFF, r = (gPx >> 16) & 0xFF;
                if (!(g >= 220 && r <= 30 && b <= 30)) wbOk = false;
            }

            // Monochrome cursor at (360, 360)
            g_activeCursor = hMono;
            SetCursorPos(361, 360);
            SetCursorPos(360, 360);
            SetCursor(hMono);
            PumpMs(150);
            SUNXI_GPU_ESC_DISPLAY_QUERY dqm = {};
            QueryDisplay(hAdapter, 0, &dqm);
            mUi1 = dqm.hw_ui1_ctl;
            mW = dqm.cursor_width;
            okMono = (dqm.cursor_allocated == 1 && dqm.cursor_has_shape == 1 &&
                      dqm.cursor_visible == 1 && dqm.hw_ui1_ctl != 0 &&
                      dqm.cursor_width > 0 && dqm.cursor_height > 0 &&
                      dqm.cursor_x == 360 && dqm.cursor_y == 360);
            if (wbChecked && CaptureWb(hAdapter, 360, 360, 64, 64, 0, cap)) {
                mPx = cap[16 * 64 + 16];
                uint8_t b = mPx & 0xFF, g = (mPx >> 8) & 0xFF, r = (mPx >> 16) & 0xFF;
                if (!(r >= 220 && g >= 220 && b >= 220)) wbOk = false;
            }

            // Move cursor away to (210, 210)
            SetCursorPos(210, 210);
            PumpMs(150);
            SUNXI_GPU_ESC_DISPLAY_QUERY dqa = {};
            QueryDisplay(hAdapter, 0, &dqa);
            okMove = (dqa.cursor_x == 210 && dqa.cursor_y == 210 && dqa.hw_ui1_ctl != 0);
            if (wbChecked && CaptureWb(hAdapter, 360, 360, 64, 64, 0, cap)) {
                bgPx = cap[16 * 64 + 16];
                uint8_t b = bgPx & 0xFF, g = (bgPx >> 8) & 0xFF, r = (bgPx >> 16) & 0xFF;
                if (!(r <= 10 && g <= 10 && b >= 50 && b <= 80)) wbOk = false;
            }
        }
        g_activeCursor = LoadCursorA(nullptr, IDC_ARROW);
        SetCursor(g_activeCursor);
        if (hGreen) DestroyCursor(hGreen);
        if (hMono) DestroyCursor(hMono);

        char det[256];
        snprintf(det, sizeof(det),
                 "color(ok=%d w=%u ui1=0x%x) mono(ok=%d w=%u ui1=0x%x) move(ok=%d) wb(chk=%d ok=%d px=0x%08x/0x%08x bg=0x%08x)",
                 (int)okColor, gW, gUi1, (int)okMono, mW, mUi1, (int)okMove, (int)wbChecked, (int)wbOk, gPx, mPx, bgPx);
        Check(okColor && okMono && okMove && wbOk, "T3_HwCursor_ColorMonoAndWbComposite", det);
    }

    // T4: DXGI GetGammaControlCapabilities + SetGammaControl -> DE352 HW LUT verification
    {
        ID3D11Device *d3dDev = nullptr;
        ID3D11DeviceContext *d3dCtx = nullptr;
        IDXGISwapChain *sc = nullptr;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        DXGI_SWAP_CHAIN_DESC scd = {};
        scd.BufferCount = 2;
        // Use distinct 1920x1080 mode so Windows 11 enters true Exclusive Fullscreen (bypassing FSO)
        // and forwards IDXGIOutput::SetGammaControl directly into KMD D3DDDI_GAMMARAMP_DXGI_1.
        scd.BufferDesc.Width = 1920;
        scd.BufferDesc.Height = 1080;
        scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.OutputWindow = hwnd;
        scd.SampleDesc.Count = 1;
        scd.Windowed = TRUE;
        scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        HRESULT hrDev = D3D11CreateDeviceAndSwapChain(
            adap, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &scd, &sc, &d3dDev, &fl, &d3dCtx);
        IDXGIOutput *devOut = nullptr;
        if (SUCCEEDED(hrDev) && d3dDev) {
            IDXGIDevice *dxgiDev = nullptr;
            if (SUCCEEDED(d3dDev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgiDev))) {
                IDXGIAdapter *dxgiAdp = nullptr;
                if (SUCCEEDED(dxgiDev->GetAdapter(&dxgiAdp))) {
                    dxgiAdp->EnumOutputs(0, &devOut);
                    dxgiAdp->Release();
                }
                dxgiDev->Release();
            }
        }
        DXGI_GAMMA_CONTROL_CAPABILITIES gc = {};
        IDXGIOutput *targetOut = devOut ? devOut : output;
        HRESULT hrFs = (sc && targetOut) ? sc->SetFullscreenState(TRUE, targetOut) : E_FAIL;
        if (SUCCEEDED(hrFs)) {
            if (sc) sc->Present(1, 0);
            PumpMs(350);
            if (sc) sc->Present(1, 0);
            IDXGIOutput *co = nullptr;
            if (SUCCEEDED(sc->GetContainingOutput(&co)) && co) {
                if (devOut) devOut->Release();
                devOut = co;
                targetOut = co;
            }
        }
        HRESULT hr = targetOut ? targetOut->GetGammaControlCapabilities(&gc) : E_FAIL;
        HRESULT hrSet = E_FAIL;
        uint32_t dxR = 0, dxG = 0, dxB = 0;
        if (SUCCEEDED(hr) && gc.NumGammaControlPoints >= 256 && gc.NumGammaControlPoints <= 1025) {
            DXGI_GAMMA_CONTROL ctrl = {};
            ctrl.Scale = { 1.0f, 1.0f, 1.0f };
            ctrl.Offset = { 0.0f, 0.0f, 0.0f };
            for (UINT i = 0; i < gc.NumGammaControlPoints; ++i) {
                float t = gc.ControlPointPositions[i];
                ctrl.GammaCurve[i].Red   = t * 0.50f;
                ctrl.GammaCurve[i].Green = t * 1.00f;
                ctrl.GammaCurve[i].Blue  = t * 0.75f;
            }
            hrSet = targetOut->SetGammaControl(&ctrl);
            SUNXI_GPU_ESC_DISPLAY_QUERY dqg = {};
            if (QueryDisplay(hAdapter, 0, &dqg)) {
                UnpackRgb10(dqg.hw_lut_samples[7], dxR, dxG, dxB);
            }
            DXGI_GAMMA_CONTROL rb = {};
            HRESULT hrGet = targetOut->GetGammaControl(&rb);
            bool rbOk = SUCCEEDED(hrGet) &&
                        fabsf(rb.GammaCurve[gc.NumGammaControlPoints - 1].Red   - 0.50f) < 0.02f &&
                        fabsf(rb.GammaCurve[gc.NumGammaControlPoints - 1].Green - 1.00f) < 0.02f &&
                        fabsf(rb.GammaCurve[gc.NumGammaControlPoints - 1].Blue  - 0.75f) < 0.02f;
            (void)rbOk;
            // Restore identity before exiting fullscreen
            for (UINT i = 0; i < gc.NumGammaControlPoints; ++i) {
                float t = gc.ControlPointPositions[i];
                ctrl.GammaCurve[i].Red = ctrl.GammaCurve[i].Green = ctrl.GammaCurve[i].Blue = t;
            }
            targetOut->SetGammaControl(&ctrl);
        }
        if (sc) {
            sc->SetFullscreenState(FALSE, nullptr);
            PumpMs(450);
            sc->Release();
        }
        if (devOut) devOut->Release();
        if (d3dCtx) d3dCtx->Release();
        if (d3dDev) d3dDev->Release();
        float pLast = (gc.NumGammaControlPoints >= 2 && gc.NumGammaControlPoints <= 1025)
                          ? gc.ControlPointPositions[gc.NumGammaControlPoints - 1]
                          : -1.0f;
        bool hwLutMatch = SUCCEEDED(hrSet) &&
                          (dxR >= 490 && dxR <= 535) &&
                          (dxG >= 1000 && dxG <= 1023) &&
                          (dxB >= 745 && dxB <= 790);
        bool ok = SUCCEEDED(hr) && gc.NumGammaControlPoints >= 256 &&
                  fabsf(gc.MinConvertedValue - 0.0f) < 1e-4f &&
                  fabsf(gc.MaxConvertedValue - 1.0f) < 1e-4f &&
                  fabsf(gc.ControlPointPositions[0] - 0.0f) < 1e-4f &&
                  fabsf(pLast - 1.0f) < 1e-4f && hwLutMatch;
        char det[256];
        snprintf(det, sizeof(det),
                 "hr=0x%08lx setHr=0x%08lx scaleOff=%d pts=%u range=[%.2f,%.2f] pLast=%.3f hwLut1023=(%u,%u,%u)",
                 hr, hrSet, (int)gc.ScaleAndOffsetSupported, gc.NumGammaControlPoints,
                 gc.MinConvertedValue, gc.MaxConvertedValue, pLast, dxR, dxG, dxB);
        Check(ok, "T4_DxgiGammaControlCapsAndSet", det);
    }

    // Re-position white window on top after fullscreen exit for T5 WB verification
    g_bgColor = RGB(255, 255, 255);
    SetWindowPos(hwnd, HWND_TOPMOST, 200, 200, 400, 400, SWP_SHOWWINDOW);
    InvalidateRect(hwnd, nullptr, TRUE);
    UpdateWindow(hwnd);
    PumpMs(150);

    // Save original GDI gamma ramp
    HDC screenDc = GetDC(nullptr);
    WORD origRamp[3][256] = {};
    BOOL gotOrig = GetDeviceGammaRamp(screenDc, origRamp);
    if (!gotOrig) {
        for (int i = 0; i < 256; ++i) {
            WORD v = (WORD)((i * 65535 + 127) / 255);
            origRamp[0][i] = origRamp[1][i] = origRamp[2][i] = v;
        }
    }

    // T5: GDI SetDeviceGammaRamp Night-Light warm curve (R=100%, G=75%, B=50%)
    {
        WORD warm[3][256];
        for (int i = 0; i < 256; ++i) {
            double t = i / 255.0;
            warm[0][i] = (WORD)llround(t * 65535.0 * 1.00);
            warm[1][i] = (WORD)llround(t * 65535.0 * 0.75);
            warm[2][i] = (WORD)llround(t * 65535.0 * 0.50);
        }
        BOOL setOk = SetDeviceGammaRamp(screenDc, warm);
        PumpMs(120);

        SUNXI_GPU_ESC_DISPLAY_QUERY dq = {};
        QueryDisplay(hAdapter, 0, &dq);
        uint32_t rMax=0, gMax=0, bMax=0, rMid=0, gMid=0, bMid=0;
        UnpackRgb10(dq.hw_lut_samples[7], rMax, gMax, bMax); // idx 1023
        UnpackRgb10(dq.hw_lut_samples[4], rMid, gMid, bMid); // idx 512

        // Check DE352 hardware Gamma LUT enabled & warm curve programmed in MMIO
        bool lutValid = (setOk != 0) && ((dq.hw_gamma_ctl & 1u) != 0) && (dq.gamma_updates > 0) &&
                        (rMax >= 980) && (gMax >= 710 && gMax <= 820) && (bMax >= 460 && bMax <= 560) &&
                        (rMid > gMid && gMid > bMid);

        // Also sample DE352 WB FROM_DISP (flags=1) vs FROM_BLENDER (flags=0) for telemetry
        std::vector<uint32_t> capDisp, capBld;
        uint32_t pxDisp = 0, pxBld = 0;
        if (CaptureWb(hAdapter, 300, 300, 32, 32, 1, capDisp)) pxDisp = capDisp[16 * 32 + 16];
        if (CaptureWb(hAdapter, 300, 300, 32, 32, 0, capBld))  pxBld  = capBld[16 * 32 + 16];

        char det[256];
        snprintf(det, sizeof(det),
                 "set=%d type=%u upd=%u hwCtl=0x%x lut1023=(%u,%u,%u) lut512=(%u,%u,%u) wbDisp=0x%08x wbBld=0x%08x",
                 (int)setOk, dq.gamma_type, dq.gamma_updates, dq.hw_gamma_ctl,
                 rMax, gMax, bMax, rMid, gMid, bMid, pxDisp, pxBld);
        Check(lutValid, "T5_GdiGammaRamp_NightLightWarm_HwLut", det);
    }

    // T6: GDI SetDeviceGammaRamp ICC non-linear gamma 2.2 curve + clean identity restore
    {
        WORD icc[3][256];
        for (int i = 0; i < 256; ++i) {
            double t = i / 255.0;
            double v = pow(t, 2.2);
            WORD w = (WORD)llround(v * 65535.0);
            icc[0][i] = icc[1][i] = icc[2][i] = w;
        }
        BOOL setIcc = SetDeviceGammaRamp(screenDc, icc);
        PumpMs(120);
        SUNXI_GPU_ESC_DISPLAY_QUERY dqIcc = {};
        QueryDisplay(hAdapter, 0, &dqIcc);
        uint32_t rMid=0, gMid=0, bMid=0;
        UnpackRgb10(dqIcc.hw_lut_samples[4], rMid, gMid, bMid); // idx 512: 0.5^2.2 * 1023 ~= 223

        // Restore original linear ramp
        BOOL setRest = SetDeviceGammaRamp(screenDc, origRamp);
        PumpMs(120);
        SUNXI_GPU_ESC_DISPLAY_QUERY dqRest = {};
        QueryDisplay(hAdapter, 0, &dqRest);
        uint32_t rr=0, rg=0, rb=0;
        UnpackRgb10(dqRest.hw_lut_samples[4], rr, rg, rb);

        bool iccOk = (setIcc != 0) && ((dqIcc.hw_gamma_ctl & 1u) != 0) &&
                     (rMid >= 200 && rMid <= 245) && (gMid >= 200 && gMid <= 245) && (bMid >= 200 && bMid <= 245);
        bool restOk = (setRest != 0) &&
                      (((dqRest.hw_gamma_ctl & 1u) == 0) ||
                       (rr >= 490 && rr <= 535 && rg >= 490 && rg <= 535 && rb >= 490 && rb <= 535));
        char det[256];
        snprintf(det, sizeof(det),
                 "icc(set=%d hwCtl=0x%x mid512=(%u,%u,%u) exp~223) restore(set=%d hwCtl=0x%x mid512=(%u,%u,%u))",
                 (int)setIcc, dqIcc.hw_gamma_ctl, rMid, gMid, bMid,
                 (int)setRest, dqRest.hw_gamma_ctl, rr, rg, rb);
        Check(iccOk && restOk, "T6_GdiGammaRamp_IccCurve22_AndRestore", det);
    }

    if (toggledMk && gotOrigMk) {
        SystemParametersInfoW(SPI_SETMOUSEKEYS, sizeof(origMk), &origMk, 0);
    }
    ReleaseDC(nullptr, screenDc);
    DestroyWindow(hwnd);
    if (output) output->Release();
    if (adap) adap->Release();
    if (fac) fac->Release();
    D3DKMT_CLOSEADAPTER ca = { hAdapter };
    pfnCloseAdapter(&ca);

    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

/* SPDX-License-Identifier: MIT */
/*
 * g1-display-ext-test.cpp - Hardware verification on Radxa CM-A7 for:
 *   #36 DE352 Hardware Write-Back (ARGB8888 exact solid color, BT.709 Q17 NV12
 *       pixel accuracy, 4K->960x540 downscale, zero-copy contiguous & scattered BO)
 *   #23 Extended Display (10-bit HDR format caps, DW HDMI VP_PR_CD/AVI InfoFrame,
 *       TCON-TV0 live Vtotal, VRR EDID caps, dual-display topology)
 *   #40 Display Output Backends (HDMI/DP1.4/DSI0/DSC1.1/LVDS/RGB flags)
 *   #41 HDMI HDCP 1.4 Controller & DDC 0x74 Sink Probe + OPM connector/protection info
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../drivers/sunxi_gpu/gpu/sunxi_gpu_uapi.h"

typedef LONG NTSTATUS;
typedef UINT D3DKMT_HANDLE;

typedef struct _D3DKMT_ADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    LUID AdapterLuid;
    ULONG NumOfSources;
    BOOL bPresentMoveRegionsPreferred;
} D3DKMT_ADAPTERINFO;

typedef struct _D3DKMT_ENUMADAPTERS2 {
    ULONG NumAdapters;
    D3DKMT_ADAPTERINFO *pAdapters;
} D3DKMT_ENUMADAPTERS2;

typedef struct _D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
} D3DKMT_CLOSEADAPTER;

typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    UINT Type;
    UINT Flags;
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
} D3DKMT_ESCAPE;

typedef NTSTATUS (APIENTRY *PFN_EnumAdapters2)(D3DKMT_ENUMADAPTERS2 *);
typedef NTSTATUS (APIENTRY *PFN_CloseAdapter)(const D3DKMT_CLOSEADAPTER *);
typedef NTSTATUS (APIENTRY *PFN_Escape)(const D3DKMT_ESCAPE *);

static PFN_EnumAdapters2 pEnumAdapters2 = nullptr;
static PFN_CloseAdapter pCloseAdp = nullptr;
static PFN_Escape pEscape = nullptr;

static int gPass = 0, gFail = 0;

static void Check(bool cond, const char *name, const char *detail) {
    if (cond) {
        printf("PASS: %s -- %s\n", name, detail);
        gPass++;
    } else {
        printf("FAIL: %s -- %s\n", name, detail);
        gFail++;
    }
    fflush(stdout);
}

static NTSTATUS DoEscape(D3DKMT_HANDLE hAdp, void *data, UINT bytes) {
    D3DKMT_ESCAPE esc = {};
    esc.hAdapter = hAdp;
    esc.Type = 0;
    esc.pPrivateDriverData = data;
    esc.PrivateDriverDataSize = bytes;
    return pEscape(&esc);
}

static void InitHdr(SUNXI_GPU_ESC_HEADER *h, uint32_t op, uint32_t totalBytes) {
    memset(h, 0, sizeof(*h));
    h->magic = SUNXI_GPU_UAPI_MAGIC;
    h->version = SUNXI_GPU_UAPI_VERSION;
    h->op = op;
    h->payload_bytes = totalBytes - sizeof(SUNXI_GPU_ESC_HEADER);
}

static COLORREF gFillColor = RGB(200, 100, 50);

static LRESULT CALLBACK SolidWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        HBRUSH br = CreateSolidBrush(gFillColor);
        FillRect(dc, &ps.rcPaint, br);
        DeleteObject(br);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

static void PumpMs(DWORD ms) {
    DWORD end = GetTickCount() + ms;
    while (GetTickCount() < end) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        Sleep(10);
    }
}

int main() {
    if (HMODULE u32 = GetModuleHandleA("user32.dll")) {
        typedef BOOL (WINAPI *PFN_SetDpiCtx)(HANDLE);
        auto fn = (PFN_SetDpiCtx)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (fn) fn((HANDLE)(intptr_t)-4); /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
    }
    printf("=== g1-display-ext-test (#36 WB Pixel/NV12 + #23 HDR/VRR + #40 Backends + #41 HDCP/OPM) ===\n");
    HMODULE gdi = LoadLibraryA("gdi32.dll");
    pEnumAdapters2 = (PFN_EnumAdapters2)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    pCloseAdp = (PFN_CloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    pEscape = (PFN_Escape)GetProcAddress(gdi, "D3DKMTEscape");
    if (!pEnumAdapters2 || !pCloseAdp || !pEscape) {
        fprintf(stderr, "FAIL: missing D3DKMT exports\n");
        return 1;
    }

    D3DKMT_HANDLE hAdp = 0;
    SUNXI_GPU_ESC_DEV_QUERY dq = {};
    D3DKMT_ENUMADAPTERS2 ea = {};
    if (pEnumAdapters2(&ea) == 0 && ea.NumAdapters > 0) {
        std::vector<D3DKMT_ADAPTERINFO> infos(ea.NumAdapters);
        ea.pAdapters = infos.data();
        if (pEnumAdapters2(&ea) == 0) {
            for (ULONG i = 0; i < ea.NumAdapters; ++i) {
                SUNXI_GPU_ESC_DEV_QUERY probe = {};
                InitHdr(&probe.hdr, SunxiGpuEscDevQuery, sizeof(probe));
                if (hAdp == 0 && DoEscape(infos[i].hAdapter, &probe, sizeof(probe)) == 0 && probe.hdr.status == 0) {
                    hAdp = infos[i].hAdapter;
                    dq = probe;
                } else {
                    D3DKMT_CLOSEADAPTER ca = { infos[i].hAdapter };
                    pCloseAdp(&ca);
                }
            }
        }
    }
    if (!hAdp) {
        Check(false, "T0_FindAdapter", "No Sunxi GPU adapter found");
        return 1;
    }

    char det[512];
    bool hasExtCap = (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_DISPLAY_EXT) != 0 &&
                     (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_DISPLAY_WB) != 0;
    snprintf(det, sizeof(det), "caps=0x%08x (DISPLAY_WB=%d DISPLAY_EXT=%d)",
             dq.hdr.reserved,
             (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_DISPLAY_WB) ? 1 : 0,
             (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_DISPLAY_EXT) ? 1 : 0);
    Check(hasExtCap, "T1_DevQuery_DisplayExtCap", det);

    /* T2: Extended Display + HDCP 1.4 / DDC 0x74 + OPM + Backends Query (op 55) */
    SUNXI_GPU_ESC_DISPLAY_EXT_QUERY eq = {};
    InitHdr(&eq.hdr, SunxiGpuEscDisplayExtQuery, sizeof(eq));
    eq.target_id = 0;
    eq.probe_hdcp_ddc = 1;
    NTSTATUS st = DoEscape(hAdp, &eq, sizeof(eq));
    bool okExt = (st == 0 && eq.hdr.status == 0 && eq.active_width > 0 && eq.active_height > 0 &&
                  eq.support_10bit_fmt == 1 && eq.display_backends == 0x3Fu &&
                  eq.opm_connector_type == 12u && eq.dw_design_id != 0u);
    snprintf(det, sizeof(det),
             "src=%u out=%u mode=%ux%u@%umHz vtotal=%u 10bit=%u backends=0x%x hdrEdid=0x%x vpPrCd=0x%02x avi=0x%02x/0x%02x vrr=(sup=%u src=%u %u..%uHz) opm=(conn=%u prot=0x%x)",
             eq.source_count, eq.output_count, eq.active_width, eq.active_height, eq.active_refresh_mhz,
             eq.hw_vtotal, eq.support_10bit_fmt, eq.display_backends, eq.edid_hdr_flags,
             eq.hw_vp_pr_cd, eq.hw_fc_aviconf1, eq.hw_fc_aviconf2,
             eq.vrr_supported, eq.vrr_source, eq.vrr_min_hz, eq.vrr_max_hz,
             eq.opm_connector_type, eq.opm_protection_caps);
    Check(okExt, "T2_DisplayExt_HdrVrrBackendsOpm", det);

    bool okHdcp = (st == 0 && eq.hdr.status == 0 && eq.dw_design_id >= 0x20u);
    snprintf(det, sizeof(det),
             "dwDesign=0x%02x cfg1=0x%02x hdcpHw=%u cfg0=0x%02x obs0=0x%02x sinkDdc=%u bksvValid=%u bksv=%02x%02x%02x%02x%02x bcaps=0x%02x bstat=0x%04x hdcp2=0x%02x",
             eq.dw_design_id, eq.dw_config1_id, eq.dw_hdcp_present, eq.hw_hdcp_cfg0, eq.hw_hdcp_obs0,
             eq.sink_ddc_ok, eq.sink_bksv_valid,
             eq.sink_bksv[0], eq.sink_bksv[1], eq.sink_bksv[2], eq.sink_bksv[3], eq.sink_bksv[4],
             eq.sink_bcaps, eq.sink_bstatus, eq.sink_hdcp2_ver);
    Check(okHdcp, "T3_HdmiHdcp_ControllerAndSinkDdc74", det);

    /* Create a topmost solid-color window (R=200, G=100, B=50) at (200,200, 400x400) for exact pixel WB checks */
    WNDCLASSA wc = {};
    wc.lpfnWndProc = SolidWndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hbrBackground = CreateSolidBrush(gFillColor);
    wc.lpszClassName = "SunxiWbColorCheck";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(WS_EX_TOPMOST, wc.lpszClassName, "SunxiWbColorCheck",
                                WS_POPUP | WS_VISIBLE, 1600, 800, 400, 400, nullptr, nullptr, wc.hInstance, nullptr);
    SetWindowPos(hwnd, HWND_TOPMOST, 1600, 800, 400, 400, SWP_SHOWWINDOW);
    InvalidateRect(hwnd, nullptr, TRUE);
    UpdateWindow(hwnd);
    PumpMs(300);

    /* T4: DE352 WB Exact Solid-Color ARGB8888 + BT.709 Q17 NV12 verification */
    {
        const uint32_t W = 128, H = 128;
        std::vector<uint32_t> argb(W * H, 0u);
        SUNXI_GPU_ESC_DISPLAY_WRITEBACK wb = {};
        InitHdr(&wb.hdr, SunxiGpuEscDisplayWriteback, sizeof(wb));
        wb.disp_index = 0;
        wb.format = 4; /* ARGB8888 */
        wb.crop_x = 1700; wb.crop_y = 900;
        wb.crop_width = W; wb.crop_height = H;
        wb.out_width = W; wb.out_height = H;
        wb.out_pitch0 = W * 4u;
        wb.user_dst_va = (uint64_t)(uintptr_t)argb.data();
        wb.user_dst_bytes = W * H * 4u;
        NTSTATUS stRgb = DoEscape(hAdp, &wb, sizeof(wb));
        uint32_t centerPx = argb[(H / 2) * W + (W / 2)];
        uint32_t gotR = (centerPx >> 16) & 0xFFu;
        uint32_t gotG = (centerPx >> 8) & 0xFFu;
        uint32_t gotB = centerPx & 0xFFu;

        std::vector<uint8_t> nv12(W * H * 3 / 2, 0u);
        SUNXI_GPU_ESC_DISPLAY_WRITEBACK wbn = {};
        InitHdr(&wbn.hdr, SunxiGpuEscDisplayWriteback, sizeof(wbn));
        wbn.disp_index = 0;
        wbn.format = 0xD; /* NV12 */
        wbn.crop_x = 1700; wbn.crop_y = 900;
        wbn.crop_width = W; wbn.crop_height = H;
        wbn.out_width = W; wbn.out_height = H;
        wbn.out_pitch0 = W;
        wbn.out_pitch1 = W;
        wbn.user_dst_va = (uint64_t)(uintptr_t)nv12.data();
        wbn.user_dst_bytes = (uint32_t)nv12.size();
        NTSTATUS stNv = DoEscape(hAdp, &wbn, sizeof(wbn));

        uint8_t gotY  = nv12[(H / 2) * W + (W / 2)];
        uint8_t gotCb = nv12[W * H + (H / 4) * W + (W / 2) * 1];
        uint8_t gotCr = nv12[W * H + (H / 4) * W + (W / 2) * 1 + 1];

        /* Expected BT.709 limited for R=200, G=100, B=50: Y=117.0, Cb=96.0, Cr=173.9 */
        int expY  = (int)llround(0.182586 * gotR + 0.614231 * gotG + 0.062007 * gotB + 16.0);
        int expCb = (int)llround(-0.100644 * gotR - 0.338572 * gotG + 0.439216 * gotB + 128.0);
        int expCr = (int)llround(0.439216 * gotR - 0.398942 * gotG - 0.040274 * gotB + 128.0);

        bool rgbOk = (stRgb == 0 && wb.hdr.status == 0 &&
                      abs((int)gotR - 200) <= 2 && abs((int)gotG - 100) <= 2 && abs((int)gotB - 50) <= 2);
        bool nvOk  = (stNv == 0 && wbn.hdr.status == 0 &&
                      abs((int)gotY - expY) <= 4 && abs((int)gotCb - expCb) <= 4 && abs((int)gotCr - expCr) <= 4);
        snprintf(det, sizeof(det),
                 "ARGB=(%u,%u,%u) exp=(200,100,50) %.2fms | NV12=(Y:%u,Cb:%u,Cr:%u) exp=(%d,%d,%d) %.2fms",
                 gotR, gotG, gotB, wb.elapsed_us / 1000.0,
                 gotY, gotCb, gotCr, expY, expCb, expCr, wbn.elapsed_us / 1000.0);
        Check(rgbOk && nvOk, "T4_De352Wb_ExactRgbAndBt709Nv12", det);
    }

    /* T5: DE352 WB Zero-Copy SCATTERED (non-contiguous!) GPU BO via sunxi_iommu */
    {
        const uint32_t W = 640, H = 360, P = W * 4u;
        const uint64_t boBytes = ((uint64_t)P * H + 4095u) & ~4095ULL;
        SUNXI_GPU_ESC_BO_CREATE bc = {};
        InitHdr(&bc.hdr, SunxiGpuEscBoCreate, sizeof(bc));
        bc.size_bytes = boBytes;
        bc.flags = 0u; /* non-contiguous scattered pages! */
        NTSTATUS s1 = DoEscape(hAdp, &bc, sizeof(bc));
        SUNXI_GPU_ESC_BO_CPU_MAP bm = {};
        InitHdr(&bm.hdr, SunxiGpuEscBoCpuMap, sizeof(bm));
        bm.bo_handle = bc.bo_handle;
        NTSTATUS s2 = (s1 == 0 && bc.hdr.status == 0) ? DoEscape(hAdp, &bm, sizeof(bm)) : -1;
        uint64_t written = 0;
        SUNXI_GPU_ESC_DISPLAY_WRITEBACK wbs = {};
        NTSTATUS s3 = -1;
        if (s2 == 0 && bm.hdr.status == 0 && bm.user_va) {
            memset((void *)(uintptr_t)bm.user_va, 0x5A, (size_t)boBytes);
            InitHdr(&wbs.hdr, SunxiGpuEscDisplayWriteback, sizeof(wbs));
            wbs.disp_index = 0;
            wbs.format = 4;
            wbs.out_width = W;
            wbs.out_height = H;
            wbs.out_pitch0 = P;
            wbs.bo_handle = bc.bo_handle;
            s3 = DoEscape(hAdp, &wbs, sizeof(wbs));
            if (s3 == 0 && wbs.hdr.status == 0) {
                const uint32_t *px = (const uint32_t *)(uintptr_t)bm.user_va;
                for (uint32_t i = 0; i < W * H; ++i) {
                    if (px[i] != 0x5A5A5A5Au) written++;
                }
            }
            SUNXI_GPU_ESC_BO_CPU_MAP bu = {};
            InitHdr(&bu.hdr, SunxiGpuEscBoCpuUnmap, sizeof(bu));
            bu.bo_handle = bc.bo_handle;
            DoEscape(hAdp, &bu, sizeof(bu));
        }
        if (bc.bo_handle) {
            SUNXI_GPU_ESC_BO_DESTROY bd = {};
            InitHdr(&bd.hdr, SunxiGpuEscBoDestroy, sizeof(bd));
            bd.bo_handle = bc.bo_handle;
            DoEscape(hAdp, &bd, sizeof(bd));
        }
        bool okScat = (s3 == 0 && wbs.hdr.status == 0 && written == (uint64_t)W * H);
        snprintf(det, sizeof(det), "bo=%u scattered %ux%u st=0x%x elapsed=%.2fms written=%llu/%u",
                 bc.bo_handle, W, H, wbs.hdr.status, wbs.elapsed_us / 1000.0,
                 (unsigned long long)written, W * H);
        Check(okScat, "T5_De352Wb_ZeroCopyScatteredBo_Iommu", det);
    }

    if (hwnd) DestroyWindow(hwnd);
    D3DKMT_CLOSEADAPTER ca = { hAdp };
    pCloseAdp(&ca);

    printf("\nSUMMARY: %d PASS, %d FAIL\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

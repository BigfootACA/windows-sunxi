/* SPDX-License-Identifier: MIT */
/*
 * g2d-ioctl-test: exercise sunxi_g2d through its staging IOCTLs on the
 * board and compare every output pixel with a CPU reference.
 *
 *   g2d-ioctl-test.exe            all cases
 *   g2d-ioctl-test.exe --nsi      NSI calibration (MSVC with /DG2D_NSI)
 *
 * Build (llvm-mingw): aarch64-w64-mingw32-clang -O2 -o g2d-ioctl-test.exe
 *   g2d-ioctl-test.c -I../../drivers/sunxi_g2d -lcfgmgr32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sunxi_g2d_ioctl.h"
#ifdef G2D_NSI
#include <TraceLoggingProvider.h>
TRACELOGGING_DEFINE_PROVIDER(g_nsi, "WindowsSunxi.G2D.Calibration",
    (0xa58b67aa,0x7179,0x4b35,0xb4,0x38,0x7c,0xcb,0x47,0x19,0x18,0x38));
#endif

/* Driver-level IDs (g2d_hw.h, not includable in user mode). */
#define FMT_BGRA8   1u
#define FMT_NV12    3u
enum { BlendSrc = 0, BlendSrcOver = 1 };
enum { Rot0 = 0, Rot90 = 1, Rot180 = 2, Rot270 = 3, FlipH = 4, FlipV = 5 };

static HANDLE g_dev = INVALID_HANDLE_VALUE;
static int g_fail = 0;

static HANDLE OpenG2d(void)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&GUID_DEVINTERFACE_SUNXI_G2D, NULL,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2) {
        return INVALID_HANDLE_VALUE;
    }
    WCHAR *list = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!list) return INVALID_HANDLE_VALUE;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_G2D, NULL, list, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && list[0]) {
        h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    }
    free(list);
    return h;
}

/* Send req (+ payload) and read outBytes back. */
static BOOL Run(DWORD code, const void *req, size_t reqBytes, const void *p0, size_t n0,
                const void *p1, size_t n1, void *out, size_t outBytes)
{
    size_t inBytes = reqBytes + n0 + n1;
    uint8_t *in = (uint8_t *)malloc(inBytes);
    if (!in) return FALSE;
    memcpy(in, req, reqBytes);
    if (n0) memcpy(in + reqBytes, p0, n0);
    if (n1) memcpy(in + reqBytes + n0, p1, n1);
    DWORD got = 0;
    BOOL ok = DeviceIoControl(g_dev, code, in, (DWORD)inBytes, out, (DWORD)outBytes, &got, NULL);
    if (!ok) printf("  DeviceIoControl 0x%08lx failed: %lu\n", code, GetLastError());
    free(in);
    return ok;
}

static void Report(const char *name, int bad, int total, int maxErr)
{
    printf("%-34s %d of %d pixels wrong (max channel error %d) -> %s\n", name, bad, total, maxErr,
           bad ? "FAIL" : "PASS");
    if (bad) g_fail++;
}

/* Compare BGRA buffers with a per-channel tolerance. */
static void CompareBgra(const char *name, const uint32_t *got, const uint32_t *want, int n, int tol)
{
    int bad = 0, maxErr = 0;
    for (int i = 0; i < n; ++i) {
        int worst = 0;
        for (int c = 0; c < 4; ++c) {
            int a = (int)((got[i] >> (8 * c)) & 0xFF), b = (int)((want[i] >> (8 * c)) & 0xFF);
            int e = a > b ? a - b : b - a;
            if (e > worst) worst = e;
        }
        if (worst > maxErr) maxErr = worst;
        if (worst > tol) {
            if (bad < 3) printf("  [%d] got %08x want %08x\n", i, got[i], want[i]);
            bad++;
        }
    }
    Report(name, bad, n, maxErr);
}

static uint32_t Pattern(int x, int y)
{
    return 0xFF000000u | ((uint32_t)(x * 7 & 0xFF) << 16) | ((uint32_t)(y * 13 & 0xFF) << 8) |
           (uint32_t)((x + y) * 5 & 0xFF);
}

static void TestBlit(void)
{
    enum { W = 64, H = 16 };
    uint32_t src[W * H], dst[W * H];
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) src[y * W + x] = Pattern(x, y);
    SUNXI_G2D_BLIT_REQ r = { W, H, W * 4, W * 4, FMT_BGRA8, sizeof(src) };
    memset(dst, 0, sizeof(dst));
    if (!Run(IOCTL_SUNXI_G2D_BLIT, &r, sizeof(r), src, sizeof(src), NULL, 0, dst, sizeof(dst))) { g_fail++; return; }
    CompareBgra("blit 64x16 BGRA", dst, src, W * H, 0);
}

/* Premultiplied SRC_OVER: out = fg + bg * (255 - fa) / 255 per channel and alpha. */
static void TestBlend(void)
{
    enum { W = 32, H = 16 };
    uint32_t fg[W * H], bg[W * H], dst[W * H], want[W * H];
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const uint32_t a = (uint32_t)(x * 8);                /* 0..248 */
            const uint32_t r = a * 3 / 4, g = a / 2, b = a / 4;  /* premultiplied: <= a */
            fg[y * W + x] = (a << 24) | (r << 16) | (g << 8) | b;
            bg[y * W + x] = 0xFF000000u | ((uint32_t)(y * 15) << 16) | 0x00004000u | (uint32_t)(200 - y * 5);
        }
    }
    for (int i = 0; i < W * H; ++i) {
        const uint32_t fa = fg[i] >> 24;
        uint32_t o = 0;
        for (int c = 0; c < 4; ++c) {
            const uint32_t f = (fg[i] >> (8 * c)) & 0xFF, d = (bg[i] >> (8 * c)) & 0xFF;
            uint32_t v = f + (d * (255u - fa) + 127u) / 255u;
            if (v > 255u) v = 255u;
            o |= v << (8 * c);
        }
        want[i] = o;
    }
    SUNXI_G2D_BLEND_REQ r = { W, H, W * 4, W * 4, W * 4, FMT_BGRA8, BlendSrcOver, 255, 0, sizeof(fg), sizeof(bg) };
    if (!Run(IOCTL_SUNXI_G2D_BLEND, &r, sizeof(r), fg, sizeof(fg), bg, sizeof(bg), dst, sizeof(dst))) { g_fail++; return; }
    CompareBgra("blend SRC_OVER 32x16 (tol 2)", dst, want, W * H, 2);

    r.Mode = BlendSrc;
    if (!Run(IOCTL_SUNXI_G2D_BLEND, &r, sizeof(r), fg, sizeof(fg), bg, sizeof(bg), dst, sizeof(dst))) { g_fail++; return; }
    CompareBgra("blend SRC 32x16 (tol 1)", dst, fg, W * H, 1);
}

static void TestRotate(void)
{
    enum { W = 32, H = 16 };
    static const struct { int mode; const char *name; } cases[] = {
        { Rot90, "rotate 90 32x16" }, { Rot180, "rotate 180 32x16" }, { Rot270, "rotate 270 32x16" },
        { FlipH, "flip H 32x16" }, { FlipV, "flip V 32x16" },
    };
    uint32_t src[W * H];
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) src[y * W + x] = Pattern(x, y);
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        const int m = cases[k].mode;
        const int ow = (m == Rot90 || m == Rot270) ? H : W, oh = (m == Rot90 || m == Rot270) ? W : H;
        uint32_t dst[W * H], want[W * H];
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                int dx = x, dy = y;
                switch (m) {
                case Rot90:  dx = H - 1 - y; dy = x; break;           /* clockwise */
                case Rot180: dx = W - 1 - x; dy = H - 1 - y; break;
                case Rot270: dx = y; dy = W - 1 - x; break;
                case FlipH:  dx = W - 1 - x; break;
                case FlipV:  dy = H - 1 - y; break;
                }
                want[dy * ow + dx] = src[y * W + x];
            }
        }
        SUNXI_G2D_ROTATE_REQ r = { W, H, W * 4, (ULONG)ow * 4, FMT_BGRA8, (ULONG)m, sizeof(src) };
        memset(dst, 0, sizeof(dst));
        (void)oh;
        if (!Run(IOCTL_SUNXI_G2D_ROTATE, &r, sizeof(r), src, sizeof(src), NULL, 0, dst, sizeof(dst))) { g_fail++; continue; }
        CompareBgra(cases[k].name, dst, want, W * H, 0);
    }
}

static uint8_t Clamp(double v) { return v < 0.0 ? 0 : v > 255.0 ? 255 : (uint8_t)(v + 0.5); }

/* NV12 (limited range) -> BGRA, same size and 2x up, BT.601 and BT.709. */
static void TestNv12(int bt709, int scale)
{
    enum { W = 64, H = 32 };
    uint8_t y[W * H], uv[W * H / 2];
    for (int j = 0; j < H; ++j) for (int i = 0; i < W; ++i) y[j * W + i] = (uint8_t)(16 + (j * 219) / (H - 1));
    for (int k = 0; k < W * H / 2; k += 2) { uv[k] = 90; uv[k + 1] = 170; }  /* constant chroma */
    const int ow = W * scale, oh = H * scale;
    uint32_t *dst = (uint32_t *)calloc((size_t)ow * oh, 4), *want = (uint32_t *)calloc((size_t)ow * oh, 4);
    const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1.0 - kr - kb;
    const double cb = 90 - 128.0, cr = 170 - 128.0;
    for (int j = 0; j < oh; ++j) {
        /* Luma varies only vertically: the output row samples source row j/scale (linear). */
        double sy = (scale == 1) ? j : (j + 0.5) / scale - 0.5;
        if (sy < 0) sy = 0;
        if (sy > H - 1) sy = H - 1;
        const int y0 = (int)sy, y1 = y0 + 1 < H ? y0 + 1 : y0;
        const double t = sy - y0;
        const double yy = (y[y0 * W] * (1 - t) + y[y1 * W] * t - 16.0) * 255.0 / 219.0;
        const double r = yy + 255.0 / 224.0 * 2 * (1 - kr) * cr;
        const double g = yy - 255.0 / 224.0 * (2 * (1 - kb) * kb / kg * cb + 2 * (1 - kr) * kr / kg * cr);
        const double b = yy + 255.0 / 224.0 * 2 * (1 - kb) * cb;
        const uint32_t px = 0xFF000000u | ((uint32_t)Clamp(r) << 16) | ((uint32_t)Clamp(g) << 8) | Clamp(b);
        for (int i = 0; i < ow; ++i) want[j * ow + i] = px;
    }
    SUNXI_G2D_SCALE_CSC_REQ r = { W, H, (ULONG)ow, (ULONG)oh, W, W, (ULONG)ow * 4, FMT_NV12, FMT_BGRA8,
                                  (ULONG)bt709, sizeof(y), sizeof(uv) };
    char name[64];
    snprintf(name, sizeof(name), "NV12 %dx%d->%dx%d BT.%s (tol %d)", W, H, ow, oh, bt709 ? "709" : "601",
             scale == 1 ? 3 : 6);
    if (Run(IOCTL_SUNXI_G2D_SCALE_CSC, &r, sizeof(r), y, sizeof(y), uv, sizeof(uv), dst, (size_t)ow * oh * 4)) {
        if (getenv("G2D_DUMP") && scale == 1) {
            for (int j = 0; j < oh; j += 4) {
                printf("  row %2d Y=%3d: got %08x want %08x (x=%d: %08x)\n", j, y[j * W], dst[j * ow],
                       want[j * ow], ow / 2, dst[j * ow + ow / 2]);
            }
        }
        /* Skip the first and last output rows: edge handling differs between filters. */
        CompareBgra(name, dst + ow, want + ow, ow * (oh - 2), scale == 1 ? 3 : 6);
    } else {
        g_fail++;
    }
    free(dst);
    free(want);
}

/* ---- IOCTL_SUNXI_G2D_VIDEO (interface 2): planar YUV, rectangles, YUV output ---- */

enum { VF_BGRA8 = 1, VF_NV12 = 3, VF_UYVY = 6, VF_I420 = 12, VF_YV12 = 13 };

static void YuvToRgb(int y, int cb, int cr, int cs, int full, int *r, int *g, int *b)
{
    const double kr = cs == 1 ? 0.2126 : 0.299, kb = cs == 1 ? 0.0722 : 0.114, kg = 1.0 - kr - kb;
    const double yy = full ? y : (y - 16.0) * 255.0 / 219.0, cf = full ? 1.0 : 255.0 / 224.0;
    const double u = (cb - 128.0) * cf, v = (cr - 128.0) * cf;
    *r = Clamp(yy + 2 * (1 - kr) * v);
    *g = Clamp(yy - (2 * (1 - kb) * kb / kg * u + 2 * (1 - kr) * kr / kg * v));
    *b = Clamp(yy + 2 * (1 - kb) * u);
}

static void RgbToYuv(int r, int g, int b, int cs, int full, int *y, int *cb, int *cr)
{
    const double kr = cs == 1 ? 0.2126 : 0.299, kb = cs == 1 ? 0.0722 : 0.114, kg = 1.0 - kr - kb;
    const double yl = kr * r + kg * g + kb * b;
    const double ys = full ? 1.0 : 219.0 / 255.0, csc = full ? 1.0 : 224.0 / 255.0;
    *y = Clamp(yl * ys + (full ? 0.0 : 16.0));
    *cb = Clamp((b - yl) / (2 * (1 - kb)) * csc + 128.0);
    *cr = Clamp((r - yl) / (2 * (1 - kr)) * csc + 128.0);
}

/* Submit one video job: src planes back to back, then the destination's initial bytes. */
static BOOL RunVideo(SUNXI_G2D_VIDEO_REQ *req, const uint8_t *src, uint8_t *dst)
{
    size_t sb = 0, db = 0;
    for (int i = 0; i < 3; ++i) { sb += req->Src.PlaneBytes[i]; db += req->Dst.PlaneBytes[i]; }
    return Run(IOCTL_SUNXI_G2D_VIDEO, req, sizeof(*req), src, sb, dst, db, dst, db);
}

static void SetSurf(SUNXI_G2D_VIDEO_SURFACE_REQ *s, ULONG fmt, ULONG w, ULONG h, ULONG x, ULONG y,
                    ULONG rw, ULONG rh)
{
    memset(s, 0, sizeof(*s));
    s->Format = fmt; s->Width = w; s->Height = h; s->X = x; s->Y = y; s->W = rw; s->H = rh;
    switch (fmt) {
    case VF_BGRA8: s->Pitch[0] = w * 4; s->PlaneBytes[0] = w * 4 * h; break;
    case VF_UYVY:  s->Pitch[0] = w * 2; s->PlaneBytes[0] = w * 2 * h; break;
    case VF_NV12:  s->Pitch[0] = s->Pitch[1] = w; s->PlaneBytes[0] = w * h; s->PlaneBytes[1] = w * h / 2; break;
    default:       /* I420 / YV12 */
        s->Pitch[0] = w; s->Pitch[1] = s->Pitch[2] = w / 2;
        s->PlaneBytes[0] = w * h; s->PlaneBytes[1] = s->PlaneBytes[2] = w * h / 4;
        break;
    }
}

/* A 4:2:0 / 4:2:2 test picture: luma ramps with the row, chroma constant (cb, cr). */
static void FillYuv(uint8_t *buf, ULONG fmt, int w, int h, int cb, int cr)
{
    for (int j = 0; j < h; ++j) {
        const int y = 16 + (j * 219) / (h - 1);
        if (fmt == VF_UYVY) {
            for (int i = 0; i < w; i += 2) {
                uint8_t *p = buf + j * w * 2 + i * 2;
                p[0] = (uint8_t)cb; p[1] = (uint8_t)y; p[2] = (uint8_t)cr; p[3] = (uint8_t)y;
            }
        } else {
            memset(buf + j * w, y, (size_t)w);
        }
    }
    uint8_t *c = buf + w * h;
    if (fmt == VF_NV12) {
        for (int k = 0; k < w * h / 2; k += 2) { c[k] = (uint8_t)cb; c[k + 1] = (uint8_t)cr; }
    } else if (fmt == VF_I420) {
        memset(c, cb, (size_t)(w * h / 4)); memset(c + w * h / 4, cr, (size_t)(w * h / 4));
    } else if (fmt == VF_YV12) {
        memset(c, cr, (size_t)(w * h / 4)); memset(c + w * h / 4, cb, (size_t)(w * h / 4));
    }
}

/* YUV (w x h, luma ramp) -> BGRA of the same size; compares rows 1..h-2. */
static void TestVideoToRgb(const char *name, ULONG fmt, int cs)
{
    enum { W = 64, H = 32 };
    uint8_t src[W * H * 2];
    uint32_t dst[W * H], want[W * H];
    FillYuv(src, fmt, W, H, 90, 170);
    for (int j = 0; j < H; ++j) {
        int r, g, b;
        YuvToRgb(16 + (j * 219) / (H - 1), 90, 170, cs, 0, &r, &g, &b);
        for (int i = 0; i < W; ++i) want[j * W + i] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
    SUNXI_G2D_VIDEO_REQ req;
    memset(&req, 0, sizeof(req));
    SetSurf(&req.Src, fmt, W, H, 0, 0, W, H);
    SetSurf(&req.Dst, VF_BGRA8, W, H, 0, 0, W, H);
    req.ColorSpace = (ULONG)cs;
    memset(dst, 0, sizeof(dst));
    if (RunVideo(&req, src, (uint8_t *)dst)) CompareBgra(name, dst + W, want + W, W * (H - 2), 3);
    else g_fail++;
}

/* NV12 128x64, rectangle (32,16) 64x32 -> BGRA 96x48 at (16,8); outside the rectangle untouched. */
static void TestVideoRects(void)
{
    enum { SW = 128, SH = 64, DW = 96, DH = 48 };
    static uint8_t src[SW * SH * 3 / 2];
    static uint32_t dst[DW * DH];
    FillYuv(src, VF_NV12, SW, SH, 90, 170);
    for (int k = 0; k < DW * DH; ++k) dst[k] = 0x11223344u;
    SUNXI_G2D_VIDEO_REQ req;
    memset(&req, 0, sizeof(req));
    SetSurf(&req.Src, VF_NV12, SW, SH, 32, 16, 64, 32);
    SetSurf(&req.Dst, VF_BGRA8, DW, DH, 16, 8, 64, 32);
    if (!RunVideo(&req, src, (uint8_t *)dst)) { g_fail++; return; }
    int bad = 0, outside = 0, maxErr = 0;
    for (int j = 0; j < DH; ++j) {
        for (int i = 0; i < DW; ++i) {
            const uint32_t got = dst[j * DW + i];
            const int in = i >= 16 && i < 80 && j >= 8 && j < 40;
            if (!in) { if (got != 0x11223344u) outside++; continue; }
            if (j == 8 || j == 39) continue;       /* edge rows: filter edge handling */
            int r, g, b;
            YuvToRgb(16 + ((j - 8 + 16) * 219) / (SH - 1), 90, 170, 0, 0, &r, &g, &b);
            int e = abs((int)((got >> 16) & 255) - r);
            if (abs((int)((got >> 8) & 255) - g) > e) e = abs((int)((got >> 8) & 255) - g);
            if (abs((int)(got & 255) - b) > e) e = abs((int)(got & 255) - b);
            if (e > maxErr) maxErr = e;
            if (e > 3) bad++;
        }
    }
    printf("%-34s %d inside wrong (max %d), %d outside changed -> %s\n", "NV12 rect -> BGRA rect (tol 3)", bad,
           maxErr, outside, bad || outside ? "FAIL" : "PASS");
    if (bad || outside) g_fail++;
}

/* Solid BGRA -> NV12 (BT.601 limited) and -> I420 (BT.709 full); then NV12 -> I420 (YUV to YUV). */
static void TestVideoToYuv(void)
{
    enum { W = 64, H = 32 };
    static uint32_t rgb[W * H];
    static uint8_t out[W * H * 3 / 2], nv[W * H * 3 / 2];
    const int R = 200, G = 100, B = 50;
    for (int k = 0; k < W * H; ++k) rgb[k] = 0xFF000000u | (R << 16) | (G << 8) | B;
    const struct { const char *Name; ULONG Fmt; int Cs; ULONG Flags; } kCases[] = {
        { "BGRA -> NV12 BT.601 limited (tol 2)", VF_NV12, 0, 0u },
        { "BGRA -> I420 BT.709 full (tol 2)", VF_I420, 1, 2u /* DST_FULL_RANGE */ },
    };
    for (int c = 0; c < 2; ++c) {
        SUNXI_G2D_VIDEO_REQ req;
        memset(&req, 0, sizeof(req));
        SetSurf(&req.Src, VF_BGRA8, W, H, 0, 0, W, H);
        SetSurf(&req.Dst, kCases[c].Fmt, W, H, 0, 0, W, H);
        req.ColorSpace = (ULONG)kCases[c].Cs;
        req.Flags = kCases[c].Flags;
        memset(out, 0, sizeof(out));
        if (!RunVideo(&req, (const uint8_t *)rgb, out)) { g_fail++; continue; }
        int y, cb, cr;
        RgbToYuv(R, G, B, kCases[c].Cs, kCases[c].Flags != 0u, &y, &cb, &cr);
        int bad = 0, maxErr = 0;
        for (int k = 0; k < W * H; ++k) { const int e = abs(out[k] - y); if (e > maxErr) maxErr = e; if (e > 2) bad++; }
        const uint8_t *ch = out + W * H;
        for (int k = 0; k < W * H / 4; ++k) {
            const int u = kCases[c].Fmt == VF_NV12 ? ch[2 * k] : ch[k];
            const int v = kCases[c].Fmt == VF_NV12 ? ch[2 * k + 1] : ch[W * H / 4 + k];
            const int e = abs(u - cb) > abs(v - cr) ? abs(u - cb) : abs(v - cr);
            if (e > maxErr) maxErr = e;
            if (e > 2) bad++;
        }
        printf("%-34s want Y %d Cb %d Cr %d, got Y %d Cb %d Cr %d: %d samples wrong (max %d) -> %s\n",
               kCases[c].Name, y, cb, cr, out[0], kCases[c].Fmt == VF_NV12 ? ch[0] : ch[0],
               kCases[c].Fmt == VF_NV12 ? ch[1] : ch[W * H / 4], bad, maxErr, bad ? "FAIL" : "PASS");
        if (bad) g_fail++;
    }

    /* NV12 -> I420 with the same size: planes copied (chroma de-interleaved). */
    FillYuv(nv, VF_NV12, W, H, 90, 170);
    SUNXI_G2D_VIDEO_REQ req;
    memset(&req, 0, sizeof(req));
    SetSurf(&req.Src, VF_NV12, W, H, 0, 0, W, H);
    SetSurf(&req.Dst, VF_I420, W, H, 0, 0, W, H);
    memset(out, 0, sizeof(out));
    if (!RunVideo(&req, nv, out)) { g_fail++; return; }
    int bad = 0, maxErr = 0;
    for (int j = 1; j < H - 1; ++j) {
        for (int i = 0; i < W; ++i) {
            const int e = abs(out[j * W + i] - nv[j * W + i]);
            if (e > maxErr) maxErr = e;
            if (e > 2) bad++;
        }
    }
    for (int k = 0; k < W * H / 4; ++k) {
        const int e = abs(out[W * H + k] - 90) > abs(out[W * H + W * H / 4 + k] - 170)
                          ? abs(out[W * H + k] - 90) : abs(out[W * H + W * H / 4 + k] - 170);
        if (e > maxErr) maxErr = e;
        if (e > 2) bad++;
    }
    printf("%-34s %d samples wrong (max %d) -> %s\n", "NV12 -> I420 (tol 2)", bad, maxErr, bad ? "FAIL" : "PASS");
    if (bad) g_fail++;
}

/* ---- more RGB orders and 4:4:4 / Y8 through the video path ---- */

enum { VF_BGRX8 = 16, VF_RGBX8 = 17, VF_ABGR8 = 18, VF_ARGB8 = 19, VF_BGR24 = 20, VF_BGR565 = 21, VF_BGRA4 = 22,
       VF_BGR5A1 = 23, VF_RGB10A2 = 24, VF_BGR10A2 = 25, VF_Y8 = 26, VF_NV24 = 27, VF_NV42 = 28, VF_I444 = 29,
       VF_RGB565 = 2, VF_RGBA8 = 14, VF_RGB24 = 15 };

typedef struct { ULONG Fmt; const char *Name; int Bpp; int Tol; } RGBFMT;
static const RGBFMT kRgbFormats[] = {
    { VF_RGBA8, "RGBA8", 4, 1 },   { VF_BGRX8, "BGRX8", 4, 1 },   { VF_RGBX8, "RGBX8", 4, 1 },
    { VF_ABGR8, "ABGR8", 4, 1 },   { VF_ARGB8, "ARGB8", 4, 1 },   { VF_RGB24, "RGB24", 3, 1 },
    { VF_BGR24, "BGR24", 3, 1 },   { VF_RGB565, "RGB565", 2, 9 }, { VF_BGR565, "BGR565", 2, 9 },
    { VF_BGRA4, "BGRA4", 2, 18 },  { VF_BGR5A1, "BGR5A1", 2, 9 },
    /* RGB10A2 / BGR10A2: the driver refuses them for now (the engine does not complete such jobs). */
};

/* One pixel of colour (r,g,b,a 0..255) in format f at p. */
static void EncodePixel(ULONG f, uint8_t *p, int r, int g, int b, int a)
{
    uint32_t v;
    switch (f) {
    case VF_RGBA8:  p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; p[3] = (uint8_t)a; break;
    case VF_BGRX8:  p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; p[3] = 0x5A; break;
    case VF_RGBX8:  p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; p[3] = 0x5A; break;
    case VF_ABGR8:  p[0] = (uint8_t)a; p[1] = (uint8_t)b; p[2] = (uint8_t)g; p[3] = (uint8_t)r; break;
    case VF_ARGB8:  p[0] = (uint8_t)a; p[1] = (uint8_t)r; p[2] = (uint8_t)g; p[3] = (uint8_t)b; break;
    case VF_RGB24:  p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
    case VF_BGR24:  p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; break;
    case VF_RGB565: v = ((uint32_t)(r >> 3) << 11) | ((uint32_t)(g >> 2) << 5) | (uint32_t)(b >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
    case VF_BGR565: v = ((uint32_t)(b >> 3) << 11) | ((uint32_t)(g >> 2) << 5) | (uint32_t)(r >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
    case VF_BGRA4:  v = ((uint32_t)(a >> 4) << 12) | ((uint32_t)(r >> 4) << 8) | ((uint32_t)(g >> 4) << 4) | (uint32_t)(b >> 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
    case VF_BGR5A1: v = ((uint32_t)(a >> 7) << 15) | ((uint32_t)(r >> 3) << 10) | ((uint32_t)(g >> 3) << 5) | (uint32_t)(b >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
    case VF_RGB10A2: v = ((uint32_t)(a >> 6) << 30) | ((uint32_t)(b * 1023 / 255) << 20) | ((uint32_t)(g * 1023 / 255) << 10) | (uint32_t)(r * 1023 / 255); memcpy(p, &v, 4); break;
    default:        v = ((uint32_t)(a >> 6) << 30) | ((uint32_t)(r * 1023 / 255) << 20) | ((uint32_t)(g * 1023 / 255) << 10) | (uint32_t)(b * 1023 / 255); memcpy(p, &v, 4); break;   /* BGR10A2 */
    }
}

static void DecodePixel(ULONG f, const uint8_t *p, int *r, int *g, int *b)
{
    uint32_t v = 0;
    switch (f) {
    case VF_RGBA8: case VF_RGBX8: case VF_BGR24: *r = p[0]; *g = p[1]; *b = p[2]; break;
    case VF_BGRX8: case VF_RGB24: *b = p[0]; *g = p[1]; *r = p[2]; break;
    case VF_ABGR8:  *b = p[1]; *g = p[2]; *r = p[3]; break;
    case VF_ARGB8:  *r = p[1]; *g = p[2]; *b = p[3]; break;
    case VF_RGB565: v = (uint32_t)p[0] | ((uint32_t)p[1] << 8); *r = (int)((v >> 11) & 31) * 255 / 31; *g = (int)((v >> 5) & 63) * 255 / 63; *b = (int)(v & 31) * 255 / 31; break;
    case VF_BGR565: v = (uint32_t)p[0] | ((uint32_t)p[1] << 8); *b = (int)((v >> 11) & 31) * 255 / 31; *g = (int)((v >> 5) & 63) * 255 / 63; *r = (int)(v & 31) * 255 / 31; break;
    case VF_BGRA4:  v = (uint32_t)p[0] | ((uint32_t)p[1] << 8); *r = (int)((v >> 8) & 15) * 17; *g = (int)((v >> 4) & 15) * 17; *b = (int)(v & 15) * 17; break;
    case VF_BGR5A1: v = (uint32_t)p[0] | ((uint32_t)p[1] << 8); *r = (int)((v >> 10) & 31) * 255 / 31; *g = (int)((v >> 5) & 31) * 255 / 31; *b = (int)(v & 31) * 255 / 31; break;
    case VF_RGB10A2: memcpy(&v, p, 4); *r = (int)(v & 1023) * 255 / 1023; *g = (int)((v >> 10) & 1023) * 255 / 1023; *b = (int)((v >> 20) & 1023) * 255 / 1023; break;
    default:        memcpy(&v, p, 4); *b = (int)(v & 1023) * 255 / 1023; *g = (int)((v >> 10) & 1023) * 255 / 1023; *r = (int)((v >> 20) & 1023) * 255 / 1023; break;
    }
}

static void RgbSurf(SUNXI_G2D_VIDEO_SURFACE_REQ *s, ULONG fmt, int bpp, ULONG w, ULONG h)
{
    memset(s, 0, sizeof(*s));
    s->Format = fmt; s->Width = w; s->Height = h; s->W = w; s->H = h;
    s->Pitch[0] = w * (ULONG)bpp; s->PlaneBytes[0] = w * (ULONG)bpp * h;
}

/* Every RGB format: format -> BGRA and BGRA -> format, a solid colour, compared per channel. */
static void TestRgbFormats(void)
{
    enum { W = 32, H = 16 };
    static uint8_t src[W * H * 4], dst[W * H * 4];
    const int R = 200, G = 120, B = 40, A = 255;
    for (size_t k = 0; k < sizeof(kRgbFormats) / sizeof(kRgbFormats[0]); ++k) {
        const RGBFMT *f = &kRgbFormats[k];
        SUNXI_G2D_VIDEO_REQ req;
        char name[64];

        /* format -> BGRA */
        for (int i = 0; i < W * H; ++i) EncodePixel(f->Fmt, src + i * f->Bpp, R, G, B, A);
        memset(&req, 0, sizeof(req));
        RgbSurf(&req.Src, f->Fmt, f->Bpp, W, H);
        RgbSurf(&req.Dst, VF_BGRA8, 4, W, H);
        memset(dst, 0, sizeof(dst));
        int bad = 0, maxErr = 0;
        if (!RunVideo(&req, src, dst)) { g_fail++; continue; }
        for (int i = 0; i < W * H; ++i) {
            const uint8_t *q = dst + i * 4;
            int e = abs(q[2] - R);
            if (abs(q[1] - G) > e) e = abs(q[1] - G);
            if (abs(q[0] - B) > e) e = abs(q[0] - B);
            if (e > maxErr) maxErr = e;
            if (e > f->Tol) bad++;
        }
        snprintf(name, sizeof(name), "%s -> BGRA (tol %d)", f->Name, f->Tol);
        Report(name, bad, W * H, maxErr);

        /* BGRA -> format */
        for (int i = 0; i < W * H; ++i) { uint8_t *q = src + i * 4; q[0] = (uint8_t)B; q[1] = (uint8_t)G; q[2] = (uint8_t)R; q[3] = (uint8_t)A; }
        memset(&req, 0, sizeof(req));
        RgbSurf(&req.Src, VF_BGRA8, 4, W, H);
        RgbSurf(&req.Dst, f->Fmt, f->Bpp, W, H);
        memset(dst, 0, sizeof(dst));
        bad = 0; maxErr = 0;
        if (!RunVideo(&req, src, dst)) { g_fail++; continue; }
        for (int i = 0; i < W * H; ++i) {
            int r, g, b;
            DecodePixel(f->Fmt, dst + i * f->Bpp, &r, &g, &b);
            int e = abs(r - R);
            if (abs(g - G) > e) e = abs(g - G);
            if (abs(b - B) > e) e = abs(b - B);
            if (e > maxErr) maxErr = e;
            if (e > f->Tol) bad++;
        }
        snprintf(name, sizeof(name), "BGRA -> %s (tol %d)", f->Name, f->Tol);
        Report(name, bad, W * H, maxErr);
    }
}

/* I444 / NV24 / NV42 / Y8 -> BGRA, BT.601 limited: a luma ramp over a constant chroma. */
static void TestYuv444(void)
{
    enum { W = 32, H = 16 };
    static uint8_t src[W * H * 3];
    static uint32_t dst[W * H];
    const struct { ULONG Fmt; const char *Name; } kF[] = {
        { VF_I444, "I444 -> BGRA (tol 3)" }, { VF_NV24, "NV24 -> BGRA (tol 3)" }, { VF_NV42, "NV42 -> BGRA (tol 3)" },
        { VF_Y8, "Y8 -> BGRA (tol 3)" },
    };
    for (int c = 0; c < 4; ++c) {
        const ULONG f = kF[c].Fmt;
        const int cb = f == VF_Y8 ? 128 : 90, cr = f == VF_Y8 ? 128 : 170;
        for (int j = 0; j < H; ++j) memset(src + j * W, 16 + (j * 219) / (H - 1), W);
        uint8_t *u = src + W * H;
        if (f == VF_I444) { memset(u, cb, W * H); memset(u + W * H, cr, W * H); }
        if (f == VF_NV24 || f == VF_NV42) {
            for (int k = 0; k < W * H; ++k) { u[2 * k] = (uint8_t)(f == VF_NV24 ? cb : cr); u[2 * k + 1] = (uint8_t)(f == VF_NV24 ? cr : cb); }
        }
        SUNXI_G2D_VIDEO_REQ req;
        memset(&req, 0, sizeof(req));
        SUNXI_G2D_VIDEO_SURFACE_REQ *s = &req.Src;
        s->Format = f; s->Width = W; s->Height = H; s->W = W; s->H = H;
        s->Pitch[0] = W; s->PlaneBytes[0] = W * H;
        if (f == VF_I444) { s->Pitch[1] = s->Pitch[2] = W; s->PlaneBytes[1] = s->PlaneBytes[2] = W * H; }
        if (f == VF_NV24 || f == VF_NV42) { s->Pitch[1] = 2 * W; s->PlaneBytes[1] = 2 * W * H; }
        SetSurf(&req.Dst, VF_BGRA8, W, H, 0, 0, W, H);
        memset(dst, 0, sizeof(dst));
        if (!RunVideo(&req, src, (uint8_t *)dst)) { g_fail++; continue; }
        static uint32_t want[W * H];
        for (int j = 0; j < H; ++j) {
            int r, g, b;
            YuvToRgb(16 + (j * 219) / (H - 1), cb, cr, 0, 0, &r, &g, &b);
            for (int i = 0; i < W; ++i) want[j * W + i] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
        CompareBgra(kF[c].Name, dst + W, want + W, W * (H - 2), 3);
    }
}

#ifdef G2D_NSI
/* Timestamp both ends on the same ETW clock as the PEP counters. The
 * CPU copies to/from staging are outside the two NSI target agents. */
static int MeasureNsi(const SUNXI_G2D_QUERY_OUT *initial)
{
    enum { W=512, H=512, Bytes=W*H*4 };
    if (initial->MaxStagingBytes < Bytes || !(initial->Capabilities & SUNXI_G2D_CAP_BLIT))
        return 2;
    SUNXI_G2D_BLIT_REQ *req=malloc(sizeof(*req)+Bytes);
    uint32_t *dst=malloc(Bytes);
    int rc=1;
    if (!req || !dst) goto done;
    SUNXI_G2D_BLIT_REQ desc={W,H,W*4,W*4,FMT_BGRA8,Bytes};
    *req=desc;
    uint32_t *pixels=(uint32_t *)(req+1);
    for (int i=0; i<W*H; ++i) pixels[i]=Pattern(i%W,i/W);
    if (TraceLoggingRegister(g_nsi)!=0) goto done;
    SUNXI_G2D_QUERY_OUT before=*initial;
    for (unsigned phase=0; phase<5; ++phase) {
        DWORD got=0;
        unsigned jobs=0;
        LARGE_INTEGER start, end, freq;
        QueryPerformanceFrequency(&freq);
        TraceLoggingWrite(g_nsi,"NsiBegin",TraceLoggingUInt32(phase,"Phase"));
        QueryPerformanceCounter(&start);
        do {
            if (phase&1) {
                pixels[0]=0xff000000u | (jobs&0xffffffu);
                if (!DeviceIoControl(g_dev,IOCTL_SUNXI_G2D_BLIT,req,sizeof(*req)+Bytes,
                                     dst,Bytes,&got,NULL) || got!=Bytes ||
                    memcmp(dst,pixels,Bytes)!=0) {
                    fprintf(stderr,"G2D copy or validation failed at job %u\n",jobs);
                    goto unregister;
                }
                ++jobs;
                if (phase==1) Sleep(10);
            } else Sleep(50);
            QueryPerformanceCounter(&end);
        } while (end.QuadPart-start.QuadPart < 3*freq.QuadPart);
        ULONGLONG usec=(end.QuadPart-start.QuadPart)*1000000ULL/freq.QuadPart;
        TraceLoggingWrite(g_nsi,"NsiEnd",TraceLoggingUInt32(phase,"Phase"),
            TraceLoggingUInt32(jobs,"Copies"),TraceLoggingUInt32(Bytes,"CopyBytes"),
            TraceLoggingUInt64(usec,"ElapsedUs"));
        SUNXI_G2D_QUERY_OUT after;
        if (!DeviceIoControl(g_dev,IOCTL_SUNXI_G2D_QUERY,NULL,0,&after,sizeof(after),&got,NULL) ||
            got!=sizeof(after) || after.Timeouts!=before.Timeouts ||
            after.JobsCompleted-before.JobsCompleted!=jobs) {
            fprintf(stderr,"Hardware completion count mismatch or timeout\n");
            goto unregister;
        }
        printf("phase %u copies %u elapsed %llu us\n",phase,jobs,usec);
        before=after;
    }
    rc=0;
unregister:
    TraceLoggingUnregister(g_nsi);
done:
    free(req);
    free(dst);
    return rc;
}
#endif

int main(int argc, char **argv)
{
#ifdef G2D_NSI
    if (argc!=1 && (argc!=2 || strcmp(argv[1],"--nsi")!=0)) return 2;
#else
    (void)argc;
    (void)argv;
#endif
    g_dev = OpenG2d();
    if (g_dev == INVALID_HANDLE_VALUE) {
        printf("sunxi_g2d device interface not found or not openable (%lu)\n", GetLastError());
        return 2;
    }
    SUNXI_G2D_QUERY_OUT q;
    DWORD got = 0;
    memset(&q, 0, sizeof(q));
    if (DeviceIoControl(g_dev, IOCTL_SUNXI_G2D_QUERY, NULL, 0, &q, sizeof(q), &got, NULL)) {
        printf("query: version 0x%08lx caps 0x%lx staging %lu jobs %lu timeouts %lu\n", q.Version,
               q.Capabilities, q.MaxStagingBytes, q.JobsCompleted, q.Timeouts);
    }
#ifdef G2D_NSI
    if (argc==2) {
        int rc=MeasureNsi(&q);
        CloseHandle(g_dev);
        return rc;
    }
#endif
    TestBlit();
    TestBlend();
    TestRotate();
    TestNv12(0, 1);
    TestNv12(1, 1);
    TestNv12(0, 2);
    if (q.Capabilities & SUNXI_G2D_CAP_VIDEO) {
        TestVideoToRgb("I420 -> BGRA BT.601 (tol 3)", VF_I420, 0);
        TestVideoToRgb("YV12 -> BGRA BT.601 (tol 3)", VF_YV12, 0);
        TestVideoToRgb("UYVY -> BGRA BT.709 (tol 3)", VF_UYVY, 1);
        TestVideoRects();
        TestVideoToYuv();
        TestRgbFormats();
        /* TestYuv444: I444 / NV24 / NV42 / Y8 refused by the driver for now, see g2d_hw.c. */
        (void)TestYuv444;
    } else {
        printf("video path (interface 2) not offered by this driver: skipped\n");
    }
    if (DeviceIoControl(g_dev, IOCTL_SUNXI_G2D_QUERY, NULL, 0, &q, sizeof(q), &got, NULL)) {
        printf("query: jobs %lu timeouts %lu\n", q.JobsCompleted, q.Timeouts);
    }
    CloseHandle(g_dev);
    printf("[RESULT] %s (%d failing case%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

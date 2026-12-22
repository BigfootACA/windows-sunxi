/* SPDX-License-Identifier: MIT */
/*
 * deinterlacer-ioctl-test: exercise sunxi_deinterlacer (A733 de-interlacer) through its test
 * IOCTLs on the board, with synthetic frames and CPU checks.
 *
 *   deinterlacer-ioctl-test.exe            all cases
 *   deinterlacer-ioctl-test.exe -v         also print the engine statistics
 *
 * Build (llvm-mingw): aarch64-w64-mingw32-clang -O2 -o deinterlacer-ioctl-test.exe
 *   deinterlacer-ioctl-test.c -I../../drivers/sunxi_deinterlacer -lcfgmgr32
 *
 * What the cases expect (to be confirmed on the board, see
 * drivers/sunxi_deinterlacer/PLAN.md "Board checks"):
 *   weave    the two fields woven back: output == input
 *   bob      one field kept, the other interpolated: on a vertical ramp
 *            the interpolated lines are within a few codes of the input
 *   motion   static frames: no motion, so the output equals the input
 *   tnr      static frames: the denoised output equals the input closely
 */
#define WIN32_LEAN_AND_MEAN
// clang-format off
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sunxi_deinterlacer_ioctl.h"
#include "deinterlacer_validate.h"
// clang-format on

static uint32_t W = 720u;
static uint32_t H = 480u;
#define NV12_BYTES ((size_t)W * H * 3u / 2u)

static HANDLE g_dev = INVALID_HANDLE_VALUE;
static int g_fail = 0;
static uint32_t g_input = SunxiDeinterlacerFmtNv12;
static int g_verbose = 0;
static const char *g_case = "all";

static BOOL Selected(const char *name)
{
    return strcmp(g_case, "all") == 0 || strcmp(g_case, name) == 0;
}

static HANDLE OpenDi(void)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&GUID_DEVINTERFACE_SUNXI_DEINTERLACER, NULL,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        len < 2)
    {
        return INVALID_HANDLE_VALUE;
    }
    WCHAR *list = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!list)
        return INVALID_HANDLE_VALUE;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_DEINTERLACER, NULL, list, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS &&
        list[0])
    {
        h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    }
    free(list);
    return h;
}

/* A frame: luma from f(x, y), chroma constant per row pair, NV12. */
typedef uint8_t (*LUMA_FN)(uint32_t x, uint32_t y, uint32_t t);

static uint8_t RampY(uint32_t x, uint32_t y, uint32_t t)
{
    (void)x;
    (void)t;
    return (uint8_t)(16u + y * 200u / H);
}
static uint8_t Texture(uint32_t x, uint32_t y, uint32_t t)
{
    (void)t;
    return (uint8_t)(16u + ((x * 7u + y * 3u) & 0x7Fu));
}
static uint8_t MovingBar(uint32_t x, uint32_t y, uint32_t t)
{
    (void)y;
    return (x >= W / 4u + (W / 90u) * t && x < W / 4u + W / 18u + (W / 90u) * t) ? 235u : 32u;
}

static void MakeNv12(uint8_t *f, LUMA_FN fn, uint32_t t)
{
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
            f[y * W + x] = fn(x, y, t);
    uint8_t *uv = f + W * H;
    for (uint32_t y = 0; y < H / 2u; ++y)
        for (uint32_t x = 0; x < W / 2u; ++x)
        {
            uv[y * W + 2u * x] = (uint8_t)(64u + (x & 63u));
            uv[y * W + 2u * x + 1u] = (uint8_t)(192u - (y & 63u));
        }
}

typedef struct
{
    SUNXI_DEINTERLACER_IOCTL_RESULT r;
    uint8_t *out[3];
    size_t outBytes[3];
    BOOL ok;
} RUN;

/* One process call: frames in Previous / Current / Next order, outputs out[0], out[1], tnr. */
static RUN Process(uint32_t mode, uint32_t flags, uint32_t outFmt, uint32_t tnrFmt, const uint8_t *prev, const uint8_t *cur,
                   const uint8_t *next)
{
    RUN run;
    memset(&run, 0, sizeof(run));
    const BOOL motion = mode == SunxiDeinterlacerModeMotion, two = motion && (flags & SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS);
    const uint8_t *ins[3] = {(motion || mode == SunxiDeinterlacerModeTnrOnly) ? prev : NULL, cur, two ? next : NULL};
    size_t outs[3];
    outs[0] =
        mode != SunxiDeinterlacerModeTnrOnly ? (outFmt == SunxiDeinterlacerFmtYuv422p ? (size_t)W * H * 2u : NV12_BYTES) : 0u;
    outs[1] = two ? outs[0] : 0u;
    outs[2] = (mode == SunxiDeinterlacerModeTnrOnly || (flags & SUNXI_DEINTERLACER_FLAG_TNR)) ? NV12_BYTES : 0u;

    size_t inLen = sizeof(SUNXI_DEINTERLACER_IOCTL_PROCESS), outLen = sizeof(SUNXI_DEINTERLACER_IOCTL_RESULT);
    for (int i = 0; i < 3; ++i)
    {
        if (ins[i])
            inLen += NV12_BYTES;
        outLen += outs[i];
    }
    uint8_t *in = (uint8_t *)calloc(1, inLen), *out = (uint8_t *)calloc(1, outLen);
    if (!in || !out)
    {
        free(in);
        free(out);
        return run;
    }
    SUNXI_DEINTERLACER_IOCTL_PROCESS *req = (SUNXI_DEINTERLACER_IOCTL_PROCESS *)in;
    req->Mode = mode;
    req->Flags = flags;
    req->Width = W;
    req->Height = H;
    req->InFormat = g_input;
    req->OutFormat = outFmt;
    req->TnrFormat = tnrFmt;
    uint8_t *p = in + sizeof(*req);
    for (int i = 0; i < 3; ++i)
    {
        if (!ins[i])
            continue;
        memcpy(p, ins[i], NV12_BYTES);
        if (g_input != SunxiDeinterlacerFmtNv12)
        {
            const uint32_t n = W * H;
            const uint8_t *uv = ins[i] + n;
            for (uint32_t k = 0; k < n / 4; ++k)
            {
                if (g_input == SunxiDeinterlacerFmtNv21)
                {
                    p[n + 2*k] = uv[2*k + 1];
                    p[n + 2*k + 1] = uv[2*k];
                }
                else
                {
                    p[n + k] = uv[2*k];
                    p[n + n/4 + k] = uv[2*k + 1];
                }
            }
        }
        p += NV12_BYTES;
    }
    DWORD got = 0;
    if (!DeviceIoControl(g_dev, IOCTL_SUNXI_DEINTERLACER_PROCESS, in, (DWORD)inLen, out, (DWORD)outLen, &got, NULL))
    {
        printf("  DeviceIoControl failed: %lu\n", GetLastError());
    }
    else if ((size_t)got != outLen)
    {
        printf("  short result: got %lu, expected %zu\n", got, outLen);
    }
    else
    {
        memcpy(&run.r, out, sizeof(run.r));
        uint8_t *q = out + sizeof(run.r);
        for (int i = 0; i < 3; ++i)
        {
            if (!outs[i])
                continue;
            run.out[i] = (uint8_t *)malloc(outs[i]);
            if (run.out[i])
                memcpy(run.out[i], q, outs[i]);
            run.outBytes[i] = outs[i];
            q += outs[i];
        }
        run.ok = run.r.Status == 0 && run.r.Check == 0;
        printf("  status 0x%08lx check %lu irq 0x%lx %lu us seq %llu tnr %lu\n", (unsigned long)run.r.Status, run.r.Check,
               run.r.IrqStatus, run.r.ElapsedUs, (unsigned long long)run.r.Sequence, run.r.TnrGain);
        if (g_verbose)
        {
            printf("  stats:");
            for (int i = 0; i < 24; ++i)
                printf(" %lx", run.r.Stats[i]);
            printf("\n");
        }
    }
    free(in);
    free(out);
    return run;
}

static void FreeRun(RUN *r)
{
    for (int i = 0; i < 3; ++i)
        free(r->out[i]);
}

/* Max absolute difference over rows of one parity (2) or all rows, luma only. */
static unsigned MaxDiff(const uint8_t *a, const uint8_t *b, int parity)
{
    unsigned m = 0;
    for (uint32_t y = 0; y < H; ++y)
    {
        if (parity != 2 && (int)(y & 1u) != parity)
            continue;
        for (uint32_t x = 0; x < W; ++x)
        {
            const int d = (int)a[y * W + x] - (int)b[y * W + x];
            const unsigned u = (unsigned)(d < 0 ? -d : d);
            if (u > m)
                m = u;
        }
    }
    return m;
}

static void Check(const char *name, BOOL pass)
{
    printf("%s: %s\n", name, pass ? "PASS" : "FAIL");
    if (!pass)
        g_fail++;
}

int main(int argc, char **argv)
{
    BOOL queryOnly = FALSE;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "-v") == 0)
            g_verbose = 1;
        else if (strcmp(argv[i], "--query") == 0)
            queryOnly = TRUE;
        else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc)
        {
            g_case = argv[++i];
            if (strcmp(g_case, "all") && strcmp(g_case, "weave") && strcmp(g_case, "bob") && strcmp(g_case, "motion") &&
                strcmp(g_case, "tnr"))
                return 2;
        }
        else if (strcmp(argv[i], "--size") == 0 && i + 2 < argc)
        {
            char *endW, *endH;
            const unsigned long w = strtoul(argv[i + 1], &endW, 10);
            const unsigned long h = strtoul(argv[i + 2], &endH, 10);
            if (*endW || *endH || w < 32 || w > 2048 || h < 32 || h > 1280 || w % 16 || h % 4)
                return 2;
            W = (uint32_t)w;
            H = (uint32_t)h;
            i += 2;
        }
        else
        {
            printf("usage: deinterlacer-ioctl-test [-v] [--query] [--case all|weave|bob|motion|tnr] [--size width height]\n");
            return 2;
        }
    }
    g_dev = OpenDi();
    if (g_dev == INVALID_HANDLE_VALUE)
    {
        printf("sunxi_deinterlacer not found (ACPI\\RADXA940 needs firmware with PcdSunxiDeinterlacer)\n");
        return 2;
    }
    SUNXI_DEINTERLACER_QUERY_OUT q;
    DWORD got = 0;
    memset(&q, 0, sizeof(q));
    if (!DeviceIoControl(g_dev, IOCTL_SUNXI_DEINTERLACER_QUERY, NULL, 0, &q, sizeof(q), &got, NULL) || got != sizeof(q))
    {
        printf("query failed: %lu\n", GetLastError());
        return 2;
    }
    printf("sunxi_deinterlacer: interface %lu, IP version 0x%08lx, functions 0x%08lx, caps 0x%lx, max %lux%lu, jobs %lu, "
           "timeouts %lu\n",
           q.InterfaceVersion, q.IpVersion, q.Functions, q.CapFlags, q.MaxWidth, q.MaxHeight, q.JobsCompleted, q.Timeouts);
    if (queryOnly)
    {
        CloseHandle(g_dev);
        return 0;
    }
    const ULONG timeoutsBefore = q.Timeouts;
    printf("test size %ux%u, case %s\n", W, H, g_case);

    uint8_t *a = (uint8_t *)malloc(NV12_BYTES), *b = (uint8_t *)malloc(NV12_BYTES), *c = (uint8_t *)malloc(NV12_BYTES);
    if (!a || !b || !c)
        return 2;

    /* 1. Weave: the frame comes back unchanged. */
    RUN r;
    if (Selected("weave"))
    {
        MakeNv12(a, Texture, 0);
        const uint32_t layouts[] = {SunxiDeinterlacerFmtNv12, SunxiDeinterlacerFmtNv21, SunxiDeinterlacerFmtYuv420p};
        const char *names[] = {"NV12", "NV21", "YUV420P"};
        for (unsigned i = 0; i < 3; ++i)
        {
            g_input = layouts[i];
            for (unsigned j = 0; j < 3; ++j)
            {
                if (i < 2 && j < 2 && i != j) continue;
                printf("weave %s to %s\n", names[i], names[j]);
                r = Process(SunxiDeinterlacerModeWeave, SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST, layouts[j], 0, NULL, a, NULL);
                if (i == 2 && j < 2)
                {
                    Check("refuse-planar-to-semi-weave", !r.ok && r.r.Check == SunxiDeinterlacerCheckFormat && !r.r.IrqStatus);
                    FreeRun(&r);
                    continue;
                }
                BOOL ok = r.ok && r.out[0] && MaxDiff(r.out[0], a, 2) == 0;
                const uint32_t n = W * H;
                for (uint32_t k = 0; ok && k < n / 4; ++k)
                {
                    const uint32_t u = j == 2 ? k : 2 * k + j;
                    const uint32_t v = j == 2 ? k + n / 4 : 2 * k + 1 - j;
                    if (r.out[0][n + u] != a[n + 2*k] || r.out[0][n + v] != a[n + 2*k + 1]) ok = FALSE;
                }
                Check("weave", ok);
                FreeRun(&r);
            }
        }
        g_input = SunxiDeinterlacerFmtNv12;
    }

    /* 2. Bob on a vertical ramp: one parity kept, the other interpolated. */
    if (Selected("bob"))
    {
        MakeNv12(a, RampY, 0);
        for (int base = 0; base < 2; ++base)
        {
            printf("bob, keep %s field\n", base ? "bottom" : "top");
            r = Process(SunxiDeinterlacerModeBob,
                        SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST | (base ? SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD : 0u),
                        SunxiDeinterlacerFmtNv12, 0, NULL, a, NULL);
            if (r.ok && r.out[0])
            {
                const unsigned even = MaxDiff(r.out[0], a, 0), odd = MaxDiff(r.out[0], a, 1);
                printf("  max luma error: even rows %u, odd rows %u\n", even, odd);
                Check(base ? "bob-bottom" : "bob-top", base ? (odd == 0 && even <= 4) : (even == 0 && odd <= 4));
            }
            else
            {
                Check(base ? "bob-bottom" : "bob-top", FALSE);
            }
            FreeRun(&r);
        }
    }

    /* 3. Motion adaptive, one output, static frames: weave everywhere. */
    if (Selected("motion"))
    {
        MakeNv12(a, Texture, 0);
        for (int i = 0; i < 3; ++i)
        {
            printf("motion 1 output, static, job %d\n", i + 1);
            r = Process(SunxiDeinterlacerModeMotion, SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST, SunxiDeinterlacerFmtNv12, 0, a, a,
                        NULL);
            Check("motion1-complete", r.ok);
            if (i == 2)
                Check("motion1-static", r.ok && r.out[0] && MaxDiff(r.out[0], a, 2) <= 2);
            FreeRun(&r);
        }

        /* 4. Motion adaptive, two outputs (one per field), static frames. */
        for (int i = 0; i < 3; ++i)
        {
            printf("motion 2 outputs, static, job %d\n", i + 1);
            r = Process(SunxiDeinterlacerModeMotion,
                        SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST | SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS, SunxiDeinterlacerFmtNv12,
                        0, a, a, a);
            Check("motion2-complete", r.ok);
            if (i == 2)
            {
                Check("motion2-static",
                      r.ok && r.out[0] && r.out[1] && MaxDiff(r.out[0], a, 2) <= 2 && MaxDiff(r.out[1], a, 2) <= 2);
            }
            FreeRun(&r);
        }

        /* 5. Motion adaptive with a moving bar and film mode statistics: runs, writes every output byte. */
        BOOL moved = TRUE;
        for (uint32_t t = 0; t < 6; ++t)
        {
            MakeNv12(a, MovingBar, t);
            MakeNv12(b, MovingBar, t + 1u);
            MakeNv12(c, MovingBar, t + 2u);
            printf("motion 2 outputs, moving bar, film mode statistics, job %u\n", t + 1u);
            r = Process(SunxiDeinterlacerModeMotion,
                        SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST | SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS |
                            SUNXI_DEINTERLACER_FLAG_FILM_MODE,
                        SunxiDeinterlacerFmtNv12, 0, a, b, c);
            if (!r.ok || !r.out[0] || !r.out[1])
                moved = FALSE;
            else
            {
                /* The output must not still hold the driver's 0xA5 fill in the bar area. */
                const uint8_t *o = r.out[0];
                for (uint32_t y = 0; y < H && moved; y += 16u)
                    if (o[y * W + W / 4u + W / 36u + (W / 90u) * (t + 1u)] == 0xA5u && o[y * W + 10u] == 0xA5u)
                        moved = FALSE;
            }
            FreeRun(&r);
        }
        Check("motion2-moving", moved);
    }

    /* 6. TNR only, static frames, YUV420 planar out. */
    const uint32_t inputs[] = {SunxiDeinterlacerFmtNv12, SunxiDeinterlacerFmtNv21, SunxiDeinterlacerFmtYuv420p};
    const char *names[] = {"NV12", "NV21", "YUV420P"};
    for (unsigned format = 0; Selected("tnr") && format < 3; ++format)
    {
        g_input = inputs[format];
        printf("TNR input %s\n", names[format]);
        MakeNv12(a, Texture, 0);
        for (int i = 0; i < 3; ++i)
        {
            printf("tnr only, static, job %d\n", i + 1);
            r = Process(SunxiDeinterlacerModeTnrOnly, SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST, 0, SunxiDeinterlacerFmtYuv420p, a,
                        a, NULL);
            Check("tnr-complete", r.ok);
            if (i == 2)
            {
                BOOL pass = r.ok && r.out[2];
                if (pass)
                {
                    const uint32_t luma = W * H;
                    for (uint32_t plane = 0; plane < 3; ++plane)
                    {
                        const uint32_t count = plane ? luma / 4u : luma;
                        const uint8_t *p = r.out[2] + (plane ? luma + (plane - 1u) * count : 0);
                        unsigned worst = 0, bad = 0, offset = 0;
                        for (uint32_t k = 0; k < count; ++k)
                        {
                            const unsigned diff = (unsigned)abs((int)p[k] - (int)a[plane ? luma + k * 2 + plane - 1 : k]);
                            if (diff > worst) { worst = diff; offset = k; }
                            if (diff > 3) ++bad;
                        }
                        printf("  %s max error %u at %u, over tolerance %u/%u, first %u %u %u %u\n",
                               plane == 0 ? "Y" : plane == 1 ? "Cb" : "Cr", worst, offset, bad, count,
                               p[0], p[1], p[2], p[3]);
                        if (bad) pass = FALSE;
                    }
                }
                Check("tnr-static", pass);
            }
            FreeRun(&r);
        }
    }

    /* 7. A refused request: width not aligned to 16. */
    {
        printf("refused: unaligned width 722\n");
        SUNXI_DEINTERLACER_IOCTL_PROCESS req;
        memset(&req, 0, sizeof(req));
        req.Mode = SunxiDeinterlacerModeWeave;
        req.Width = 722u;
        req.Height = H;
        req.InFormat = req.OutFormat = SunxiDeinterlacerFmtNv12;
        BOOL okCall = DeviceIoControl(g_dev, IOCTL_SUNXI_DEINTERLACER_PROCESS, &req, sizeof(req), NULL, 0, &got, NULL);
        const DWORD error = okCall ? ERROR_SUCCESS : GetLastError();
        Check("refuse-unaligned-width", !okCall && error == ERROR_INVALID_PARAMETER);
    }

    memset(&q, 0, sizeof(q));
    const BOOL queried = DeviceIoControl(g_dev, IOCTL_SUNXI_DEINTERLACER_QUERY, NULL, 0, &q, sizeof(q), &got, NULL);
    Check("final-query", queried && got == sizeof(q));
    Check("no-new-timeouts", queried && q.Timeouts == timeoutsBefore);
    printf("jobs %lu, timeouts %lu; %d failed\n", q.JobsCompleted, q.Timeouts, g_fail);
    CloseHandle(g_dev);
    free(a);
    free(b);
    free(c);
    return g_fail ? 1 : 0;
}

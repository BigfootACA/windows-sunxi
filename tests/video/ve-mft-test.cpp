// SPDX-License-Identifier: MIT
/*
 * ve-mft-test: drives the H.264 decoder MFT (sunxi_h264_mft.dll) the way
 * Media Foundation would, on the board, from a console (ssh).
 *
 *   ve-mft-test direct in.h264 [--dll path] [--chunk N] [--no-times] [--no-size] [--2d] [--stride N]
 *                              [-r ref.nv12] [-o out.nv12] [-v]
 *       The transform alone: CoCreateInstance of its CLSID, or with --dll
 *       the DLL's DllGetClassObject (works before regsvr32). Types set as a
 *       pipeline sets them; the file is fed in access units (found by
 *       scanning) or in --chunk N byte pieces; ProcessInput / ProcessOutput
 *       exactly as a synchronous client: input until MF_E_NOTACCEPTING, then
 *       output until MF_E_TRANSFORM_NEED_MORE_INPUT, stream changes
 *       renegotiated, drain at the end.
 *       Times: access unit k gets the display position of its picture * 40 ms
 *       (worked out beforehand with the parsing library, as a container
 *       would carry it), so the k-th output must have k * 40 ms. With
 *       --chunk or --no-times no times are given and they must only
 *       increase.
 *       --no-size: the input type without MF_MT_FRAME_SIZE (a stream change
 *       must come before the first frame). --2d: output samples on 2D
 *       buffers (MFCreate2DMediaBuffer) instead of plain memory buffers.
 *       --stride N: ask for MF_MT_DEFAULT_STRIDE N in the output type.
 *   ve-mft-test reader in.mp4 [--dll path --local] [--hw | --no-hw] [--advanced] [-r ref.nv12] [-o out.nv12] [-v]
 *       An IMFSourceReader with NV12 output: which decoder MFT did Media
 *       Foundation pick? (IMFSourceReaderEx::GetTransformForStream). --local
 *       registers this transform for this process only (MFTRegisterLocal,
 *       with --dll through its class factory). --hw sets
 *       MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS (default off), --advanced
 *       MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING.
 *   ve-mft-test enum [--dll path --local]
 *       MFTEnumEx for H.264 -> NV12 decoders with the flag sets players use,
 *       in the order Media Foundation returns them.
 *
 *   -r: the reference, raw NV12 in display order, cropped (as ve-h264-test
 *       takes it); -o: what came out, the same way.
 *   Exit code 0 = PASS, 1 = FAIL, 2 = could not run.
 *
 * Build (llvm-mingw), from tools/:
 *   aarch64-w64-mingw32-clang -O2 -c ../../drivers/sunxi_cedar_ve/umd/sunxi_h264_dec.c -o sunxi_h264_dec.o
 *   aarch64-w64-mingw32-clang++ -O2 -std=c++17 -fno-exceptions -fno-rtti -static -o ve-mft-test.exe ve-mft-test.cpp
 *     sunxi_h264_dec.o -I../../drivers/sunxi_cedar_ve -lmfplat -lmf -lmfreadwrite -lmfuuid -luuid -lole32
 */
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <mfreadwrite.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mft/sunxi_h264_mft.h"
#include "umd/sunxi_h264_dec.h"

#define TICK 400000LL                   /* 40 ms: 25 fps */

template <class T> static void SafeRelease(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static double Ms(LARGE_INTEGER a, LARGE_INTEGER b)
{
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
}

static LARGE_INTEGER Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t;
}

static void Wide(const char *s, WCHAR *w, int n)
{
    if (!MultiByteToWideChar(CP_ACP, 0, s, -1, w, n)) w[0] = 0;
}

static void GuidText(REFGUID g, char *out, size_t n)
{
    WCHAR w[64];
    StringFromGUID2(g, w, 64);
    snprintf(out, n, "%ls", w);
}

static uint32_t Crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static uint8_t *ReadFile(const char *name, size_t *size)
{
    FILE *f = fopen(name, "rb");
    if (!f) return nullptr;
    _fseeki64(f, 0, SEEK_END);
    const long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    uint8_t *d = n > 0 ? (uint8_t *)malloc((size_t)n) : nullptr;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = nullptr;
    }
    fclose(f);
    *size = (size_t)n;
    return d;
}

/* ---- the transform ------------------------------------------------------------------------ */

static HMODULE g_dll;
static IClassFactory *g_factory;        /* --dll */

static HRESULT LoadFactory(const char *dll)
{
    WCHAR w[MAX_PATH];
    Wide(dll, w, MAX_PATH);
    g_dll = LoadLibraryW(w);
    if (!g_dll) {
        printf("cannot load %s (error %lu)\n", dll, GetLastError());
        return HRESULT_FROM_WIN32(GetLastError());
    }
    typedef HRESULT(__stdcall * GETCLASS)(REFCLSID, REFIID, void **);
    GETCLASS get = (GETCLASS)(void *)GetProcAddress(g_dll, "DllGetClassObject");
    if (!get) {
        printf("%s has no DllGetClassObject\n", dll);
        return E_FAIL;
    }
    const HRESULT hr = get(CLSID_SunxiH264DecoderMFT, IID_IClassFactory, (void **)&g_factory);
    if (FAILED(hr)) printf("DllGetClassObject: 0x%08lx\n", (unsigned long)hr);
    return hr;
}

static HRESULT CreateMft(IMFTransform **mft)
{
    HRESULT hr;
    if (g_factory) {
        hr = g_factory->CreateInstance(nullptr, IID_IMFTransform, (void **)mft);
        printf("transform from the DLL's class factory: 0x%08lx\n", (unsigned long)hr);
    } else {
        hr = CoCreateInstance(CLSID_SunxiH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_IMFTransform, (void **)mft);
        printf("CoCreateInstance(CLSID_SunxiH264DecoderMFT): 0x%08lx%s\n", (unsigned long)hr,
               hr == REGDB_E_CLASSNOTREG ? " (not registered: regsvr32, or use --dll)" : "");
    }
    return hr;
}

/* ---- output frames: tight NV12, compared and written --------------------------------------- */

static FILE *g_ref, *g_out;
static long long g_refOffset;
static int g_exact, g_differs, g_noRef;
static uint8_t *g_tight, *g_refFrame;
static size_t g_tightCap;
static int g_verbose;

/* Copies the visible w x h of an NV12 image at pitch into g_tight and compares / writes it. */
static void TakeFrame(const uint8_t *src, LONG pitch, uint32_t rows, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                      char *note, size_t noteBytes)
{
    const size_t bytes = (size_t)w * h * 3 / 2;
    if (bytes > g_tightCap) {
        free(g_tight);
        free(g_refFrame);
        g_tight = (uint8_t *)malloc(bytes);
        g_refFrame = (uint8_t *)malloc(bytes);
        g_tightCap = bytes;
    }
    for (uint32_t r = 0; r < h; ++r) memcpy(g_tight + (size_t)r * w, src + (size_t)(y0 + r) * pitch + x0, w);
    const uint8_t *uv = src + (size_t)pitch * rows;
    for (uint32_t r = 0; r < h / 2; ++r) {
        memcpy(g_tight + (size_t)w * h + (size_t)r * w, uv + (size_t)(y0 / 2 + r) * pitch + x0, w);
    }
    int n = snprintf(note, noteBytes, ", crc %08x", Crc32(g_tight, bytes));
    if (g_out) fwrite(g_tight, 1, bytes, g_out);
    if (!g_ref) return;
    const long long at = g_refOffset;
    g_refOffset += (long long)bytes;
    if (_fseeki64(g_ref, at, SEEK_SET) != 0 || fread(g_refFrame, 1, bytes, g_ref) != bytes) {
        snprintf(note + n, noteBytes - n, ", no reference frame");
        g_noRef++;
        return;
    }
    size_t badY = 0, badC = 0, first = bytes;
    int maxDiff = 0;
    const size_t luma = (size_t)w * h;
    for (size_t i = 0; i < bytes; ++i) {
        const int d = abs((int)g_tight[i] - (int)g_refFrame[i]);
        if (!d) continue;
        if (i < luma) badY++;
        else badC++;
        if (d > maxDiff) maxDiff = d;
        if (first == bytes) first = i;
    }
    if (badY + badC == 0) {
        snprintf(note + n, noteBytes - n, ", exact");
        g_exact++;
    } else {
        const size_t row = first < luma ? first / w : (first - luma) / w;
        snprintf(note + n, noteBytes - n, ", DIFFERS: %zu luma and %zu chroma bytes, largest %d, first in %s row %zu column %zu",
                 badY, badC, maxDiff, first < luma ? "luma" : "chroma", row, first % w);
        g_differs++;
    }
}

/* ---- access units and the times a container would give ------------------------------------- */

typedef struct {
    size_t *starts;
    size_t count;
    long long *rank;                    /* display position of each unit's picture, -1 none */
    uint32_t *w, *h;                    /* of the k-th output picture */
    int frames;
} PLAN;

static size_t SplitAus(const uint8_t *p, size_t n, size_t *starts, size_t max)
{
    size_t count = 0;
    int vcl = 0;
    for (size_t i = 0; i + 3 < n; ++i) {
        if (!(p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)) continue;
        const size_t sc = i > 0 && p[i - 1] == 0 ? i - 1 : i;
        const int t = p[i + 3] & 0x1F;
        const int isVcl = t == 1 || t == 5;
        const int firstMb0 = isVcl && i + 4 < n && (p[i + 4] & 0x80);
        if (count == 0) {
            if (max) starts[count++] = 0;
        } else if (vcl && ((t >= 6 && t <= 9) || (t >= 14 && t <= 18) || firstMb0) && count < max) {
            starts[count++] = sc;
            vcl = 0;
        }
        if (isVcl) vcl = 1;
        i += 2;
    }
    return count;
}

typedef struct {
    PLAN *plan;
    long long *picAu;
    int pictures, cap;
} PLANRUN;

static int PlanPictureDone(void *ctx, const sunxi_h264_picture_info *pi)
{
    PLANRUN *r = (PLANRUN *)ctx;
    if ((int)pi->decode_index < r->cap) r->picAu[pi->decode_index] = (long long)pi->tag;
    r->pictures++;
    return 0;
}

static void PlanTake(PLANRUN *r, sunxi_h264_dec *d)
{
    sunxi_h264_output o;
    while (sunxi_h264_dec_get_output(d, &o) == SUNXI_H264_OK) {
        PLAN *p = r->plan;
        if (p->frames < r->cap) {
            p->w[p->frames] = o.width;
            p->h[p->frames] = o.height;
            if ((int)o.decode_index < r->cap) {
                const long long au = r->picAu[o.decode_index];
                if (au >= 0 && (size_t)au < p->count) p->rank[au] = p->frames;
            }
        }
        p->frames++;
        sunxi_h264_dec_release(d, o.slot);
    }
}

/* With the parsing library alone (no engine): where the access units are and when each picture shows. */
static int MakePlan(const uint8_t *data, size_t size, PLAN *p)
{
    const size_t cap = size / 4 + 16;
    memset(p, 0, sizeof(*p));
    p->starts = (size_t *)malloc(cap * sizeof(size_t));
    p->count = SplitAus(data, size, p->starts, cap);
    p->rank = (long long *)malloc((p->count + 1) * sizeof(long long));
    PLANRUN r = { p, nullptr, 0, (int)p->count + 64 };
    r.picAu = (long long *)malloc((size_t)r.cap * sizeof(long long));
    p->w = (uint32_t *)calloc((size_t)r.cap, sizeof(uint32_t));
    p->h = (uint32_t *)calloc((size_t)r.cap, sizeof(uint32_t));
    if (!p->starts || !p->rank || !r.picAu || !p->w || !p->h) return -1;
    for (size_t k = 0; k < p->count; ++k) p->rank[k] = -1;
    for (int k = 0; k < r.cap; ++k) r.picAu[k] = -1;
    sunxi_h264_dec_params prm;
    sunxi_h264_dec_default_params(&prm);
    prm.callbacks.picture_done = PlanPictureDone;
    prm.callback_ctx = &r;
    sunxi_h264_dec *d = nullptr;
    if (sunxi_h264_dec_create(&prm, &d) != SUNXI_H264_OK) return -1;
    for (size_t k = 0; k <= p->count; ++k) {
        int rc;
        if (k < p->count) {
            const size_t end = k + 1 < p->count ? p->starts[k + 1] : size;
            rc = sunxi_h264_dec_feed(d, data + p->starts[k], end - p->starts[k], k);
        } else {
            rc = sunxi_h264_dec_drain(d);
        }
        for (int g = 0; rc != SUNXI_H264_OK && g < 100000; ++g) {
            if (rc == SUNXI_H264_BLOCKED || rc == SUNXI_H264_FORMAT_CHANGE) PlanTake(&r, d);
            rc = k < p->count ? sunxi_h264_dec_feed(d, nullptr, 0, 0) : sunxi_h264_dec_drain(d);
        }
        PlanTake(&r, d);
    }
    sunxi_h264_dec_destroy(d);
    free(r.picAu);
    return 0;
}

/* ---- direct ------------------------------------------------------------------------------- */

typedef struct {
    IMFTransform *mft;
    IMFSample *sample;
    DWORD sampleBytes;
    bool use2d;
    UINT32 askStride;
    UINT32 w, h, stride;
    int frames, fails, streamChanges;
    bool withTimes;
    long long lastPts;
    double inputMs, outputMs;
    PLAN *plan;
} DIRECT;

static void PrintType(const char *what, IMFMediaType *t)
{
    UINT64 v = 0;
    UINT32 u = 0;
    GUID sub = GUID_NULL;
    t->GetGUID(MF_MT_SUBTYPE, &sub);
    printf("%s: %s", what, IsEqualGUID(sub, MFVideoFormat_NV12) ? "NV12" : IsEqualGUID(sub, MFVideoFormat_H264) ? "H264" : "?");
    if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &v))) printf(" %ux%u", (UINT32)(v >> 32), (UINT32)v);
    else printf(" (no frame size)");
    if (SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &u))) printf(", stride %d", (INT32)u);
    if (SUCCEEDED(t->GetUINT32(MF_MT_SAMPLE_SIZE, &u))) printf(", sample %u bytes", u);
    if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_RATE, &v))) printf(", %u/%u fps", (UINT32)(v >> 32), (UINT32)v);
    if (SUCCEEDED(t->GetUINT64(MF_MT_PIXEL_ASPECT_RATIO, &v))) printf(", PAR %u:%u", (UINT32)(v >> 32), (UINT32)v);
    if (SUCCEEDED(t->GetUINT32(MF_MT_INTERLACE_MODE, &u))) printf(", interlace %u", u);
    if (SUCCEEDED(t->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &u))) printf(", range %u", u);
    if (SUCCEEDED(t->GetUINT32(MF_MT_YUV_MATRIX, &u))) printf(", matrix %u", u);
    if (SUCCEEDED(t->GetUINT32(MF_MT_VIDEO_PRIMARIES, &u))) printf(", primaries %u", u);
    if (SUCCEEDED(t->GetUINT32(MF_MT_TRANSFER_FUNCTION, &u))) printf(", transfer %u", u);
    printf("\n");
}

/* GetOutputAvailableType(0) -> SetOutputType, and samples of the size GetOutputStreamInfo says. */
static HRESULT Negotiate(DIRECT *x)
{
    IMFMediaType *t = nullptr;
    HRESULT hr = x->mft->GetOutputAvailableType(0, 0, &t);
    if (FAILED(hr)) {
        printf("GetOutputAvailableType: 0x%08lx\n", (unsigned long)hr);
        return hr;
    }
    PrintType("  offered output type", t);
    if (x->askStride) t->SetUINT32(MF_MT_DEFAULT_STRIDE, x->askStride);
    hr = x->mft->SetOutputType(0, t, 0);
    printf("  SetOutputType: 0x%08lx\n", (unsigned long)hr);
    UINT64 v = 0;
    UINT32 s = 0;
    x->w = x->h = 0;
    if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &v))) {
        x->w = (UINT32)(v >> 32);
        x->h = (UINT32)v;
    }
    x->stride = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) ? s : x->w;
    SafeRelease(t);
    if (FAILED(hr)) return hr;
    MFT_OUTPUT_STREAM_INFO si;
    hr = x->mft->GetOutputStreamInfo(0, &si);
    if (FAILED(hr)) return hr;
    printf("  output stream: %lu bytes a sample, flags 0x%lx%s\n", (unsigned long)si.cbSize, (unsigned long)si.dwFlags,
           si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES ? " (PROVIDES_SAMPLES: unexpected)" : "");
    SafeRelease(x->sample);
    x->sampleBytes = si.cbSize;
    if (!si.cbSize) return S_OK;        /* size not known yet: a stream change comes first */
    IMFMediaBuffer *b = nullptr;
    hr = MFCreateSample(&x->sample);
    if (SUCCEEDED(hr)) {
        hr = x->use2d && x->w ? MFCreate2DMediaBuffer(x->w, x->h, MFVideoFormat_NV12.Data1, FALSE, &b)
                              : MFCreateMemoryBuffer(si.cbSize, &b);
    }
    if (SUCCEEDED(hr)) hr = x->sample->AddBuffer(b);
    SafeRelease(b);
    return hr;
}

/* ProcessOutput until MF_E_TRANSFORM_NEED_MORE_INPUT. */
static void OutputLoop(DIRECT *x)
{
    for (int guard = 0; guard < 1000000; ++guard) {
        MFT_OUTPUT_DATA_BUFFER db;
        memset(&db, 0, sizeof(db));
        db.pSample = x->sample;
        DWORD status = 0;
        const LARGE_INTEGER t0 = Now();
        HRESULT hr = x->mft->ProcessOutput(0, 1, &db, &status);
        const double ms = Ms(t0, Now());
        x->outputMs += ms;
        SafeRelease(db.pEvents);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            x->streamChanges++;
            printf("stream change before frame %d%s\n", x->frames,
                   db.dwStatus & MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE ? "" : " (FORMAT_CHANGE flag MISSING)");
            if (!(db.dwStatus & MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE)) x->fails++;
            if (FAILED(Negotiate(x))) {
                x->fails++;
                return;
            }
            continue;
        }
        if (FAILED(hr)) {
            printf("ProcessOutput: 0x%08lx\n", (unsigned long)hr);
            x->fails++;
            return;
        }
        LONGLONG pts = -1, dur = -1;
        UINT32 clean = 0, disc = 0;
        x->sample->GetSampleTime(&pts);
        x->sample->GetSampleDuration(&dur);
        x->sample->GetUINT32(MFSampleExtension_CleanPoint, &clean);
        x->sample->GetUINT32(MFSampleExtension_Discontinuity, &disc);
        char note[256] = "";
        IMFMediaBuffer *b = nullptr;
        IMF2DBuffer *b2 = nullptr;
        if (SUCCEEDED(x->sample->GetBufferByIndex(0, &b))) {
            BYTE *p = nullptr;
            LONG pitch = 0;
            DWORD max = 0, cur = 0;
            if (SUCCEEDED(b->QueryInterface(IID_IMF2DBuffer, (void **)&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch))) {
                TakeFrame(p, pitch, x->h, 0, 0, x->w, x->h, note, sizeof(note));
                b2->Unlock2D();
            } else if (SUCCEEDED(b->Lock(&p, &max, &cur))) {
                const DWORD need = x->stride * x->h * 3 / 2;
                if (cur < need) snprintf(note, sizeof(note), ", current length %lu < %lu", (unsigned long)cur, (unsigned long)need);
                else TakeFrame(p, (LONG)x->stride, x->h, 0, 0, x->w, x->h, note, sizeof(note));
                b->Unlock();
            }
        }
        SafeRelease(b2);
        SafeRelease(b);
        const int k = x->frames++;
        bool timeOk = true;
        if (x->withTimes) timeOk = pts == (LONGLONG)k * TICK;
        else timeOk = pts > x->lastPts;
        x->lastPts = pts;
        bool sizeOk = !x->plan || k >= x->plan->frames || (x->plan->w[k] == x->w && x->plan->h[k] == x->h);
        if (!timeOk || !sizeOk) x->fails++;
        printf("frame %d: %ux%u, time %.3f s%s, duration %.1f ms%s%s, ProcessOutput %.2f ms, input since last frame %.2f ms%s%s\n",
               k, x->w, x->h, pts / 1e7, timeOk ? "" : (x->withTimes ? " (WRONG: expected k * 40 ms)" : " (NOT INCREASING)"),
               dur / 1e4, clean ? ", IDR" : "", disc ? ", discontinuity" : "", ms, x->inputMs, note,
               sizeOk ? "" : " (SIZE differs from the stream)");
        x->inputMs = 0;
    }
    printf("ProcessOutput does not stop\n");
    x->fails++;
}

static int Direct(const char *in, int argc, char **argv)
{
    long chunk = 0;
    bool noTimes = false, noSize = false;
    DIRECT x;
    memset(&x, 0, sizeof(x));
    x.lastPts = -1;
    for (int a = 0; a < argc; ++a) {
        if (!strcmp(argv[a], "--chunk") && a + 1 < argc) chunk = atol(argv[++a]);
        else if (!strcmp(argv[a], "--no-times")) noTimes = true;
        else if (!strcmp(argv[a], "--no-size")) noSize = true;
        else if (!strcmp(argv[a], "--2d")) x.use2d = true;
        else if (!strcmp(argv[a], "--stride") && a + 1 < argc) x.askStride = (UINT32)atol(argv[++a]);
    }
    size_t size = 0;
    uint8_t *data = ReadFile(in, &size);
    if (!data) {
        printf("cannot read %s\n", in);
        return 2;
    }
    PLAN plan;
    if (MakePlan(data, size, &plan) != 0) {
        printf("out of memory\n");
        return 2;
    }
    x.plan = &plan;
    x.withTimes = chunk == 0 && !noTimes;
    printf("%s: %zu bytes, %zu access units, %d pictures expected%s\n", in, size, plan.count, plan.frames,
           plan.frames ? "" : " (the parser found none)");

    HRESULT hr = CreateMft(&x.mft);
    if (FAILED(hr)) return 2;
    IMFAttributes *attrs = nullptr;
    if (SUCCEEDED(x.mft->GetAttributes(&attrs))) {
        UINT32 v = 9, async = 0;
        attrs->GetUINT32(MF_SA_D3D11_AWARE, &v);
        const bool hasAsync = SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async));
        printf("attributes: MF_SA_D3D11_AWARE %u, MF_TRANSFORM_ASYNC %s\n", v, hasAsync ? (async ? "TRUE" : "FALSE") : "absent");
        SafeRelease(attrs);
    }

    IMFMediaType *t = nullptr;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (!noSize && plan.frames) t->SetUINT64(MF_MT_FRAME_SIZE, ((UINT64)plan.w[0] << 32) | plan.h[0]);
    t->SetUINT64(MF_MT_FRAME_RATE, (25ULL << 32) | 1);
    IMFMediaType *early = nullptr;
    hr = x.mft->GetOutputAvailableType(0, 0, &early);
    printf("GetOutputAvailableType before the input type: 0x%08lx%s\n", (unsigned long)hr,
           hr == MF_E_TRANSFORM_TYPE_NOT_SET ? " (MF_E_TRANSFORM_TYPE_NOT_SET, as it should)" : " (UNEXPECTED)");
    if (hr != MF_E_TRANSFORM_TYPE_NOT_SET) x.fails++;
    SafeRelease(early);
    hr = x.mft->SetInputType(0, t, 0);
    PrintType("input type", t);
    printf("SetInputType: 0x%08lx\n", (unsigned long)hr);
    SafeRelease(t);
    if (FAILED(hr) || FAILED(Negotiate(&x))) return 2;
    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    const LARGE_INTEGER start = Now();
    size_t off = 0;
    for (size_t k = 0; off < size && !x.fails; ++k) {
        size_t n;
        LONGLONG pts = -1;
        if (chunk > 0) {
            n = (size_t)chunk < size - off ? (size_t)chunk : size - off;
        } else {
            const size_t end = k + 1 < plan.count ? plan.starts[k + 1] : size;
            n = end - off;
            if (x.withTimes && k < plan.count && plan.rank[k] >= 0) pts = plan.rank[k] * TICK;
        }
        IMFSample *s = nullptr;
        IMFMediaBuffer *b = nullptr;
        BYTE *p = nullptr;
        MFCreateSample(&s);
        MFCreateMemoryBuffer((DWORD)n, &b);
        b->Lock(&p, nullptr, nullptr);
        memcpy(p, data + off, n);
        b->Unlock();
        b->SetCurrentLength((DWORD)n);
        s->AddBuffer(b);
        if (pts >= 0) {
            s->SetSampleTime(pts);
            s->SetSampleDuration(TICK);
        }
        for (int tries = 0;; ++tries) {
            const LARGE_INTEGER t0 = Now();
            hr = x.mft->ProcessInput(0, s, 0);
            x.inputMs += Ms(t0, Now());
            if (hr != MF_E_NOTACCEPTING) break;
            if (tries > 0) {
                printf("ProcessInput: MF_E_NOTACCEPTING after ProcessOutput said NEED_MORE_INPUT (deadlock)\n");
                x.fails++;
                break;
            }
            OutputLoop(&x);
        }
        if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
            printf("ProcessInput of %zu bytes at %zu: 0x%08lx%s\n", n, off, (unsigned long)hr,
                   hr == HRESULT_FROM_WIN32(ERROR_BUSY) ? " (the video engine is busy: another decoder has it)" :
                   hr == E_ACCESSDENIED ? " (the device refuses this process: run elevated)" :
                   hr == MF_E_UNSUPPORTED_FORMAT ? " (the stream is not supported)" : "");
            x.fails++;
        }
        SafeRelease(b);
        SafeRelease(s);
        off += n;
    }
    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    x.mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    OutputLoop(&x);
    const double total = Ms(start, Now());
    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    SafeRelease(x.sample);
    SafeRelease(x.mft);

    printf("%d frames of %d expected, %d stream change(s), %.1f ms in all (%.2f ms a frame), times %s\n", x.frames,
           plan.frames, x.streamChanges, total, x.frames ? total / x.frames : 0.0,
           x.withTimes ? "as given (k * 40 ms)" : "made up by the transform, increasing");
    bool pass = x.fails == 0 && x.frames == plan.frames && x.frames > 0;
    if (g_ref) {
        printf("%d of %d frames exact, %d differ, %d without a reference frame\n", g_exact, x.frames, g_differs, g_noRef);
        pass = pass && g_exact == x.frames;
    } else {
        printf("no reference given: nothing is known about the pixels\n");
    }
    printf("%s\n", pass ? "PASS" : "FAIL");
    free(data);
    return pass ? 0 : 1;
}

/* ---- reader --------------------------------------------------------------------------------- */

static HRESULT RegisterLocal()
{
    MFT_REGISTER_TYPE_INFO in[2] = { { MFMediaType_Video, MFVideoFormat_H264 }, { MFMediaType_Video, MFVideoFormat_H264_ES } };
    MFT_REGISTER_TYPE_INFO out[1] = { { MFMediaType_Video, MFVideoFormat_NV12 } };
    HRESULT hr;
    if (g_factory) {
        hr = MFTRegisterLocal(g_factory, MFT_CATEGORY_VIDEO_DECODER, SUNXI_H264_MFT_NAME, 0, 2, in, 1, out);
        printf("MFTRegisterLocal (the DLL's class factory): 0x%08lx\n", (unsigned long)hr);
    } else {
        hr = MFTRegisterLocalByCLSID(CLSID_SunxiH264DecoderMFT, MFT_CATEGORY_VIDEO_DECODER, SUNXI_H264_MFT_NAME, 0, 2, in,
                                     1, out);
        printf("MFTRegisterLocalByCLSID: 0x%08lx\n", (unsigned long)hr);
    }
    return hr;
}

/* Which transforms did the reader put on the video stream? 1 = ours among them. */
static int PrintReaderTransforms(IMFSourceReader *r)
{
    IMFSourceReaderEx *rx = nullptr;
    if (FAILED(r->QueryInterface(IID_IMFSourceReaderEx, (void **)&rx))) {
        printf("  (no IMFSourceReaderEx: cannot tell which decoder)\n");
        return 0;
    }
    int ours = 0;
    for (DWORD i = 0;; ++i) {
        GUID cat = GUID_NULL;
        IMFTransform *m = nullptr;
        const HRESULT hr = rx->GetTransformForStream((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &cat, &m);
        if (FAILED(hr)) {
            if (i == 0) printf("  GetTransformForStream: 0x%08lx (no transform: the source gives NV12 itself?)\n", (unsigned long)hr);
            break;
        }
        char clsid[64] = "(no MFT_TRANSFORM_CLSID_Attribute)", name[200] = "";
        IMFAttributes *a = nullptr;
        if (SUCCEEDED(m->GetAttributes(&a)) && a) {
            GUID c = GUID_NULL;
            if (SUCCEEDED(a->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &c))) {
                GuidText(c, clsid, sizeof(clsid));
                if (IsEqualGUID(c, CLSID_SunxiH264DecoderMFT)) ours = 1;
            }
            WCHAR *w = nullptr;
            UINT32 n = 0;
            if (SUCCEEDED(a->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &w, &n))) {
                snprintf(name, sizeof(name), " \"%ls\"", w);
                CoTaskMemFree(w);
            }
            SafeRelease(a);
        }
        printf("  transform %lu: %s %s%s\n", (unsigned long)i,
               IsEqualGUID(cat, MFT_CATEGORY_VIDEO_DECODER) ? "decoder" :
               IsEqualGUID(cat, MFT_CATEGORY_VIDEO_PROCESSOR) ? "video processor" : "other",
               clsid, name);
        SafeRelease(m);
    }
    SafeRelease(rx);
    printf("  -> %s\n", ours ? "THIS TRANSFORM (sunxi_h264_mft) decodes" : "this transform is NOT used");
    return ours;
}

static int Reader(const char *in, int argc, char **argv)
{
    bool hw = false, advanced = false, local = false;
    for (int a = 0; a < argc; ++a) {
        if (!strcmp(argv[a], "--hw")) hw = true;
        else if (!strcmp(argv[a], "--no-hw")) hw = false;
        else if (!strcmp(argv[a], "--advanced")) advanced = true;
        else if (!strcmp(argv[a], "--local")) local = true;
    }
    if (local && FAILED(RegisterLocal())) return 2;
    IMFAttributes *a = nullptr;
    MFCreateAttributes(&a, 4);
    a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hw);
    a->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, TRUE);
    if (advanced) a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    printf("source reader: hardware transforms %s, DXVA off, advanced video processing %s, local registration %s\n",
           hw ? "on" : "off", advanced ? "on" : "off", local ? "on" : "off");
    WCHAR w[MAX_PATH];
    Wide(in, w, MAX_PATH);
    IMFSourceReader *r = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(w, a, &r);
    SafeRelease(a);
    if (FAILED(hr)) {
        printf("MFCreateSourceReaderFromURL(%s): 0x%08lx\n", in, (unsigned long)hr);
        return 2;
    }
    const DWORD video = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    r->SetStreamSelection(video, TRUE);
    IMFMediaType *t = nullptr;
    if (SUCCEEDED(r->GetNativeMediaType(video, 0, &t))) {
        PrintType("native type", t);
        SafeRelease(t);
    }
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = r->SetCurrentMediaType(video, nullptr, t);
    SafeRelease(t);
    printf("SetCurrentMediaType(NV12): 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 2;
    printf("after SetCurrentMediaType:\n");
    int ours = PrintReaderTransforms(r);

    UINT32 width = 0, height = 0, stride = 0, ax = 0, ay = 0, aw = 0, ah = 0;
    auto readType = [&]() {
        IMFMediaType *c = nullptr;
        if (FAILED(r->GetCurrentMediaType(video, &c))) return;
        PrintType("current type", c);
        UINT64 v = 0;
        UINT32 s = 0;
        if (SUCCEEDED(c->GetUINT64(MF_MT_FRAME_SIZE, &v))) {
            width = (UINT32)(v >> 32);
            height = (UINT32)v;
        }
        stride = SUCCEEDED(c->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) && (INT32)s > 0 ? s : width;
        MFVideoArea area;
        UINT32 got = 0;
        ax = ay = 0;
        aw = width;
        ah = height;
        if (SUCCEEDED(c->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof(area), &got)) && got == sizeof(area)) {
            ax = (UINT32)area.OffsetX.value;
            ay = (UINT32)area.OffsetY.value;
            aw = (UINT32)area.Area.cx;
            ah = (UINT32)area.Area.cy;
            printf("  minimum display aperture %ux%u at %u,%u\n", aw, ah, ax, ay);
        }
        SafeRelease(c);
    };
    readType();

    int frames = 0, fails = 0;
    LONGLONG last = -1;
    const LARGE_INTEGER start = Now();
    for (;;) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *s = nullptr;
        const LARGE_INTEGER t0 = Now();
        hr = r->ReadSample(video, 0, &idx, &flags, &ts, &s);
        const double ms = Ms(t0, Now());
        if (FAILED(hr)) {
            printf("ReadSample: 0x%08lx\n", (unsigned long)hr);
            fails++;
            break;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            printf("media type changed before frame %d\n", frames);
            readType();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!s) continue;
        char note[256] = "";
        IMFMediaBuffer *b = nullptr;
        IMF2DBuffer *b2 = nullptr;
        if (SUCCEEDED(s->GetBufferByIndex(0, &b))) {
            BYTE *p = nullptr;
            LONG pitch = 0;
            DWORD max = 0, cur = 0;
            if (SUCCEEDED(b->QueryInterface(IID_IMF2DBuffer, (void **)&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch))) {
                TakeFrame(p, pitch, height, ax, ay, aw, ah, note, sizeof(note));
                b2->Unlock2D();
            } else if (SUCCEEDED(b->Lock(&p, &max, &cur))) {
                TakeFrame(p, (LONG)stride, height, ax, ay, aw, ah, note, sizeof(note));
                b->Unlock();
            }
        }
        SafeRelease(b2);
        SafeRelease(b);
        SafeRelease(s);
        const bool inc = ts > last;
        if (!inc) fails++;
        last = ts;
        printf("frame %d: %ux%u, time %.3f s%s, ReadSample %.2f ms%s\n", frames, aw, ah, ts / 1e7,
               inc ? "" : " (NOT INCREASING)", ms, note);
        if (frames == 0 && g_verbose) {
            printf("after the first sample:\n");
            ours = PrintReaderTransforms(r);
        }
        frames++;
    }
    const double total = Ms(start, Now());
    SafeRelease(r);
    printf("%d frames, %.1f ms in all (%.2f ms a frame); decoder: %s\n", frames, total, frames ? total / frames : 0.0,
           ours ? "sunxi_h264_mft" : "another transform");
    bool pass = fails == 0 && frames > 0;
    if (g_ref) {
        printf("%d of %d frames exact, %d differ, %d without a reference frame\n", g_exact, frames, g_differs, g_noRef);
        pass = pass && g_exact == frames;
    }
    printf("%s%s\n", pass ? "PASS" : "FAIL", ours ? "" : " (and the frames did not come from this transform)");
    return pass && ours ? 0 : 1;
}

/* ---- enum ---------------------------------------------------------------------------------- */

static void EnumOnce(const char *what, UINT32 flags, const GUID &inSub)
{
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, inSub }, out = { MFMediaType_Video, MFVideoFormat_NV12 };
    IMFActivate **acts = nullptr;
    UINT32 n = 0;
    const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &in, &out, &acts, &n);
    printf("%s (flags 0x%x): 0x%08lx, %u transform(s)\n", what, flags, (unsigned long)hr, n);
    for (UINT32 i = 0; i < n; ++i) {
        char clsid[64] = "?", name[200] = "?";
        GUID c = GUID_NULL;
        if (SUCCEEDED(acts[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &c))) GuidText(c, clsid, sizeof(clsid));
        WCHAR *w = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &w, &len))) {
            snprintf(name, sizeof(name), "%ls", w);
            CoTaskMemFree(w);
        }
        UINT32 tf = 0, merit = 0;
        const bool hasFlags = SUCCEEDED(acts[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &tf));
        const bool hasMerit = SUCCEEDED(acts[i]->GetUINT32(MFT_CODEC_MERIT_Attribute, &merit));
        WCHAR *url = nullptr;
        const bool hwUrl = SUCCEEDED(acts[i]->GetAllocatedString(MFT_ENUM_HARDWARE_URL_Attribute, &url, &len));
        if (url) CoTaskMemFree(url);
        printf("  %u. %s %s", i, clsid, name);
        if (hasFlags) printf(", flags 0x%x", tf);
        if (hasMerit) printf(", merit %u", merit);
        if (hwUrl) printf(", hardware");
        if (IsEqualGUID(c, CLSID_SunxiH264DecoderMFT)) printf("   <== sunxi_h264_mft");
        printf("\n");
        acts[i]->Release();
    }
    CoTaskMemFree(acts);
}

static int Enum(int argc, char **argv)
{
    for (int a = 0; a < argc; ++a) if (!strcmp(argv[a], "--local") && FAILED(RegisterLocal())) return 2;
    LPWSTR name = nullptr;
    MFT_REGISTER_TYPE_INFO *ins = nullptr, *outs = nullptr;
    UINT32 nIn = 0, nOut = 0;
    const HRESULT hr = MFTGetInfo(CLSID_SunxiH264DecoderMFT, &name, &ins, &nIn, &outs, &nOut, nullptr);
    printf("MFTGetInfo(sunxi_h264_mft): 0x%08lx%s", (unsigned long)hr, SUCCEEDED(hr) ? "" : " (not registered)\n");
    if (SUCCEEDED(hr)) printf(", \"%ls\", %u input and %u output types\n", name, nIn, nOut);
    CoTaskMemFree(name);
    CoTaskMemFree(ins);
    CoTaskMemFree(outs);
    static const struct { const char *what; UINT32 flags; } kSets[] = {
        { "synchronous only", MFT_ENUM_FLAG_SYNCMFT },
        { "MFTEnumEx default (sync, local, sorted)", MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER },
        { "with hardware, sorted (a player that allows hardware)",
          MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_LOCALMFT |
          MFT_ENUM_FLAG_SORTANDFILTER },
        { "all", MFT_ENUM_FLAG_ALL },
    };
    for (size_t i = 0; i < sizeof(kSets) / sizeof(kSets[0]); ++i) EnumOnce(kSets[i].what, kSets[i].flags, MFVideoFormat_H264);
    EnumOnce("H264_ES input, sorted", MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
             MFVideoFormat_H264_ES);
    return 0;
}

/* ---- main ----------------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2 || (strcmp(argv[1], "enum") && argc < 3)) {
        printf("usage: ve-mft-test direct in.h264 [--dll path] [--chunk N] [--no-times] [--no-size] [--2d] [--stride N] [-r ref.nv12] [-o out.nv12] [-v]\n"
               "       ve-mft-test reader in.mp4 [--dll path --local] [--hw|--no-hw] [--advanced] [-r ref.nv12] [-o out.nv12] [-v]\n"
               "       ve-mft-test enum [--dll path --local]\n");
        return 2;
    }
    const char *dll = nullptr, *refName = nullptr, *outName = nullptr;
    for (int a = 2; a < argc; ++a) {
        if (!strcmp(argv[a], "--dll") && a + 1 < argc) dll = argv[++a];
        else if (!strcmp(argv[a], "-r") && a + 1 < argc) refName = argv[++a];
        else if (!strcmp(argv[a], "-o") && a + 1 < argc) outName = argv[++a];
        else if (!strcmp(argv[a], "-v")) g_verbose = 1;
    }
    if (refName && !(g_ref = fopen(refName, "rb"))) { printf("cannot open %s\n", refName); return 2; }
    if (outName && !(g_out = fopen(outName, "wb"))) { printf("cannot write %s\n", outName); return 2; }
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) {
        printf("COM / Media Foundation start-up: 0x%08lx\n", (unsigned long)hr);
        return 2;
    }
    if (dll && FAILED(LoadFactory(dll))) return 2;
    int rc;
    if (!strcmp(argv[1], "direct")) rc = Direct(argv[2], argc - 3, argv + 3);
    else if (!strcmp(argv[1], "reader")) rc = Reader(argv[2], argc - 3, argv + 3);
    else if (!strcmp(argv[1], "enum")) rc = Enum(argc - 2, argv + 2);
    else {
        printf("unknown mode %s\n", argv[1]);
        rc = 2;
    }
    if (g_out) fclose(g_out);
    if (g_ref) fclose(g_ref);
    if (g_factory) {
        if (!strcmp(argv[1], "reader") || !strcmp(argv[1], "enum")) MFTUnregisterLocal(g_factory);
        g_factory->Release();
    }
    MFShutdown();
    CoUninitialize();
    return rc;
}

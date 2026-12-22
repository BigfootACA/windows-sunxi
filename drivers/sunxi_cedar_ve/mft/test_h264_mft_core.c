/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of h264_mft_core with the fake back end.
 *
 *   cc -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra \
 *      -o test_h264_mft_core test_h264_mft_core.c h264_mft_core.c ve_backend_fake.c ../umd/sunxi_h264_dec.c ../umd/sunxi_h264_dec_parse.c ../umd/sunxi_h264_dec_dpb.c
 *   timeout 600 ./test_h264_mft_core base.h264 cavlc.h264 ... [--fuzz N]
 *
 * The expectation comes from the library alone (a reference run per stream:
 * which picture, by decoding index, is output k-th, its size, and which
 * access unit it started in). Every output frame is checked against the
 * fake's pattern, which names the picture it was decoded from and shows
 * whether crop and pitch are right; the bytes between width and pitch must
 * stay untouched.
 *
 * (a) access units, random chunks, 1-byte chunks, end_of_au per access unit:
 *     the same frames in the same order;
 * (b) the pattern of every frame names the picture the library output;
 * (c) times given per access unit in decoding order come out with the
 *     right pictures, increasing; without times they are made up, increasing;
 * (d) a client that calls input until NOT_ACCEPTING and then output until
 *     NEED_MORE_INPUT never deadlocks and loses nothing;
 * (e) flush at random points, then the rest, then the whole stream again;
 *     end_streaming likewise (the device closes and opens again);
 * (f) drain in the middle, then more input;
 * (g) concatenated streams of different sizes: FORMAT_CHANGED before the
 *     first frame of every new size, no frame lost;
 * (h) corrupted input, random chunks, random flush/drain/end_streaming,
 *     failing slices: no sanitizer report, no hang, no deadlock, every
 *     frame either a whole pattern or flagged and black.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "h264_mft_core.h"
#include "../umd/sunxi_h264_dec.h"

static int g_failures;
#define CHECK(cond, ...)                                                                \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            if (g_failures++ < 30) {                                                    \
                printf("FAILED %s:%d: %s: ", __FILE__, __LINE__, #cond);                \
                printf(__VA_ARGS__);                                                    \
                printf("\n");                                                           \
            }                                                                           \
        }                                                                               \
    } while (0)

static uint64_t g_rng = 0x2545F4914F6CDD1Dull;
static uint32_t Rand(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 11);
}

#define D 400000                        /* 25 fps in 100 ns */
#define MAXF 8192

static uint8_t *ReadFile(const char *name, size_t *size)
{
    FILE *f = fopen(name, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n > 0 ? (uint8_t *)malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return d;
}

/* ---- access units ------------------------------------------------------------------- */

/* Offsets where access units start (a new one at AUD/SPS/PPS/SEI or a slice with first_mb 0 after a slice). */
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
            starts[count++] = 0;
        } else if (vcl && ((t >= 6 && t <= 9) || (t >= 14 && t <= 18) || firstMb0) && count < max) {
            starts[count++] = sc;
            vcl = 0;
        }
        if (isVcl) vcl = 1;
        i += 2;
    }
    return count;
}

/* ---- reference: the library alone -------------------------------------------------- */

typedef struct {
    int pictures, frames;
    uint32_t order[MAXF];               /* decoding index of the k-th output */
    uint32_t w[MAXF], h[MAXF], idr[MAXF];
    int64_t picAu[MAXF];                /* access unit of a decoding index */
    int64_t auRank[MAXF];               /* display position of an access unit's picture, -1 none */
    size_t aus;
} REF;

static int RefPictureDone(void *ctx, const sunxi_h264_picture_info *pi)
{
    REF *r = (REF *)ctx;
    if (pi->decode_index < MAXF) r->picAu[pi->decode_index] = (int64_t)pi->tag;
    r->pictures++;
    return 0;
}

static void RefTake(REF *r, sunxi_h264_dec *d)
{
    sunxi_h264_output o;
    while (sunxi_h264_dec_get_output(d, &o) == SUNXI_H264_OK) {
        if (r->frames < MAXF) {
            r->order[r->frames] = o.decode_index;
            r->w[r->frames] = o.width;
            r->h[r->frames] = o.height;
            r->idr[r->frames] = o.idr;
        }
        r->frames++;
        sunxi_h264_dec_release(d, o.slot);
    }
}

static void RefSettle(REF *r, sunxi_h264_dec *d, int rc, int drain)
{
    for (int g = 0; rc != SUNXI_H264_OK && g < 100000; ++g) {
        if (rc == SUNXI_H264_BLOCKED || rc == SUNXI_H264_FORMAT_CHANGE) RefTake(r, d);
        rc = drain ? sunxi_h264_dec_drain(d) : sunxi_h264_dec_feed(d, NULL, 0, 0);
    }
}

static void MakeRef(REF *r, const uint8_t *data, size_t size, const size_t *aus, size_t nAus)
{
    memset(r, 0, sizeof(*r));
    r->aus = nAus;
    sunxi_h264_dec_params prm;
    sunxi_h264_dec_default_params(&prm);
    prm.callbacks.picture_done = RefPictureDone;
    prm.callback_ctx = r;
    sunxi_h264_dec *d = NULL;
    sunxi_h264_dec_create(&prm, &d);
    for (size_t k = 0; k < nAus; ++k) {
        const size_t end = k + 1 < nAus ? aus[k + 1] : size;
        RefSettle(r, d, sunxi_h264_dec_feed(d, data + aus[k], end - aus[k], k), 0);
        RefTake(r, d);
    }
    RefSettle(r, d, sunxi_h264_dec_drain(d), 1);
    RefTake(r, d);
    sunxi_h264_dec_destroy(d);
    for (size_t k = 0; k < MAXF; ++k) r->auRank[k] = -1;
    for (int k = 0; k < r->frames && k < MAXF; ++k) {
        const uint32_t di = r->order[k];
        if (di < MAXF && r->picAu[di] >= 0 && r->picAu[di] < MAXF) r->auRank[r->picAu[di]] = k;
    }
}

/* ---- the client ----------------------------------------------------------------------- */

typedef struct {
    h264_mft_core *core;
    ve_backend *be;
    uint8_t *buf;
    size_t bufBytes;
    uint32_t pad;                       /* pitch = width + pad */
    h264_mft_format fmt;
    int nullDst;                        /* fuzz: sometimes drop frames */
    int fuzz;                           /* only safety checks */
    int eventPending;
    /* results */
    int n;
    uint32_t serial[MAXF], dec[MAXF], w[MAXF], h[MAXF], idr[MAXF], disc[MAXF], err[MAXF], synth[MAXF], event[MAXF];
    int64_t pts[MAXF];
    int events, deadlocks, errors, badPattern, inputs;
    int lastError;
} CLIENT;

static int Open(CLIENT *t, const ve_backend_fake_params *fp, uint32_t pad)
{
    memset(t, 0, sizeof(*t));
    t->pad = pad;
    if (ve_backend_fake_create(fp, &t->be) != 0) return -1;
    if (h264_mft_core_create(t->be, &t->core) != 0) return -1;
    h264_mft_core_get_format(t->core, &t->fmt);
    return 0;
}

static void Close(CLIENT *t)
{
    h264_mft_core_destroy(t->core);     /* destroys the back end */
    free(t->buf);
    t->core = NULL;
    t->be = NULL;
    t->buf = NULL;
}

static void Size(CLIENT *t)
{
    const size_t pitch = t->fmt.width + t->pad;
    const size_t need = pitch * t->fmt.height * 3u / 2u + 1;
    if (need > t->bufBytes) {
        free(t->buf);
        t->buf = (uint8_t *)malloc(need);
        t->bufBytes = need;
    }
}

/* The frame in t->buf: a whole pattern (returns its serial mod 256), black (-2), or garbage (-1). */
static int Pattern(const CLIENT *t, const h264_mft_frame *f)
{
    const uint32_t pitch = f->width + t->pad, cx = f->crop_x, cy = f->crop_y;
    const uint8_t *y = t->buf, *uv = t->buf + (size_t)pitch * f->height;
    if (y[0] == 16 && uv[0] == 128 && y[1] == 16) {
        int black = 1;
        for (uint32_t r = 0; r < f->height && black; ++r) {
            for (uint32_t x = 0; x < f->width; ++x) if (y[(size_t)r * pitch + x] != 16) { black = 0; break; }
        }
        if (black) return -2;
    }
    const uint32_t s = ((uint32_t)(uint8_t)(y[0] - cx - 3u * cy) * 183u) & 255u;   /* 183 = 1/7 mod 256 */
    for (uint32_t r = 0; r < f->height; ++r) {
        const uint8_t *row = y + (size_t)r * pitch;
        for (uint32_t x = 0; x < f->width; ++x) if (row[x] != ve_fake_luma(s, cx + x, cy + r)) return -1;
        for (uint32_t x = f->width; x < pitch; ++x) if (row[x] != 0xEE) return -1;
    }
    for (uint32_t r = 0; r < f->height / 2u; ++r) {
        const uint8_t *row = uv + (size_t)r * pitch;
        for (uint32_t x = 0; x < f->width; ++x) if (row[x] != ve_fake_chroma(s, cx + x, cy / 2u + r)) return -1;
        for (uint32_t x = f->width; x < pitch; ++x) if (row[x] != 0xEE) return -1;
    }
    return (int)s;
}

/* Output until NEED_MORE_INPUT (or an error). */
static void OutputLoop(CLIENT *t)
{
    for (int guard = 0; guard < 100000; ++guard) {
        h264_mft_frame f;
        const uint32_t pitch = t->fmt.width + t->pad;
        if (t->buf) memset(t->buf, 0xEE, t->bufBytes);
        const int useNull = !t->buf || (t->nullDst && Rand() % 4 == 0);
        const int rc = h264_mft_core_process_output(t->core, useNull ? NULL : t->buf, useNull ? 0 : t->bufBytes, pitch, &f);
        if (rc == H264_MFT_NEED_MORE_INPUT) {
            CHECK(h264_mft_core_accepting(t->core), "NEED_MORE_INPUT but not accepting");
            return;
        }
        if (rc == H264_MFT_FORMAT_CHANGED) {
            t->events++;
            t->eventPending = 1;
            CHECK(h264_mft_core_get_format(t->core, &t->fmt) == H264_MFT_OK, "format change to nothing");
            Size(t);
            continue;
        }
        if (rc != H264_MFT_OK) {
            t->errors++;
            t->lastError = rc;
            return;
        }
        CHECK(f.width == t->fmt.width && f.height == t->fmt.height, "frame %ux%u, format %ux%u", f.width, f.height,
              t->fmt.width, t->fmt.height);
        int s = -3;
        if (!useNull) {
            s = Pattern(t, &f);
            if (s == -1 || (s == -2 && !f.decode_error)) t->badPattern++;
            if (!t->fuzz) CHECK(s >= 0, "frame %d (picture %u) has no pattern (%d)", t->n, f.decode_index, s);
        }
        if (t->n < MAXF) {
            t->serial[t->n] = (uint32_t)s;
            t->dec[t->n] = f.decode_index;
            t->w[t->n] = f.width;
            t->h[t->n] = f.height;
            t->idr[t->n] = f.idr;
            t->disc[t->n] = f.discontinuity;
            t->err[t->n] = f.decode_error;
            t->synth[t->n] = f.pts_synthesised;
            t->pts[t->n] = f.pts;
            t->event[t->n] = (uint32_t)t->eventPending;
        }
        t->eventPending = 0;
        t->n++;
    }
    CHECK(0, "output loop does not end");
}

/* Input as a synchronous MFT client gives it: on NOT_ACCEPTING, output until NEED_MORE_INPUT, then again. */
static int Input(CLIENT *t, const uint8_t *p, size_t n, int64_t pts, int64_t dur, int disc, int eau)
{
    for (int tries = 0;; ++tries) {
        if (!h264_mft_core_accepting(t->core)) {
            CHECK(h264_mft_core_output_pending(t->core), "neither accepting nor output pending");
        }
        const int rc = h264_mft_core_process_input(t->core, p, n, pts, dur, disc, eau);
        if (rc == H264_MFT_OK) {
            t->inputs++;
            return 0;
        }
        if (rc != H264_MFT_NOT_ACCEPTING) {
            t->errors++;
            t->lastError = rc;
            return rc;
        }
        if (tries > 0) {
            t->deadlocks++;
            CHECK(0, "NOT_ACCEPTING after the output loop said NEED_MORE_INPUT");
            return -100;
        }
        OutputLoop(t);
    }
}

static void Finish(CLIENT *t)
{
    if (h264_mft_core_drain(t->core) == H264_MFT_OK) OutputLoop(t);
}

/* the frames of a run against the reference, from output k0 on, decoding index and serial shifted */
static int SameAsRef(const CLIENT *t, int k0, const REF *r, uint32_t decBase, uint32_t serialBase, const char *what)
{
    int ok = t->n - k0 == r->frames;
    CHECK(ok, "%s: %d frames, the reference %d", what, t->n - k0, r->frames);
    for (int k = 0; ok && k < r->frames && k < MAXF; ++k) {
        const int i = k0 + k;
        if (t->dec[i] != decBase + r->order[k] || t->serial[i] != ((serialBase + r->order[k]) & 255u) ||
            t->w[i] != r->w[k] || t->h[i] != r->h[k]) {
            CHECK(0, "%s: frame %d: picture %u serial %u %ux%u, expected picture %u serial %u %ux%u", what, k, t->dec[i],
                  t->serial[i], t->w[i], t->h[i], decBase + r->order[k], (serialBase + r->order[k]) & 255u, r->w[k],
                  r->h[k]);
            ok = 0;
        }
    }
    return ok;
}

/* ---- runs -------------------------------------------------------------------------- */

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t aus[MAXF];
    size_t nAus;
    REF ref;
} STREAM;

static size_t AuEnd(const STREAM *s, size_t k) { return k + 1 < s->nAus ? s->aus[k + 1] : s->size; }

static void FeedAus(CLIENT *t, const STREAM *s, size_t from, size_t to, int withPts, int eau)
{
    for (size_t k = from; k < to; ++k) {
        const int64_t rank = s->ref.auRank[k];
        const int64_t pts = withPts && rank >= 0 ? rank * D : H264_MFT_TIME_NONE;
        Input(t, s->data + s->aus[k], AuEnd(s, k) - s->aus[k], pts, withPts ? D : H264_MFT_TIME_NONE, 0, eau);
    }
}

static void FeedChunks(CLIENT *t, const uint8_t *p, size_t n, long chunk)
{
    size_t off = 0;
    while (off < n) {
        size_t c = chunk > 0 ? (size_t)chunk : 1u + Rand() % (uint32_t)(-chunk);
        if (c > n - off) c = n - off;
        Input(t, p + off, c, H264_MFT_TIME_NONE, H264_MFT_TIME_NONE, 0, 0);
        off += c;
    }
}

static void CheckTimes(const CLIENT *t, const char *what, int expectGiven)
{
    /* given: the k-th frame has k * D; made up: 0, then one frame duration (of the VUI or 30 fps) more each */
    const int64_t step = expectGiven || t->n < 2 ? D : t->pts[1] - t->pts[0];
    int mono = 1, exact = 1, given = 1;
    for (int k = 0; k < t->n && k < MAXF; ++k) {
        if (k > 0 && t->pts[k] <= t->pts[k - 1]) mono = 0;
        if (t->pts[k] != (int64_t)k * step) exact = 0;
        if (t->synth[k]) given = 0;
    }
    CHECK(mono && exact && step > 0, "%s: times %s, %s", what, mono ? "increasing" : "NOT increasing",
          exact ? "k * step" : "NOT k * step");
    if (expectGiven) CHECK(given, "%s: some times were made up", what);
}

static void TestStream(const char *name, STREAM *s)
{
    const int before = g_failures;
    CLIENT t;
    ve_backend_fake_params fp;
    memset(&fp, 0, sizeof(fp));
    REF *r = &s->ref;
    printf("%s: %zu access units, %d pictures, %ux%u\n", name, s->nAus, r->frames, r->w[0], r->h[0]);

    /* (a)-(d) */
    static const struct { int mode; uint32_t pad; long chunk; const char *what; } kRuns[] = {
        { 0, 0, 0, "access units, times" },
        { 0, 64, 0, "access units, times, pitch + 64" },
        { 1, 0, 0, "access units, times, end_of_au" },
        { 2, 32, -9000, "random chunks up to 9000, no times" },
        { 2, 0, -200, "random chunks up to 200, no times" },
        { 2, 16, 1, "1-byte chunks, no times" },
    };
    for (size_t i = 0; i < sizeof(kRuns) / sizeof(kRuns[0]); ++i) {
        Open(&t, &fp, kRuns[i].pad);
        if (kRuns[i].mode <= 1) FeedAus(&t, s, 0, s->nAus, 1, kRuns[i].mode == 1);
        else FeedChunks(&t, s->data, s->size, kRuns[i].chunk);
        Finish(&t);
        const int same = SameAsRef(&t, 0, r, 0, 0, kRuns[i].what);
        CheckTimes(&t, kRuns[i].what, kRuns[i].mode <= 1);
        CHECK(t.deadlocks == 0 && t.errors == 0 && t.badPattern == 0, "%s: %d deadlocks, %d errors, %d bad frames",
              kRuns[i].what, t.deadlocks, t.errors, t.badPattern);
        CHECK(t.events >= 1 && t.event[0], "%s: no format change before the first frame", kRuns[i].what);
        printf("  %-40s %d frames, %s, %d inputs, %d format change(s), times +%lld\n", kRuns[i].what, t.n,
               same ? "same as reference" : "DIFFERENT", t.inputs, t.events,
               t.n > 1 ? (long long)(t.pts[1] - t.pts[0]) : 0LL);
        Close(&t);
    }

    /* the size from the input type, the parameter sets from the sequence header */
    {
        size_t firstSlice = 0;
        for (size_t i = 0; i + 3 < s->size; ++i) {
            if (s->data[i] == 0 && s->data[i + 1] == 0 && s->data[i + 2] == 1 && ((s->data[i + 3] & 0x1F) == 5 ||
                                                                                   (s->data[i + 3] & 0x1F) == 1)) {
                firstSlice = i > 0 && s->data[i - 1] == 0 ? i - 1 : i;
                break;
            }
        }
        Open(&t, &fp, 8);
        h264_mft_core_set_input_hint(t.core, r->w[0], r->h[0], 25, 1, s->data, firstSlice);
        h264_mft_core_get_format(t.core, &t.fmt);
        Size(&t);
        FeedChunks(&t, s->data + firstSlice, s->size - firstSlice, -5000);
        Finish(&t);
        const int same = SameAsRef(&t, 0, r, 0, 0, "sequence header + hint");
        CHECK(t.errors == 0 && t.badPattern == 0, "hint: %d errors", t.errors);
        printf("  %-40s %d frames, %s, %d format change(s) (hint %ux%u)\n", "parameter sets as sequence header",
               t.n, same ? "same as reference" : "DIFFERENT", t.events, r->w[0], r->h[0]);
        Close(&t);
    }

    /* (e) flush at random points: the rest decodes nothing stale; the whole stream again decodes as the reference */
    for (int rep = 0; rep < 4; ++rep) {
        const int endStreaming = rep == 3;
        Open(&t, &fp, 0);
        const size_t cut = 1 + Rand() % (s->nAus > 1 ? s->nAus - 1 : 1);
        FeedAus(&t, s, 0, cut, 1, 0);
        if (Rand() % 2) OutputLoop(&t);
        h264_mft_stats st;
        h264_mft_core_get_stats(t.core, &st);
        const int k0 = t.n;
        int prefix = 1;
        for (int k = 0; k < t.n; ++k) prefix &= t.dec[k] == r->order[k];
        CHECK(prefix, "frames before the flush are not the reference's first %d", t.n);
        const uint32_t decAtFlush = (uint32_t)st.pictures, serialAtFlush = ve_backend_fake_pictures(t.be);
        if (endStreaming) {
            h264_mft_core_end_streaming(t.core);
            CHECK(!ve_backend_fake_is_open(t.be), "end_streaming left the device open");
        } else {
            h264_mft_core_flush(t.core);
        }
        FeedAus(&t, s, cut, s->nAus, 1, 0);
        Finish(&t);
        h264_mft_core_get_stats(t.core, &st);
        for (int k = k0; k < t.n; ++k) {
            CHECK(t.dec[k] >= decAtFlush, "flush at %zu: stale picture %u output", cut, t.dec[k]);
        }
        if (t.n > k0) CHECK(t.disc[k0] && t.idr[k0], "first frame after the flush: discontinuity %u idr %u", t.disc[k0], t.idr[k0]);
        const int k1 = t.n;
        const uint32_t dec2 = (uint32_t)st.pictures, serial2 = ve_backend_fake_pictures(t.be);
        h264_mft_core_flush(t.core);
        FeedAus(&t, s, 0, s->nAus, 0, 0);
        Finish(&t);
        const int same = SameAsRef(&t, k1, r, dec2, serial2, "after a flush, the whole stream");
        if (t.n > k1) CHECK(t.disc[k1], "no discontinuity after the second flush");
        CHECK(t.errors == 0 && t.deadlocks == 0 && t.badPattern == 0, "flush: errors");
        if (endStreaming) {
            CHECK(ve_backend_fake_opens(t.be) == 2 && ve_backend_fake_configures(t.be) >= 2,
                  "end_streaming: %u opens, %u configures", ve_backend_fake_opens(t.be), ve_backend_fake_configures(t.be));
        }
        printf("  %-40s cut at unit %zu: %d frames before, %d after (pictures from %u), whole again: %s\n",
               endStreaming ? "end_streaming, rest, whole stream" : "flush, rest, flush, whole stream", cut, k0,
               k1 - k0, decAtFlush, same ? "same" : "DIFFERENT");
        (void)serialAtFlush;
        Close(&t);
    }

    /* (f) drain in the middle, then the rest */
    for (int rep = 0; rep < 3; ++rep) {
        Open(&t, &fp, 0);
        const size_t cut = 1 + Rand() % (s->nAus > 1 ? s->nAus - 1 : 1);
        FeedAus(&t, s, 0, cut, 1, 0);
        Finish(&t);
        h264_mft_stats st;
        h264_mft_core_get_stats(t.core, &st);
        CHECK((uint64_t)t.n == st.pictures, "drain at %zu: %d frames of %llu pictures", cut, t.n,
              (unsigned long long)st.pictures);
        const int k0 = t.n;
        FeedAus(&t, s, cut, s->nAus, 1, 0);
        Finish(&t);
        static uint8_t seen[MAXF];
        memset(seen, 0, sizeof(seen));
        int dup = 0;
        for (int k = 0; k < t.n && k < MAXF; ++k) {
            if (t.dec[k] < MAXF) dup += seen[t.dec[k]]++ != 0;
            CHECK(t.serial[k] == (t.dec[k] & 255u), "drain: frame %d pattern %u picture %u", k, t.serial[k], t.dec[k]);
        }
        CHECK(t.n == r->frames && dup == 0, "drain at %zu: %d frames (%d duplicates), reference %d", cut, t.n, dup,
              r->frames);
        CHECK(t.errors == 0 && t.deadlocks == 0, "drain: errors");
        printf("  %-40s at unit %zu: %d frames, then %d more, %s\n", "drain in the middle, then the rest", cut, k0,
               t.n - k0, t.n == r->frames && !dup ? "all, once each" : "WRONG");
        Close(&t);
    }

    /* slices failing: frames still come, flagged; failing all the time: a sticky device error, cleared by flush */
    {
        fp.fail_slice_every = 5;
        Open(&t, &fp, 0);
        FeedAus(&t, s, 0, s->nAus, 1, 0);
        Finish(&t);
        int flagged = 0;
        for (int k = 0; k < t.n; ++k) flagged += (int)t.err[k];
        h264_mft_stats st;
        h264_mft_core_get_stats(t.core, &st);
        CHECK(t.n == r->frames && t.errors == 0 && (st.failed_slices == 0 || flagged > 0),
              "failing slices: %d frames of %d, %d flagged, %llu failed slices", t.n, r->frames, flagged,
              (unsigned long long)st.failed_slices);
        printf("  %-40s %d frames, %d flagged, %llu of %llu slices failed\n", "every 5th slice fails", t.n, flagged,
               (unsigned long long)st.failed_slices, (unsigned long long)st.slices);
        Close(&t);
        fp.fail_slice_every = 1;
        Open(&t, &fp, 0);
        FeedAus(&t, s, 0, s->nAus, 1, 0);
        Finish(&t);
        const int stuck = t.lastError == H264_MFT_ERR_DEVICE;
        CHECK(r->frames < 18 || stuck, "every slice failing: last error %d", t.lastError);
        if (stuck) {
            h264_mft_core_flush(t.core);
            CHECK(h264_mft_core_process_input(t.core, s->data, 10, 0, 0, 0, 0) == H264_MFT_OK, "flush did not clear");
        }
        printf("  %-40s %d frames, then %s\n", "every slice fails", t.n,
               stuck ? "device error (cleared by flush)" : "stream too short for the 16-picture rule");
        Close(&t);
        fp.fail_slice_every = 0;
    }
    printf("  %s\n", g_failures == before ? "ok" : "FAILED");
}

/* (g) */
static void TestConcat(STREAM *parts, int n, const char *names)
{
    const int before = g_failures;
    size_t total = 0;
    for (int i = 0; i < n; ++i) total += parts[i].size;
    static STREAM cat;
    uint8_t *buf = (uint8_t *)malloc(total);
    size_t off = 0;
    for (int i = 0; i < n; ++i) {
        memcpy(buf + off, parts[i].data, parts[i].size);
        off += parts[i].size;
    }
    cat.data = buf;
    cat.size = total;
    cat.nAus = SplitAus(buf, total, cat.aus, MAXF);
    MakeRef(&cat.ref, buf, total, cat.aus, cat.nAus);
    for (int mode = 0; mode < 2; ++mode) {
        CLIENT t;
        ve_backend_fake_params fp;
        memset(&fp, 0, sizeof(fp));
        Open(&t, &fp, mode ? 24 : 0);
        if (mode == 0) FeedAus(&t, &cat, 0, cat.nAus, 1, 0);
        else FeedChunks(&t, buf, total, -3000);
        Finish(&t);
        const int same = SameAsRef(&t, 0, &cat.ref, 0, 0, "concatenated");
        int sizeChanges = 0, missed = 0;
        for (int k = 0; k < t.n; ++k) {
            const int changed = k == 0 || t.w[k] != t.w[k - 1] || t.h[k] != t.h[k - 1];
            sizeChanges += changed;
            if (changed && !t.event[k]) missed++;
        }
        CHECK(missed == 0, "concatenated: %d size changes without FORMAT_CHANGED", missed);
        CHECK(t.errors == 0 && t.deadlocks == 0 && t.badPattern == 0, "concatenated: errors");
        if (mode == 0) CheckTimes(&t, "concatenated", 1);
        printf("%s, %s: %d frames, %s; %d size changes, %d FORMAT_CHANGED%s\n", names,
               mode ? "random chunks" : "access units", t.n, same ? "same as reference" : "DIFFERENT", sizeChanges,
               t.events, missed ? ", SOME MISSED" : ", each before its frame");
        Close(&t);
    }
    free(buf);
    printf("  %s\n", g_failures == before ? "ok" : "FAILED");
}

/* (h) */
static void TestFuzz(STREAM *streams, int n, int runs)
{
    const int before = g_failures;
    long frames = 0, errs = 0, flagged = 0;
    int unsupported = 0;
    for (int run = 0; run < runs; ++run) {
        STREAM *s = &streams[Rand() % (uint32_t)n];
        if (s->size > 200000 && Rand() % 6) s = &streams[0];    /* the big one less often */
        uint8_t *buf = (uint8_t *)malloc(s->size + 64);
        memcpy(buf, s->data, s->size);
        size_t size = s->size;
        switch (Rand() % 5) {
        case 0:                                         /* bits in NAL headers */
            for (int j = 0; j < 1 + run % 4; ++j) {
                const size_t k = Rand() % s->nAus;
                const size_t at = s->aus[k] + 3 + Rand() % 16u;
                if (at < size) buf[at] ^= (uint8_t)(1u << (Rand() % 8u));
            }
            break;
        case 1:                                         /* random bytes anywhere */
            for (int j = 0; j < 1 + run % 40; ++j) buf[Rand() % size] = (uint8_t)Rand();
            break;
        case 2:                                         /* truncated */
            size = 1 + Rand() % size;
            break;
        case 3:                                         /* a piece cut out */
        {
            const size_t a = Rand() % size, b = a + Rand() % (size - a);
            memmove(buf + a, buf + b, size - b);
            size -= b - a;
            break;
        }
        default:                                        /* start codes made up */
            for (int j = 0; j < 1 + run % 10; ++j) {
                const size_t at = Rand() % (size > 4 ? size - 4 : 1);
                buf[at] = 0; buf[at + 1] = 0; buf[at + 2] = 1; buf[at + 3] = (uint8_t)Rand();
            }
            break;
        }
        CLIENT t;
        ve_backend_fake_params fp;
        memset(&fp, 0, sizeof(fp));
        fp.fail_slice_every = Rand() % 4 == 0 ? 2u + Rand() % 6u : 0u;
        Open(&t, &fp, Rand() % 3 ? 0 : 32);
        t.fuzz = 1;
        t.nullDst = Rand() % 3 == 0;
        if (Rand() % 4 == 0) h264_mft_core_set_input_hint(t.core, 176, 144, 0, 0, buf, Rand() % 64);
        h264_mft_core_get_format(t.core, &t.fmt);
        Size(&t);
        size_t off = 0;
        const uint32_t maxChunk = Rand() % 2 ? 1u + Rand() % 64u : 1u + Rand() % 20000u;
        while (off < size) {
            size_t c = 1u + Rand() % maxChunk;
            if (c > size - off) c = size - off;
            const int64_t pts = Rand() % 3 ? (int64_t)off * 10 : H264_MFT_TIME_NONE;
            const int rc = Input(&t, buf + off, c, pts, Rand() % 2 ? D : H264_MFT_TIME_NONE, Rand() % 50 == 0, 0);
            if (rc == H264_MFT_ERR_UNSUPPORTED) unsupported++;
            if (rc < 0 && rc != -100) {
                h264_mft_core_flush(t.core);        /* what a pipeline would do after an error, at a seek */
            }
            off += c;
            const uint32_t act = Rand() % 200;
            if (act == 0) h264_mft_core_flush(t.core);
            else if (act == 1) Finish(&t);
            else if (act == 2) h264_mft_core_end_streaming(t.core);
            else if (act < 6) OutputLoop(&t);
        }
        Finish(&t);
        CHECK(t.deadlocks == 0 && t.badPattern == 0, "fuzz run %d: %d deadlocks, %d bad frames", run, t.deadlocks,
              t.badPattern);
        frames += t.n;
        errs += t.errors;
        for (int k = 0; k < t.n && k < MAXF; ++k) flagged += t.err[k];
        Close(&t);
        free(buf);
    }
    printf("fuzz: %d runs, %ld frames (%ld flagged), %ld errors returned (%d unsupported); %s\n", runs, frames, flagged,
           errs, unsupported, g_failures == before ? "no deadlock, every frame a whole pattern or flagged black" : "FAILED");
}

static void TestApi(void)
{
    ve_backend_fake_params fp;
    memset(&fp, 0, sizeof(fp));
    fp.fail_open = (uint32_t)VE_BACKEND_BUSY;
    CLIENT t;
    Open(&t, &fp, 0);
    h264_mft_frame f;
    CHECK(h264_mft_core_get_format(t.core, &t.fmt) == H264_MFT_NEED_MORE_INPUT, "format before anything");
    CHECK(h264_mft_core_process_output(t.core, NULL, 0, 0, &f) == H264_MFT_NEED_MORE_INPUT, "output from nothing");
    static const uint8_t junk[16] = { 0, 0, 1, 0x67 };
    CHECK(h264_mft_core_process_input(t.core, junk, sizeof(junk), 0, 0, 0, 0) == H264_MFT_ERR_BUSY, "busy");
    CHECK(h264_mft_core_process_input(t.core, junk, sizeof(junk), 0, 0, 0, 0) == H264_MFT_ERR_BUSY, "busy, not sticky");
    CHECK(h264_mft_core_process_input(t.core, NULL, 5, 0, 0, 0, 0) == H264_MFT_ERR_INVALID_ARG, "NULL data");
    CHECK(h264_mft_core_drain(t.core) == H264_MFT_OK, "drain of nothing");
    CHECK(h264_mft_core_process_output(t.core, NULL, 0, 0, &f) == H264_MFT_NEED_MORE_INPUT, "drained nothing");
    h264_mft_core_flush(t.core);
    h264_mft_core_end_streaming(t.core);
    Close(&t);
    printf("api edges: %s\n", g_failures ? "FAILED" : "ok");
}

int main(int argc, char **argv)
{
    int fuzzRuns = 2400;
    static STREAM streams[16];
    const char *names[16];
    int n = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--fuzz") && i + 1 < argc) {
            fuzzRuns = atoi(argv[++i]);
            continue;
        }
        if (n == 16) break;
        STREAM *s = &streams[n];
        uint8_t *d = ReadFile(argv[i], &s->size);
        if (!d) {
            printf("cannot read %s\n", argv[i]);
            return 2;
        }
        s->data = d;
        s->nAus = SplitAus(d, s->size, s->aus, MAXF);
        MakeRef(&s->ref, d, s->size, s->aus, s->nAus);
        names[n++] = argv[i];
    }
    if (n == 0) {
        printf("usage: test_h264_mft_core a.h264 ... [--fuzz runs]\n");
        return 2;
    }
    const char *seed = getenv("TEST_MFT_SEED");
    if (seed && strtoull(seed, NULL, 0)) g_rng = strtoull(seed, NULL, 0);
    TestApi();
    for (int i = 0; i < n; ++i) TestStream(names[i], &streams[i]);
    /* (g): hd + base + pyramid if given, else the first three */
    int pick[3] = { -1, -1, -1 };
    static const char *const want[3] = { "hd.h264", "base.h264", "pyramid.h264" };
    for (int w = 0; w < 3; ++w) {
        for (int i = 0; i < n; ++i) {
            const size_t ln = strlen(names[i]), lw = strlen(want[w]);
            if (ln >= lw && !strcmp(names[i] + ln - lw, want[w])) pick[w] = i;
        }
        if (pick[w] < 0) pick[w] = w < n ? w : 0;
    }
    static STREAM parts[3];
    for (int w = 0; w < 3; ++w) parts[w] = streams[pick[w]];
    TestConcat(parts, 3, "hd + base + pyramid");
    TestFuzz(streams, n, fuzzRuns);
    for (int i = 0; i < n; ++i) free((void *)streams[i].data);
    printf("%s: %d failure%s\n", g_failures ? "FAILED" : "PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}

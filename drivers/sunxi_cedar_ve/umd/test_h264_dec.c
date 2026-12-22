/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of sunxi_h264_dec.
 *
 *   cc -O1 -g -fsanitize=address,undefined -o test_h264_dec test_h264_dec.c sunxi_h264_dec.c sunxi_h264_dec_parse.c sunxi_h264_dec_dpb.c
 *   ./test_h264_dec a.h264 [b.h264 ...]
 *
 * For every stream:
 *  - a reference run (whole file in one piece) gives a trace: every slice's
 *    parameters with the slot numbers replaced by the order counts they
 *    stand for, and the output order. Runs with other chunkings, with
 *    feed_nal and end_of_au, with 1 and 3 extra slots and late releases,
 *    and two decoders interleaved, must give the same trace.
 *  - slot discipline, checked in the callbacks: a slot handed to
 *    decode_slice as the current picture is not referenced, not waiting for
 *    output and not held by the caller; every reference slot still holds
 *    the picture that was decoded into it; outputs come only from decoded
 *    pictures; with conforming streams the decoder never blocks while the
 *    caller holds no more than its extra slots.
 *  - robustness: truncated streams, single-byte corruptions and random
 *    chunk sizes (fixed seed). Only "no crash, no sanitizer report, no
 *    hang, slot discipline holds" is asked of those.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sunxi_h264_dec.h"

#define MAX_SLOTS ((int)SUNXI_VE_H264_MAX_FRAMES)

static int g_failures;

#define CHECK(cond, ...)                                                                \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            if (g_failures++ < 20) {                                                    \
                printf("FAILED %s:%d: %s: ", __FILE__, __LINE__, #cond);                \
                printf(__VA_ARGS__);                                                    \
                printf("\n");                                                           \
            }                                                                           \
        }                                                                               \
    } while (0)

/* ---- random numbers (fixed seed, same everywhere) ------------------------------------ */

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;

static uint32_t Rand(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 11);
}

/* ---- a run -------------------------------------------------------------------- */

typedef struct {
    int written;                /* a picture was decoded into it */
    int32_t top, bottom;        /* its order counts as the decoder keeps them (after an MMCO 5) */
    int awaiting;               /* decoded, not yet output */
    int held;                   /* output, not yet released */
    int heldAge;                /* feeds since it was output */
    uint32_t decodeIndex;
} SLOTVIEW;

typedef struct {
    sunxi_h264_dec *dec;
    int slots;                  /* from configure */
    int extra;
    int releaseAfter;           /* feeds an output picture is held */
    int strict;                 /* a conforming stream: blocking with few held slots is an error */
    int curSlot;
    SLOTVIEW v[MAX_SLOTS];
    int heldOrder[64], heldCount;
    uint64_t trace, outTrace;   /* FNV-1a over slices, and over outputs */
    int pictures, outputs, slices;
    int errors[8];
    int blocks, formatChanges;
    int dropped;                /* by no_output_of_prior_pics_flag */
    uint32_t dropSeen;          /* 1 + the picture whose drop was counted */
    int dropBudget;             /* dropped pictures this view still counts as waiting */
    int dropUnconfirmed;        /* counted as dropped at a configure, not yet reported by the decoder */
    int expectIdr;             /* after a flush: the next decoded picture is an IDR picture */
    sunxi_h264_format fmt;
    int configures;
} RUN;

static void HashTo(uint64_t *h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; ++i) *h = (*h ^ b[i]) * 0x100000001B3ull;
}

/* slices go into trace, outputs into outTrace: how the two interleave depends on the chunking */
#define Hash(r, p, n) HashTo(&(r)->trace, p, n)

static uint64_t Trace(const RUN *r)
{
    return r->trace ^ (r->outTrace * 0x9E3779B97F4A7C15ull);
}

static void ResetTrace(RUN *r)
{
    r->trace = r->outTrace = 0xCBF29CE484222325ull;
}

/*
 * An IDR picture with no_output_of_prior_pics_flag: the pictures still in
 * the DPB waiting for output are dropped (not those already queued for
 * output). Which ones this view cannot tell, so it allows that many slots
 * to be taken back while it still counts them as waiting.
 */
static void DropWaiting(RUN *r, uint32_t picture, uint32_t count)
{
    if (r->dropSeen == picture + 1u) return;        /* told at its first slice already */
    r->dropSeen = picture + 1u;
    const uint32_t early = count < (uint32_t)r->dropUnconfirmed ? count : (uint32_t)r->dropUnconfirmed;
    r->dropUnconfirmed -= (int)early;               /* seen at a configure before this report */
    count -= early;
    uint32_t n = 0;
    for (int i = 0; i < MAX_SLOTS; ++i) n += r->v[i].awaiting ? 1u : 0u;
    CHECK(count <= n, "picture %u dropped %u waiting pictures, only %u were waiting", picture, count, n);
    r->dropBudget += (int)count;
}

/* A slot that this view still counts as waiting comes back: only a dropped picture may. */
static void TakeBackDropped(RUN *r, int slot)
{
    if (!r->v[slot].awaiting || r->dropBudget == 0) return;
    r->v[slot].awaiting = 0;
    r->dropBudget--;
    r->dropped++;
}

static int CbConfigure(void *ctx, const sunxi_h264_format *f)
{
    RUN *r = (RUN *)ctx;
    for (int i = 0; i < MAX_SLOTS; ++i) {
        CHECK(!r->v[i].held, "configure while slot %d is held", i);
        /* only an IDR picture with no_output_of_prior_pics_flag, reported after this, may have dropped it */
        if (r->v[i].awaiting) {
            r->dropUnconfirmed++;
            r->dropped++;
        }
    }
    CHECK(f->slots <= MAX_SLOTS && f->slots == f->dpb_frames + 1u + f->extra_slots, "slots %u", f->slots);
    memset(r->v, 0, sizeof(r->v));
    r->slots = (int)f->slots;
    r->fmt = *f;
    r->configures++;
    return 0;
}

static int CbDecodeSlice(void *ctx, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes,
                         uint32_t headerBits, const sunxi_h264_slice_info *si)
{
    RUN *r = (RUN *)ctx;
    const int cur = p->CurrentFrame;
    r->slices++;
    CHECK(cur < r->slots, "current slot %d of %d", cur, r->slots);
    if (cur >= r->slots) return 0;
    CHECK(p->Frames[cur].LumaPhys != 0, "current slot %d not marked in use", cur);
    if (p->FirstSliceOfPicture) {
        r->curSlot = cur;
        if (si->dropped_outputs) DropWaiting(r, si->decode_index, si->dropped_outputs);
        TakeBackDropped(r, cur);
        CHECK(!r->v[cur].awaiting, "slot %d is current but its picture %u still waits for output", cur, r->v[cur].decodeIndex);
        CHECK(!r->v[cur].held, "slot %d is current but the caller has not released picture %u", cur, r->v[cur].decodeIndex);
    } else {
        CHECK(cur == r->curSlot, "slot changed within a picture: %d -> %d", r->curSlot, cur);
    }
    /* every other slot in use is a reference and must still hold what was decoded into it */
    for (int i = 0; i < MAX_SLOTS; ++i) {
        if (i == cur || p->Frames[i].LumaPhys == 0) continue;
        CHECK(i < r->slots, "reference slot %d beyond %d", i, r->slots);
        if (i >= r->slots) continue;
        CHECK(r->v[i].written, "reference slot %d was never decoded into", i);
        CHECK(p->Frames[i].TopFieldOrderCnt == r->v[i].top && p->Frames[i].BottomFieldOrderCnt == r->v[i].bottom,
              "reference slot %d: order %d/%d, but it holds %d/%d", i, p->Frames[i].TopFieldOrderCnt,
              p->Frames[i].BottomFieldOrderCnt, r->v[i].top, r->v[i].bottom);
    }
    const int num[2] = { p->NumRefIdxL0Active, p->NumRefIdxL1Active };
    for (int l = 0; l < 2; ++l) {
        CHECK(num[l] <= 32, "list %d of %d entries", l, num[l]);
        for (int i = 0; i < num[l] && i < 32; ++i) {
            const int s = p->RefList[l][i] >> 1;
            CHECK(s != cur, "list %d entry %d is the current slot %d", l, i, cur);
            CHECK(s < MAX_SLOTS && p->Frames[s].LumaPhys != 0, "list %d entry %d names empty slot %d", l, i, s);
        }
    }
    CHECK(headerBits <= nalBytes * 8u && nalBytes > 0 && nal != NULL, "header %u bits of %zu bytes", headerBits, nalBytes);

    /* the trace: the parameters without the slot numbers */
    SUNXI_VE_H264_PARAMS q = *p;
    int32_t refs[2][32], inUse[MAX_SLOTS];
    int nUse = 0;
    memset(refs, 0, sizeof(refs));
    for (int l = 0; l < 2; ++l) {
        for (int i = 0; i < num[l] && i < 32; ++i) {
            const int s = p->RefList[l][i] >> 1;
            refs[l][i] = s < MAX_SLOTS ? p->Frames[s].TopFieldOrderCnt : -1;
        }
    }
    for (int i = 0; i < MAX_SLOTS; ++i) if (p->Frames[i].LumaPhys) inUse[nUse++] = p->Frames[i].TopFieldOrderCnt;
    for (int i = 1; i < nUse; ++i) {                  /* sorted: the slots they are in do not matter */
        for (int j = i; j > 0 && inUse[j - 1] > inUse[j]; --j) {
            const int32_t t = inUse[j];
            inUse[j] = inUse[j - 1];
            inUse[j - 1] = t;
        }
    }
    memset(q.RefList, 0, sizeof(q.RefList));
    memset(q.Frames, 0, sizeof(q.Frames));
    q.CurrentFrame = 0;
    Hash(r, &q, sizeof(q));
    Hash(r, refs, sizeof(refs));
    Hash(r, inUse, (size_t)nUse * sizeof(int32_t));
    Hash(r, &headerBits, sizeof(headerBits));
    Hash(r, &nalBytes, sizeof(nalBytes));
    Hash(r, nal, nalBytes);
    Hash(r, si->ref_poc, sizeof(si->ref_poc));
    Hash(r, si->ref_long_term_idx, sizeof(si->ref_long_term_idx));
    return 0;
}

static int CbPictureDone(void *ctx, const sunxi_h264_picture_info *pi)
{
    RUN *r = (RUN *)ctx;
    /* a picture of which no slice reached the back end (all dropped) must say it has errors */
    CHECK(pi->slices == 0 ? pi->error == 1 : (int)pi->slot == r->curSlot, "picture done in slot %u, decoded in %d",
          pi->slot, r->curSlot);
    if (pi->slot >= MAX_SLOTS) return 0;
    CHECK(!r->expectIdr || pi->idr, "picture %u decoded after a flush is no IDR picture", pi->decode_index);
    if (pi->dropped_outputs) DropWaiting(r, pi->decode_index, pi->dropped_outputs);
    r->expectIdr = 0;
    SLOTVIEW *v = &r->v[pi->slot];
    if (pi->slices == 0) {                  /* none of its slices reached decode_slice: check its slot here */
        TakeBackDropped(r, (int)pi->slot);
        CHECK(!v->awaiting && !v->held, "slot %u of picture %u still in use", pi->slot, pi->decode_index);
    }
    int32_t t = pi->top_poc, b = pi->bottom_poc;
    if (pi->mmco5) {
        const int32_t m = t < b ? t : b;
        t -= m;
        b -= m;
    }
    v->written = 1;
    v->top = t;
    v->bottom = b;
    v->awaiting = 1;
    v->decodeIndex = pi->decode_index;
    r->pictures++;
    return 0;
}

static void ReleaseOldest(RUN *r)
{
    if (r->heldCount == 0) return;
    const int s = r->heldOrder[0];
    memmove(r->heldOrder, r->heldOrder + 1, (size_t)(r->heldCount - 1) * sizeof(int));
    r->heldCount--;
    r->v[s].held = 0;
    CHECK(sunxi_h264_dec_release(r->dec, (uint32_t)s) == SUNXI_H264_OK, "release of slot %d", s);
}

static int TakeOutputs(RUN *r)
{
    sunxi_h264_output o;
    int taken = 0;
    while (sunxi_h264_dec_get_output(r->dec, &o) == SUNXI_H264_OK) {
        taken++;
        CHECK(o.slot < (uint32_t)r->slots, "output slot %u", o.slot);
        if (o.slot >= MAX_SLOTS) continue;
        SLOTVIEW *v = &r->v[o.slot];
        CHECK(v->awaiting && !v->held, "output of slot %u that is not waiting", o.slot);
        CHECK(o.decode_index == v->decodeIndex, "output slot %u: picture %u, decoded %u", o.slot, o.decode_index, v->decodeIndex);
        CHECK(o.display_index == (uint32_t)r->outputs, "display index %u, expected %d", o.display_index, r->outputs);
        v->awaiting = 0;
        v->held = 1;
        v->heldAge = 0;
        r->outputs++;
        const int32_t rec[2] = { o.poc, (int32_t)o.error };
        HashTo(&r->outTrace, rec, sizeof(rec));
        if (r->heldCount < 64) r->heldOrder[r->heldCount++] = (int)o.slot;
        else ReleaseOldest(r);
        if (r->releaseAfter == 0) ReleaseOldest(r);
    }
    return taken;
}

/* After a feed: age what is held, release what is old enough. */
static void AgeHeld(RUN *r)
{
    for (int i = 0; i < r->heldCount; ++i) r->v[r->heldOrder[i]].heldAge++;
    while (r->heldCount > 0 && r->v[r->heldOrder[0]].heldAge > r->releaseAfter) ReleaseOldest(r);
}

/* Handles what feed or drain returned until the decoder is done with its input. */
static void Settle(RUN *r, int rc, int draining)
{
    for (int guard = 0; rc != SUNXI_H264_OK; ++guard) {
        CHECK(guard < 100000, "the decoder does not make progress (%s)", sunxi_h264_status_text(rc));
        if (guard >= 100000) return;
        if (rc == SUNXI_H264_BLOCKED) {
            /* the caller's share: pictures it holds, and those queued for it (taken now) */
            r->blocks++;
            const int heldBefore = r->heldCount;
            const int taken = TakeOutputs(r);
            if (r->strict) {
                CHECK(heldBefore + taken > r->extra, "blocked while the caller has only %d + %d of %d extra slots",
                      heldBefore, taken, r->extra);
            }
            if (taken == 0) {
                int waiting = 0;
                for (int i = 0; i < (int)MAX_SLOTS; ++i) waiting += r->v[i].awaiting;
                CHECK(r->heldCount > 0, "blocked, and the caller holds nothing (%d pictures wait)", waiting);
                if (r->heldCount == 0) return;
                ReleaseOldest(r);
            } else if (r->heldCount > 0) {
                ReleaseOldest(r);
            }
        } else if (rc == SUNXI_H264_FORMAT_CHANGE) {
            /* everything back; then the decoder must go on (configure checks that nothing is in use) */
            r->formatChanges++;
            TakeOutputs(r);
            while (r->heldCount) ReleaseOldest(r);
        } else if (rc == SUNXI_H264_STOPPED) {
            return;
        } else if (rc < 0) {
            r->errors[-rc]++;
            CHECK(rc != SUNXI_H264_ERR_INVALID_ARG && rc != SUNXI_H264_ERR_NO_MEMORY && rc != SUNXI_H264_ERR_BACKEND,
                  "feed: %s", sunxi_h264_status_text(rc));
            if (rc == SUNXI_H264_ERR_INVALID_ARG) return;
        }
        rc = draining ? sunxi_h264_dec_drain(r->dec) : sunxi_h264_dec_feed(r->dec, NULL, 0, 0);
    }
}

static int StartRun(RUN *r, int extra, int releaseAfter, int strict)
{
    memset(r, 0, sizeof(*r));
    ResetTrace(r);
    r->extra = extra;
    r->releaseAfter = releaseAfter;
    r->strict = strict;
    r->curSlot = -1;
    sunxi_h264_dec_params prm;
    sunxi_h264_dec_default_params(&prm);
    prm.extra_slots = (uint32_t)extra;
    prm.callbacks.configure = CbConfigure;
    prm.callbacks.decode_slice = CbDecodeSlice;
    prm.callbacks.picture_done = CbPictureDone;
    prm.callback_ctx = r;
    const int rc = sunxi_h264_dec_create(&prm, &r->dec);
    CHECK(rc == SUNXI_H264_OK, "create: %d", rc);
    return rc;
}

static void FeedChunk(RUN *r, const uint8_t *p, size_t n, uint64_t tag)
{
    Settle(r, sunxi_h264_dec_feed(r->dec, p, n, tag), 0);
    TakeOutputs(r);
    AgeHeld(r);
}

static void EndRun(RUN *r)
{
    Settle(r, sunxi_h264_dec_drain(r->dec), 1);
    TakeOutputs(r);
    while (r->heldCount) ReleaseOldest(r);
    int waiting = 0;
    for (int i = 0; i < MAX_SLOTS; ++i) waiting += r->v[i].awaiting;
    CHECK(waiting == r->dropBudget, "%d pictures never output after drain, %d of them dropped", waiting, r->dropBudget);
    CHECK(r->dropUnconfirmed == 0, "%d pictures gone at a configure without a report", r->dropUnconfirmed);
    r->dropped += r->dropBudget;
    r->dropBudget = 0;
    CHECK(r->outputs + r->dropped == r->pictures, "%d pictures decoded, %d output, %d dropped", r->pictures, r->outputs,
          r->dropped);
    sunxi_h264_dec_destroy(r->dec);
    r->dec = NULL;
}

/* chunk sizes: 0 = whole file; > 0 fixed; < 0 random up to -chunk */
static void RunChunks(RUN *r, const uint8_t *data, size_t size, long chunk)
{
    size_t off = 0;
    while (off < size) {
        size_t n = chunk == 0 ? size : chunk > 0 ? (size_t)chunk : 1u + Rand() % (uint32_t)(-chunk);
        if (Rand() % 8 == 0 && chunk < 0) n = 1u + Rand() % 4u;    /* now and then a tiny one */
        if (n > size - off) n = size - off;
        FeedChunk(r, data + off, n, off);
        off += n;
    }
}

/* NAL units one at a time through feed_nal, and end_of_au before each new picture. */
static void RunNals(RUN *r, const uint8_t *data, size_t size)
{
    size_t i = 0, start = (size_t)-1;
    for (;;) {
        size_t sc = i;
        while (sc + 3 <= size && !(data[sc] == 0 && data[sc + 1] == 0 && data[sc + 2] == 1)) sc++;
        const int found = sc + 3 <= size;
        if (start != (size_t)-1) {
            size_t end = found ? sc : size;
            while (end > start && data[end - 1] == 0) end--;
            if (end > start) {
                Settle(r, sunxi_h264_dec_feed_nal(r->dec, data + start, end - start, start), 0);
                TakeOutputs(r);
                AgeHeld(r);
                /* the next NAL unit a slice with first_mb_in_slice 0 or a delimiter: this access unit is complete */
                if (found && sc + 4 < size) {
                    const int t = data[sc + 3] & 0x1F;
                    if (((t == 1 || t == 5) && (data[sc + 4] & 0x80)) || t == 9 || t == 7) {
                        Settle(r, sunxi_h264_dec_end_of_au(r->dec), 0);
                        TakeOutputs(r);
                    }
                }
            }
        }
        if (!found) break;
        start = sc + 3;
        i = start;
    }
}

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

static void TestStream(const char *name)
{
    size_t size = 0;
    uint8_t *data = ReadFile(name, &size);
    if (!data) {
        printf("%s: cannot read\n", name);
        g_failures++;
        return;
    }
    const int failuresBefore = g_failures;
    RUN r;

    /* reference */
    StartRun(&r, 1, 0, 1);
    RunChunks(&r, data, size, 0);
    sunxi_h264_format fmt;
    CHECK(sunxi_h264_dec_get_format(r.dec, &fmt) == SUNXI_H264_OK, "no format");
    CHECK(sunxi_h264_dec_format_changed(r.dec) == 1 && sunxi_h264_dec_format_changed(r.dec) == 0, "format_changed");
    EndRun(&r);
    const uint64_t ref = Trace(&r);
    const int refPictures = r.pictures;
    printf("%s: %d pictures, %ux%u (coded %ux%u), profile %u level %u, %u/%u fps, SAR %u:%u, DPB %u, reorder %u\n",
           name, refPictures, fmt.width, fmt.height, fmt.coded_width, fmt.coded_height, fmt.profile_idc, fmt.level_idc,
           fmt.fps_num, fmt.fps_den, fmt.sar_num, fmt.sar_den, fmt.dpb_frames, fmt.num_reorder_frames);

    /* the same with other chunkings, extra slots and late releases */
    static const struct { int extra, after; long chunk; const char *what; } kRuns[] = {
        { 1, 0, 65536 - 13, "64 KiB - 13 chunks" },
        { 1, 1, -4096, "random chunks, extra 1, release after 1 feed" },
        { 1, 3, -200, "small random chunks, extra 1, release after 3 feeds" },
        { 3, 3, -4096, "random chunks, extra 3, release after 3 feeds" },
        { 3, 8, -700, "random chunks, extra 3, release after 8 feeds" },
        { 3, 0, 1, "1-byte chunks, extra 3" },
        { 0, 0, -9000, "random chunks, extra 0" },
    };
    for (size_t k = 0; k < sizeof(kRuns) / sizeof(kRuns[0]); ++k) {
        StartRun(&r, kRuns[k].extra, kRuns[k].after, 1);
        RunChunks(&r, data, size, kRuns[k].chunk);
        const int blocks = r.blocks;
        EndRun(&r);
        const uint64_t t = Trace(&r);
        CHECK(t == ref && r.pictures == refPictures, "%s: trace differs (%d pictures)", kRuns[k].what, r.pictures);
        printf("  %-52s same trace: %s, %d blocks, %d configures\n", kRuns[k].what, t == ref ? "yes" : "NO", blocks,
               r.configures);
    }
    StartRun(&r, 1, 2, 1);
    RunNals(&r, data, size);
    EndRun(&r);
    CHECK(Trace(&r) == ref, "feed_nal / end_of_au: trace differs");
    printf("  %-52s same trace: %s\n", "feed_nal + end_of_au, release after 2", Trace(&r) == ref ? "yes" : "NO");

    /* flush in the middle, then the whole stream again: the second pass decodes as the first */
    StartRun(&r, 1, 0, 1);
    RunChunks(&r, data, size / 2, 3000);
    sunxi_h264_dec_flush(r.dec);
    for (int i = 0; i < MAX_SLOTS; ++i) r.v[i].awaiting = 0;    /* dropped by the flush */
    r.expectIdr = 1;
    const int before = r.pictures;
    r.pictures = r.outputs;
    const int p0 = r.pictures;
    RunChunks(&r, data + size / 2, size - size / 2, 3000);      /* decodes nothing before an IDR picture */
    Settle(&r, sunxi_h264_dec_drain(r.dec), 1);
    TakeOutputs(&r);
    const int afterHalf = r.pictures - p0;
    ResetTrace(&r);
    r.pictures = r.outputs;
    const int out0 = r.outputs;
    sunxi_h264_dec_flush(r.dec);
    r.expectIdr = 1;
    RunChunks(&r, data, size, 3000);
    Settle(&r, sunxi_h264_dec_drain(r.dec), 1);
    TakeOutputs(&r);
    CHECK(r.outputs - out0 == refPictures, "flush: %d output after it", r.outputs - out0);
    CHECK(Trace(&r) == ref, "flush: second pass differs");
    printf("  %-52s same trace: %s (%d pictures before the flush, %d decoded from the second half)\n",
           "flush, then the stream again", Trace(&r) == ref ? "yes" : "NO", before, afterHalf);
    EndRun(&r);

    printf("  slot discipline and traces: %s\n", g_failures == failuresBefore ? "ok" : "FAILED");
    free(data);
}

/* Two decoders at once, fed in turn: each must give its own reference trace. */
static void TestTwo(const char *a, const char *b)
{
    size_t na = 0, nb = 0;
    uint8_t *da = ReadFile(a, &na), *db = ReadFile(b, &nb);
    if (!da || !db) return;
    RUN ra, rb;
    uint64_t refA, refB;
    StartRun(&ra, 1, 0, 1);
    RunChunks(&ra, da, na, 0);
    EndRun(&ra);
    refA = Trace(&ra);
    StartRun(&rb, 1, 0, 1);
    RunChunks(&rb, db, nb, 0);
    EndRun(&rb);
    refB = Trace(&rb);
    StartRun(&ra, 2, 1, 1);
    StartRun(&rb, 1, 2, 1);
    size_t oa = 0, ob = 0;
    while (oa < na || ob < nb) {
        size_t n = 1 + Rand() % 3000;
        if (oa < na) {
            if (n > na - oa) n = na - oa;
            FeedChunk(&ra, da + oa, n, oa);
            oa += n;
        }
        n = 1 + Rand() % 3000;
        if (ob < nb) {
            if (n > nb - ob) n = nb - ob;
            FeedChunk(&rb, db + ob, n, ob);
            ob += n;
        }
    }
    EndRun(&ra);
    EndRun(&rb);
    const int same = Trace(&ra) == refA && Trace(&rb) == refB;
    CHECK(same, "two decoders interleaved");
    printf("two decoders interleaved (%s, %s): %s\n", a, b, same ? "same traces" : "DIFFERENT");
    free(da);
    free(db);
}

/* Broken input: only safety is asked. */
static void TestBroken(const char *name)
{
    size_t size = 0;
    uint8_t *data = ReadFile(name, &size);
    if (!data) return;
    const int failuresBefore = g_failures;
    uint8_t *buf = (uint8_t *)malloc(size);
    int errors[8] = { 0 }, runs = 0, pictures = 0;
    RUN r;

    for (int k = 1; k <= 20; ++k) {                 /* truncated */
        const size_t cut = k == 20 ? size - 1 : (size_t)((uint64_t)size * (uint64_t)k / 20u) - (k % 3);
        StartRun(&r, 1 + k % 3, k % 4, 0);
        RunChunks(&r, data, cut, -5000);
        EndRun(&r);
        for (int e = 0; e < 8; ++e) errors[e] += r.errors[e];
        pictures += r.pictures;
        runs++;
    }
    for (int k = 0; k < 200; ++k) {                 /* one byte changed */
        memcpy(buf, data, size);
        const size_t at = k < 20 ? Rand() % (size < 200 ? size : 200) : Rand() % size;  /* some in the headers */
        uint8_t v = (uint8_t)Rand();
        if (v == buf[at]) v ^= 0x55;
        buf[at] = v;
        StartRun(&r, k % 4, k % 5, 0);
        RunChunks(&r, buf, size, -(long)(1 + Rand() % 30000));
        EndRun(&r);
        for (int e = 0; e < 8; ++e) errors[e] += r.errors[e];
        pictures += r.pictures;
        runs++;
    }
    size_t starts[4096], nStarts = 0;               /* one byte changed in the headers of a NAL unit */
    for (size_t i = 0; i + 3 < size && nStarts < 4096; ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) starts[nStarts++] = i + 3;
    }
    for (int k = 0; k < 200 && nStarts > 0; ++k) {
        memcpy(buf, data, size);
        for (int j = 0; j < 1 + k % 3; ++j) {
            const size_t at = starts[Rand() % nStarts] + Rand() % 12u;
            if (at < size) buf[at] ^= (uint8_t)(1u << (Rand() % 8u));
        }
        StartRun(&r, k % 4, k % 3, 0);
        RunChunks(&r, buf, size, -(long)(1 + Rand() % 20000));
        EndRun(&r);
        for (int e = 0; e < 8; ++e) errors[e] += r.errors[e];
        pictures += r.pictures;
        runs++;
    }
    for (int k = 0; k < 10; ++k) {                  /* many bytes changed */
        memcpy(buf, data, size);
        for (int j = 0; j < 50; ++j) buf[Rand() % size] = (uint8_t)Rand();
        StartRun(&r, 1, 1, 0);
        RunChunks(&r, buf, size, -3000);
        EndRun(&r);
        for (int e = 0; e < 8; ++e) errors[e] += r.errors[e];
        pictures += r.pictures;
        runs++;
    }
    printf("%s: %d broken runs, %d pictures; errors: corrupt %d, unsupported %d; %s\n", name, runs, pictures,
           errors[-SUNXI_H264_ERR_CORRUPT], errors[-SUNXI_H264_ERR_UNSUPPORTED],
           g_failures == failuresBefore ? "slot discipline ok" : "FAILED");
    free(buf);
    free(data);
}

/* API edges */
static void TestApi(void)
{
    sunxi_h264_dec *d = NULL;
    sunxi_h264_dec_params prm;
    sunxi_h264_dec_default_params(&prm);
    prm.extra_slots = 17;
    CHECK(sunxi_h264_dec_create(&prm, &d) == SUNXI_H264_ERR_INVALID_ARG, "17 extra slots accepted");
    CHECK(sunxi_h264_dec_create(NULL, &d) == SUNXI_H264_OK, "create with defaults");
    sunxi_h264_output o;
    sunxi_h264_format f;
    CHECK(sunxi_h264_dec_get_output(d, &o) == SUNXI_H264_NEED_MORE_DATA, "output from nothing");
    CHECK(sunxi_h264_dec_get_format(d, &f) == SUNXI_H264_NEED_MORE_DATA, "format from nothing");
    CHECK(sunxi_h264_dec_release(d, 0) == SUNXI_H264_ERR_INVALID_ARG, "release of a slot not held");
    CHECK(sunxi_h264_dec_release(d, 1000) == SUNXI_H264_ERR_INVALID_ARG, "release of slot 1000");
    CHECK(sunxi_h264_dec_feed(d, NULL, 5, 0) == SUNXI_H264_ERR_INVALID_ARG, "NULL data");
    CHECK(sunxi_h264_dec_feed(d, NULL, 0, 0) == SUNXI_H264_OK, "empty feed");
    static const uint8_t junk[] = { 0, 0, 1, 0x67, 0xFF, 0xFF, 0, 0, 1, 0x65, 0x88, 0, 0, 0 };
    const int rc = sunxi_h264_dec_feed(d, junk, sizeof(junk), 0);
    CHECK(rc == SUNXI_H264_ERR_CORRUPT, "broken SPS: %d", rc);
    CHECK(strlen(sunxi_h264_dec_error_text(d)) > 0, "no error text");
    CHECK(sunxi_h264_dec_drain(d) == SUNXI_H264_ERR_CORRUPT || sunxi_h264_dec_drain(d) == SUNXI_H264_OK, "drain");
    sunxi_h264_dec_flush(d);
    sunxi_h264_dec_destroy(d);
    sunxi_h264_dec_destroy(NULL);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: test_h264_dec stream.h264 ...\n");
        return 2;
    }
    const char *seed = getenv("TEST_H264_SEED");    /* another fixed seed, for longer runs */
    if (seed && strtoull(seed, NULL, 0) != 0) g_rng = strtoull(seed, NULL, 0);
    TestApi();
    for (int i = 1; i < argc; ++i) TestStream(argv[i]);
    if (argc > 2) TestTwo(argv[1], argv[argc - 1]);
    for (int i = 1; i < argc; ++i) TestBroken(argv[i]);
    printf("%s: %d failure%s\n", g_failures ? "FAILED" : "PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}

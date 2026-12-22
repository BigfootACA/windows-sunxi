/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * h264_mft_core: sunxi_h264_dec + ve_backend for a synchronous MFT.
 *
 * Decisions (where the MFT contract leaves a choice):
 *
 *  - Back-pressure. The core keeps one decoded picture "in hand" (taken
 *    from the library with get_output, its slot held: the library's one
 *    extra slot). Input is refused while a picture is in hand, while the
 *    library is BLOCKED or has a FORMAT_CHANGE pending (input kept, it
 *    resumes inside process_output once the outputs are taken), and while
 *    a drain runs. Since the core holds no slot while the library decodes,
 *    BLOCKED and FORMAT_CHANGE always come with a picture in the output
 *    queue, so "not accepting" always means "output available", and
 *    NEED_MORE_INPUT always means "input accepted": the synchronous MFT
 *    loop cannot deadlock.
 *  - Format changes are decided per output picture: when the visible size,
 *    the sample aspect ratio or a colour field (range, primaries, transfer,
 *    matrix) of the picture in hand differs from the format announced
 *    last, process_output reports FORMAT_CHANGED before that picture and
 *    delivers it on the next call. The frame rate does not count (the
 *    times carry it). The first picture is checked against the input hint,
 *    so a stream whose VUI signals colour gets one change at its start;
 *    that is how the colour reaches the output type.
 *  - Timestamps: every process_input gets a sequence number, the library's
 *    tag. The first picture in decoding order whose first slice starts in
 *    an input takes that input's time; later pictures of the same input
 *    and pictures of inputs without a time get the previous output's time
 *    plus one frame duration (from the input's duration, else the hint's
 *    or the VUI's frame rate, else 30 fps).
 *  - Decode errors: the picture is output with decode_error set; the
 *    library already dropped what it could not use and skips to the next
 *    IDR picture where needed. 16 pictures in a row of which every slice
 *    failed make the device error sticky (a dead engine or device).
 *  - Unsupported streams (field pictures, gaps in frame_num, more slots
 *    than the engine has, ...): fatal only if no picture of the stream was
 *    decoded yet; later they count as broken data (a broadcast stream may
 *    switch to field coding for a while; the library resumes at the next
 *    IDR picture it can decode).
 *  - Resolution change mid-stream: the library outputs every earlier
 *    picture first (FORMAT_CHANGE), the core passes them on, then the
 *    back end is configured anew, then the first new picture brings
 *    FORMAT_CHANGED. Nothing is lost.
 *  - Flush in any state: the picture in hand is released, the library
 *    flushed (input, references, waiting pictures), a pending drain or
 *    resume forgotten, sticky errors cleared; the next output picture
 *    carries discontinuity. Configuration and parameter sets stay.
 *  - Drain, then more input: allowed; references are kept by the library
 *    so a stream that goes on decodes on.
 *  - The device is opened at the first input (not at creation), closed by
 *    end_streaming and destroy. After a reopen the last configuration is
 *    sent again before any slice, because the driver's pool belongs to the
 *    device and someone else may have configured it meanwhile.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "h264_mft_core.h"
#include "../umd/sunxi_h264_dec.h"

#define MAX_SLOTS ((int)SUNXI_VE_H264_MAX_FRAMES)
#define TAG_MAX 65536u                  /* inputs whose time is remembered before a picture claims one */
#define BAD_RUN_FATAL 16u
#define LOG_EVERY 64u

enum { RESUME_NONE = 0, RESUME_FEED = 1, RESUME_DRAIN = 2 };

typedef struct {
    uint64_t seq;
    int64_t pts, duration;
} TAGENT;

typedef struct {
    int64_t pts, duration;              /* claimed from its input, or NONE */
    uint64_t seq;
} PICINFO;

struct h264_mft_core {
    ve_backend *be;
    sunxi_h264_dec *dec;
    h264_mft_log_fn log;
    void *logCtx;

    int deviceOpen;
    int haveLastConfig;
    ve_backend_config lastConfig;

    uint32_t hintW, hintH, hintFpsNum, hintFpsDen;
    uint8_t *seqHdr;
    size_t seqHdrBytes;
    int seqHdrPending;

    int fatal;                          /* sticky h264_mft_status < 0, or 0 */
    int resume;
    int pendingEau;
    int draining;
    int haveLook, lookChecked;
    sunxi_h264_output look;
    h264_mft_format announced;

    uint64_t nextSeq;
    TAGENT *tags;
    size_t tagHead, tagCount, tagCap;
    PICINFO pic[SUNXI_VE_H264_MAX_FRAMES];
    int pendingDisc;
    uint64_t discSeq;
    int64_t lastPts;

    uint64_t picturesSinceReset;
    uint32_t badRun;
    uint32_t displayIndex;

    h264_mft_stats st;
    uint64_t winStart;
    double winDecodeMs, winReadMs;
    uint64_t winPictures, winErrors;
    uint32_t loggedCorrupt, loggedSlices, loggedRead;
    char err[384];
};

/* ---- small things ----------------------------------------------------------------- */

static double NowMs(void)
{
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void Log(h264_mft_core *c, const char *fmt, ...)
{
    if (!c->log) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    c->log(c->logCtx, line);
}

/* first 8, then every 100th */
static int LogThis(uint32_t *counter)
{
    const uint32_t n = (*counter)++;
    return n < 8u || n % 100u == 0u;
}

static int SetFatal(h264_mft_core *c, int status, const char *why)
{
    c->fatal = status;
    snprintf(c->err, sizeof(c->err), "%s", why);
    Log(c, "error: %s (%s); refusing the stream until a flush or a new input type", why, h264_mft_status_text(status));
    return status;
}

static int MapBackend(int rc)
{
    switch (rc) {
    case VE_BACKEND_OK: return H264_MFT_OK;
    case VE_BACKEND_BUSY: return H264_MFT_ERR_BUSY;
    case VE_BACKEND_ACCESS_DENIED: return H264_MFT_ERR_ACCESS_DENIED;
    case VE_BACKEND_NO_MEMORY: return H264_MFT_ERR_NO_MEMORY;
    case VE_BACKEND_UNSUPPORTED: return H264_MFT_ERR_UNSUPPORTED;
    default: return H264_MFT_ERR_DEVICE;
    }
}

static int64_t FrameDuration(const h264_mft_core *c)
{
    if (c->hintFpsNum && c->hintFpsDen) return (int64_t)(10000000ull * c->hintFpsDen / c->hintFpsNum);
    sunxi_h264_format f;
    if (c->dec && sunxi_h264_dec_get_format(c->dec, &f) == SUNXI_H264_OK && f.fps_num && f.fps_den) {
        return (int64_t)(10000000ull * f.fps_den / f.fps_num);
    }
    return 333333;
}

/* ---- input times ------------------------------------------------------------------ */

static void TagsClear(h264_mft_core *c)
{
    c->tagHead = c->tagCount = 0;
}

static void TagPop(h264_mft_core *c)
{
    c->tagHead = (c->tagHead + 1) % c->tagCap;
    c->tagCount--;
}

static int TagPush(h264_mft_core *c, uint64_t seq, int64_t pts, int64_t duration)
{
    if (c->tagCount == c->tagCap) {
        if (c->tagCap >= TAG_MAX) {
            TagPop(c);              /* the oldest is forgotten: its picture, if any, gets a made-up time */
        } else {
            const size_t cap = c->tagCap ? c->tagCap * 2 : 64;
            TAGENT *n = (TAGENT *)malloc(cap * sizeof(TAGENT));
            if (!n) return -1;
            for (size_t i = 0; i < c->tagCount; ++i) n[i] = c->tags[(c->tagHead + i) % c->tagCap];
            free(c->tags);
            c->tags = n;
            c->tagCap = cap;
            c->tagHead = 0;
        }
    }
    TAGENT *e = &c->tags[(c->tagHead + c->tagCount) % c->tagCap];
    e->seq = seq;
    e->pts = pts;
    e->duration = duration;
    c->tagCount++;
    return 0;
}

/* A picture whose first slice started in input `tag` was decoded (decoding order: tags never go down). */
static void TagClaim(h264_mft_core *c, uint64_t tag, PICINFO *pi)
{
    pi->pts = pi->duration = H264_MFT_TIME_NONE;
    pi->seq = tag;
    while (c->tagCount && c->tags[c->tagHead].seq < tag) TagPop(c);
    if (c->tagCount && c->tags[c->tagHead].seq == tag) {
        pi->pts = c->tags[c->tagHead].pts;
        pi->duration = c->tags[c->tagHead].duration;
        TagPop(c);                  /* the next picture of this input gets a made-up time */
    }
}

/* ---- the library's callbacks -------------------------------------------------------- */

static int CbConfigure(void *ctx, const sunxi_h264_format *f)
{
    h264_mft_core *c = (h264_mft_core *)ctx;
    if (!c->deviceOpen) {
        SetFatal(c, H264_MFT_ERR_DEVICE, "configure without an open device");
        return -1;
    }
    ve_backend_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.width_mbs = f->width_mbs;
    cfg.height_map_units = f->height_map_units;
    cfg.frame_mbs_only = f->frame_mbs_only;
    cfg.direct_8x8_inference = f->direct_8x8_inference;
    cfg.slots = f->slots;
    cfg.frame_bytes = f->frame_bytes;
    const int rc = ve_backend_configure(c->be, &cfg);
    if (rc != VE_BACKEND_OK) {
        char why[384];
        snprintf(why, sizeof(why), "configure %ux%u (%u slots): %s", f->coded_width, f->coded_height, f->slots,
                 ve_backend_error_text(c->be));
        SetFatal(c, MapBackend(rc), why);
        c->haveLastConfig = 0;
        return -1;
    }
    c->lastConfig = cfg;
    c->haveLastConfig = 1;
    c->st.configures++;
    Log(c, "configured: %ux%u visible (coded %ux%u%s), profile %u level %u, %u slots (DPB %u%s, reorder %u), "
           "engine 0x%llx, quirks 0x%x%s",
        f->width, f->height, f->coded_width, f->coded_height, f->frame_mbs_only ? "" : ", MBAFF", f->profile_idc,
        f->level_idc, f->slots, f->dpb_frames, f->dpb_capped ? " lowered" : "", f->num_reorder_frames,
        (unsigned long long)cfg.ip_version, cfg.quirks_in_effect,
        cfg.ip_version == 0 ? "; warning: the engine did not answer when the driver started" : "");
    return 0;
}

static int CbDecodeSlice(void *ctx, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes,
                         uint32_t headerBits, const sunxi_h264_slice_info *si)
{
    h264_mft_core *c = (h264_mft_core *)ctx;
    ve_slice_result r;
    const int rc = ve_backend_decode_slice(c->be, p, nal, nalBytes, headerBits, &r);
    c->st.slices++;
    c->st.decode_ms += r.ms;
    c->winDecodeMs += r.ms;
    if (rc != VE_BACKEND_OK) {
        c->st.failed_slices++;
        if (LogThis(&c->loggedSlices)) {
            Log(c, "picture %u slice %u (first_mb %u) failed: %s", si->decode_index, si->slice_index, si->first_mb,
                ve_backend_error_text(c->be));
        }
        return -1;
    }
    return 0;
}

static int CbPictureDone(void *ctx, const sunxi_h264_picture_info *pi)
{
    h264_mft_core *c = (h264_mft_core *)ctx;
    if (pi->slot < SUNXI_VE_H264_MAX_FRAMES) TagClaim(c, pi->tag, &c->pic[pi->slot]);
    c->st.pictures++;
    c->winPictures++;
    c->picturesSinceReset++;
    if (pi->slices > 0 && pi->failed_slices == pi->slices) {
        if (++c->badRun >= BAD_RUN_FATAL && !c->fatal) {
            char why[384];
            snprintf(why, sizeof(why), "%u pictures in a row failed in every slice; last: %s", c->badRun,
                     ve_backend_error_text(c->be));
            SetFatal(c, H264_MFT_ERR_DEVICE, why);
        }
    } else {
        c->badRun = 0;
    }
    return 0;
}

/* ---- running the library ---------------------------------------------------------- */

/*
 * What feed / drain / end_of_au returned, until the library has used its
 * input or waits for outputs to be taken. 0, or a fatal status.
 */
static int Run(h264_mft_core *c, int rc)
{
    for (unsigned guard = 0;; ++guard) {
        if (c->fatal) return c->fatal;
        if (guard > 1000000u) return SetFatal(c, H264_MFT_ERR_DEVICE, "the decoder makes no progress");
        if (rc == SUNXI_H264_OK) {
            if (c->resume == RESUME_DRAIN) {
                c->resume = RESUME_NONE;
                return 0;
            }
            if (c->pendingEau) {
                c->pendingEau = 0;
                c->resume = RESUME_FEED;
                rc = sunxi_h264_dec_end_of_au(c->dec);
                continue;
            }
            c->resume = RESUME_NONE;
            return 0;
        }
        if (rc == SUNXI_H264_BLOCKED || rc == SUNXI_H264_FORMAT_CHANGE) {
            if (c->resume == RESUME_NONE) c->resume = RESUME_FEED;
            return 0;                   /* the outputs go first; process_output resumes */
        }
        if (rc == SUNXI_H264_STOPPED) {     /* never asked for; treat as done */
            c->resume = RESUME_NONE;
            return 0;
        }
        switch (rc) {
        case SUNXI_H264_ERR_CORRUPT:
            c->st.corrupt++;
            if (LogThis(&c->loggedCorrupt)) Log(c, "broken data: %s", sunxi_h264_dec_error_text(c->dec));
            break;
        case SUNXI_H264_ERR_UNSUPPORTED:
            c->st.unsupported++;
            if (c->picturesSinceReset == 0) {
                char why[384];
                snprintf(why, sizeof(why), "stream not supported: %s", sunxi_h264_dec_error_text(c->dec));
                return SetFatal(c, H264_MFT_ERR_UNSUPPORTED, why);
            }
            if (LogThis(&c->loggedCorrupt)) {
                Log(c, "not handled, skipped to the next IDR picture: %s", sunxi_h264_dec_error_text(c->dec));
            }
            break;
        case SUNXI_H264_ERR_BACKEND:
            break;                      /* a slice: counted in the callback (a failed configure set fatal) */
        case SUNXI_H264_ERR_NO_MEMORY:
            return SetFatal(c, H264_MFT_ERR_NO_MEMORY, "out of memory in the decoder");
        default:
            return SetFatal(c, H264_MFT_ERR_INVALID_ARG, sunxi_h264_dec_error_text(c->dec));
        }
        rc = c->resume == RESUME_DRAIN ? sunxi_h264_dec_drain(c->dec) : sunxi_h264_dec_feed(c->dec, NULL, 0, 0);
    }
}

static void PullLook(h264_mft_core *c)
{
    if (c->haveLook || !c->dec) return;
    if (sunxi_h264_dec_get_output(c->dec, &c->look) == SUNXI_H264_OK) {
        c->haveLook = 1;
        c->lookChecked = 0;
    }
}

static void ReleaseLook(h264_mft_core *c)
{
    if (!c->haveLook) return;
    sunxi_h264_dec_release(c->dec, c->look.slot);
    c->haveLook = 0;
}

static int EnsureDevice(h264_mft_core *c)
{
    if (c->deviceOpen) return 0;
    int rc = ve_backend_open(c->be);
    if (rc != VE_BACKEND_OK) {
        snprintf(c->err, sizeof(c->err), "%s", ve_backend_error_text(c->be));
        Log(c, "cannot open the video engine: %s", ve_backend_error_text(c->be));
        return MapBackend(rc);
    }
    c->deviceOpen = 1;
    Log(c, "video engine opened");
    if (c->haveLastConfig) {
        ve_backend_config cfg = c->lastConfig;
        rc = ve_backend_configure(c->be, &cfg);
        if (rc != VE_BACKEND_OK) {
            snprintf(c->err, sizeof(c->err), "configure after reopening: %s", ve_backend_error_text(c->be));
            Log(c, "%s", c->err);
            ve_backend_close(c->be);
            c->deviceOpen = 0;
            return MapBackend(rc);
        }
        c->st.configures++;
    }
    return 0;
}

/* ---- format ----------------------------------------------------------------------- */

static void HintFormat(const h264_mft_core *c, h264_mft_format *f)
{
    memset(f, 0, sizeof(*f));
    f->width = c->hintW;
    f->height = c->hintH;
    f->fps_num = c->hintFpsNum;
    f->fps_den = c->hintFpsDen;
    f->sar_num = f->sar_den = 1;
    f->colour_primaries = f->transfer_characteristics = f->matrix_coefficients = 2;
}

/* The format of the picture in hand. */
static void LookFormat(const h264_mft_core *c, h264_mft_format *f)
{
    HintFormat(c, f);
    f->width = c->look.width;
    f->height = c->look.height;
    f->coded_width = c->look.coded_width;
    f->coded_height = c->look.coded_height;
    f->from_stream = 1;
    sunxi_h264_format s;
    if (sunxi_h264_dec_get_format(c->dec, &s) == SUNXI_H264_OK) {
        if (!(f->fps_num && f->fps_den)) {
            f->fps_num = s.fps_num;
            f->fps_den = s.fps_den;
        }
        if (s.sar_num && s.sar_den) {
            f->sar_num = s.sar_num;
            f->sar_den = s.sar_den;
        }
        f->video_full_range = s.video_full_range;
        f->colour_primaries = s.colour_primaries;
        f->transfer_characteristics = s.transfer_characteristics;
        f->matrix_coefficients = s.matrix_coefficients;
        f->profile_idc = s.profile_idc;
        f->level_idc = s.level_idc;
        f->slots = s.slots;
    }
}

static int SameOutput(const h264_mft_format *a, const h264_mft_format *b)
{
    return a->width == b->width && a->height == b->height &&
           (uint64_t)a->sar_num * b->sar_den == (uint64_t)b->sar_num * a->sar_den &&
           a->video_full_range == b->video_full_range && a->colour_primaries == b->colour_primaries &&
           a->transfer_characteristics == b->transfer_characteristics &&
           a->matrix_coefficients == b->matrix_coefficients;
}

/* ---- interface ---------------------------------------------------------------------- */

static void ResetState(h264_mft_core *c)
{
    c->resume = RESUME_NONE;
    c->pendingEau = 0;
    c->draining = 0;
    c->fatal = 0;
    c->err[0] = 0;
    TagsClear(c);
    c->lastPts = H264_MFT_TIME_NONE;
    c->picturesSinceReset = 0;
    c->badRun = 0;
}

int h264_mft_core_create(ve_backend *backend, h264_mft_core **out)
{
    if (!out || !backend) return H264_MFT_ERR_INVALID_ARG;
    *out = NULL;
    h264_mft_core *c = (h264_mft_core *)calloc(1, sizeof(*c));
    if (!c) return H264_MFT_ERR_NO_MEMORY;
    c->be = backend;
    const int rc = h264_mft_core_set_input_hint(c, 0, 0, 0, 0, NULL, 0);
    if (rc != H264_MFT_OK) {
        c->be = NULL;
        h264_mft_core_destroy(c);
        return rc;
    }
    *out = c;
    return H264_MFT_OK;
}

void h264_mft_core_destroy(h264_mft_core *c)
{
    if (!c) return;
    if (c->dec) {
        ReleaseLook(c);
        sunxi_h264_dec_destroy(c->dec);
    }
    if (c->be) {
        if (c->deviceOpen) ve_backend_close(c->be);
        ve_backend_destroy(c->be);
    }
    free(c->seqHdr);
    free(c->tags);
    free(c);
}

void h264_mft_core_set_log(h264_mft_core *c, h264_mft_log_fn fn, void *ctx)
{
    if (!c) return;
    c->log = fn;
    c->logCtx = ctx;
}

static int IsAnnexB(const uint8_t *p, size_t n)
{
    return (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 1) || (n >= 5 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1);
}

int h264_mft_core_set_input_hint(h264_mft_core *c, uint32_t width, uint32_t height, uint32_t fpsNum, uint32_t fpsDen,
                                 const uint8_t *seqHeader, size_t seqHeaderBytes)
{
    if (!c || (!seqHeader && seqHeaderBytes)) return H264_MFT_ERR_INVALID_ARG;
    if (c->dec) {
        ReleaseLook(c);
        sunxi_h264_dec_destroy(c->dec);
        c->dec = NULL;
    }
    free(c->seqHdr);
    c->seqHdr = NULL;
    c->seqHdrBytes = 0;
    c->seqHdrPending = 0;
    c->haveLook = 0;
    ResetState(c);
    c->pendingDisc = 0;

    c->hintW = width & ~1u;
    c->hintH = height & ~1u;
    c->hintFpsNum = fpsDen ? fpsNum : 0;
    c->hintFpsDen = fpsNum ? fpsDen : 0;
    if (seqHeaderBytes) {
        if (!IsAnnexB(seqHeader, seqHeaderBytes)) {
            Log(c, "sequence header of %zu bytes is not Annex B (starts %02x %02x %02x): ignored", seqHeaderBytes,
                seqHeader[0], seqHeaderBytes > 1 ? seqHeader[1] : 0, seqHeaderBytes > 2 ? seqHeader[2] : 0);
        } else if ((c->seqHdr = (uint8_t *)malloc(seqHeaderBytes)) != NULL) {
            memcpy(c->seqHdr, seqHeader, seqHeaderBytes);
            c->seqHdrBytes = seqHeaderBytes;
            c->seqHdrPending = 1;
        } else {
            return H264_MFT_ERR_NO_MEMORY;
        }
    }
    HintFormat(c, &c->announced);

    sunxi_h264_dec_params prm;
    sunxi_h264_dec_default_params(&prm);
    prm.extra_slots = 1;                /* the picture in hand */
    prm.callbacks.configure = CbConfigure;
    prm.callbacks.decode_slice = CbDecodeSlice;
    prm.callbacks.picture_done = CbPictureDone;
    prm.callback_ctx = c;
    if (sunxi_h264_dec_create(&prm, &c->dec) != SUNXI_H264_OK) return H264_MFT_ERR_NO_MEMORY;
    Log(c, "new stream: hint %ux%u, %u/%u fps, %zu bytes of parameter sets", c->hintW, c->hintH, c->hintFpsNum,
        c->hintFpsDen, c->seqHdrBytes);
    return H264_MFT_OK;
}

int h264_mft_core_accepting(const h264_mft_core *c)
{
    if (!c) return 0;
    if (c->fatal) return 1;             /* process_input says why */
    return c->resume == RESUME_NONE && !c->haveLook && !c->draining;
}

int h264_mft_core_output_pending(const h264_mft_core *c)
{
    return c && !c->fatal && (c->haveLook || c->resume != RESUME_NONE);
}

int h264_mft_core_process_input(h264_mft_core *c, const uint8_t *data, size_t bytes, int64_t pts, int64_t duration,
                                int discontinuity, int endOfAu)
{
    if (!c || (!data && bytes)) return H264_MFT_ERR_INVALID_ARG;
    if (c->fatal) return c->fatal;
    if (!h264_mft_core_accepting(c)) return H264_MFT_NOT_ACCEPTING;
    int rc = EnsureDevice(c);
    if (rc != 0) return rc;

    if (c->seqHdrPending) {
        c->seqHdrPending = 0;
        c->resume = RESUME_FEED;
        rc = Run(c, sunxi_h264_dec_feed(c->dec, c->seqHdr, c->seqHdrBytes, 0));
        if (rc < 0) return rc;
    }
    const uint64_t seq = ++c->nextSeq;
    if (TagPush(c, seq, pts, duration) != 0) return SetFatal(c, H264_MFT_ERR_NO_MEMORY, "out of memory");
    if (discontinuity && !c->pendingDisc) {
        c->pendingDisc = 1;
        c->discSeq = seq;
    }
    c->st.inputs++;
    c->st.input_bytes += bytes;
    c->resume = RESUME_FEED;
    c->pendingEau = endOfAu != 0;
    rc = Run(c, sunxi_h264_dec_feed(c->dec, data, bytes, seq));
    if (rc < 0) return rc;
    PullLook(c);
    return H264_MFT_OK;
}

int h264_mft_core_prepare_output(h264_mft_core *c)
{
    if (!c) return H264_MFT_ERR_INVALID_ARG;
    if (c->fatal) return c->fatal;
    for (unsigned guard = 0;; ++guard) {
        PullLook(c);
        if (c->haveLook) break;
        if (guard > 100000u) return SetFatal(c, H264_MFT_ERR_DEVICE, "the decoder makes no progress");
        if (c->resume != RESUME_NONE) {
            const int rc = Run(c, c->resume == RESUME_DRAIN ? sunxi_h264_dec_drain(c->dec)
                                                            : sunxi_h264_dec_feed(c->dec, NULL, 0, 0));
            if (rc < 0) return rc;
            continue;
        }
        c->draining = 0;                /* a drain is complete when nothing is left */
        return H264_MFT_NEED_MORE_INPUT;
    }
    if (!c->lookChecked) {
        h264_mft_format f;
        LookFormat(c, &f);
        c->lookChecked = 1;
        const int changed = !SameOutput(&f, &c->announced);
        c->announced = f;
        if (changed) {
            c->st.format_changes++;
            Log(c, "output format: %ux%u, SAR %u:%u, %s range, primaries %u transfer %u matrix %u, %u/%u fps", f.width,
                f.height, f.sar_num, f.sar_den, f.video_full_range ? "full" : "limited", f.colour_primaries,
                f.transfer_characteristics, f.matrix_coefficients, f.fps_num, f.fps_den);
            return H264_MFT_FORMAT_CHANGED;
        }
    }
    return H264_MFT_OK;
}

static void FillBlack(uint8_t *dst, uint32_t pitch, uint32_t w, uint32_t h)
{
    for (uint32_t r = 0; r < h; ++r) memset(dst + (size_t)r * pitch, 16, w);
    for (uint32_t r = 0; r < h / 2u; ++r) memset(dst + (size_t)(h + r) * pitch, 128, w);
}

int h264_mft_core_process_output(h264_mft_core *c, uint8_t *dst, size_t dstBytes, uint32_t pitch,
                                 h264_mft_frame *frame)
{
    if (!c || !frame) return H264_MFT_ERR_INVALID_ARG;
    const int prc = h264_mft_core_prepare_output(c);
    if (prc != H264_MFT_OK) return prc;
    const sunxi_h264_output *o = &c->look;
    const uint32_t w = o->width, h = o->height;
    if (pitch == 0) pitch = w;
    memset(frame, 0, sizeof(*frame));
    frame->decode_error = o->error;
    if (dst) {
        if (pitch < w) return H264_MFT_ERR_INVALID_ARG;
        if (dstBytes < (size_t)pitch * h + (size_t)pitch * (h / 2u)) return H264_MFT_ERR_BUFFER_TOO_SMALL;
        const ve_crop crop = { o->crop_x, o->crop_y, w, h };
        const double t0 = NowMs();
        const int rc = ve_backend_read_frame(c->be, o->slot, &crop, dst, pitch, dst + (size_t)pitch * h, pitch);
        frame->read_ms = NowMs() - t0;
        if (rc != VE_BACKEND_OK) {
            if (LogThis(&c->loggedRead)) Log(c, "%s", ve_backend_error_text(c->be));
            FillBlack(dst, pitch, w, h);
            frame->decode_error = 1;
        }
    }
    sunxi_h264_dec_release(c->dec, o->slot);
    c->haveLook = 0;

    const PICINFO *pi = &c->pic[o->slot < SUNXI_VE_H264_MAX_FRAMES ? o->slot : 0];
    const int64_t dur = FrameDuration(c);
    if (pi->pts != H264_MFT_TIME_NONE) {
        frame->pts = pi->pts;
    } else {
        frame->pts = c->lastPts == H264_MFT_TIME_NONE ? 0 : c->lastPts + dur;
        frame->pts_synthesised = 1;
    }
    c->lastPts = frame->pts;
    frame->duration = pi->duration != H264_MFT_TIME_NONE && pi->duration > 0 ? pi->duration : dur;
    frame->idr = o->idr;
    frame->width = w;
    frame->height = h;
    frame->crop_x = o->crop_x;
    frame->crop_y = o->crop_y;
    frame->decode_index = o->decode_index;
    frame->display_index = c->displayIndex++;
    frame->input_index = o->tag;
    if (c->pendingDisc && o->tag >= c->discSeq) {
        frame->discontinuity = 1;
        c->pendingDisc = 0;
    }

    c->st.frames++;
    c->st.read_ms += frame->read_ms;
    c->winReadMs += frame->read_ms;
    if (frame->decode_error) {
        c->st.error_frames++;
        c->winErrors++;
    }
    if (c->st.frames % LOG_EVERY == 0) {
        Log(c, "frames %llu-%llu: %.2f ms engine a picture, %.2f ms copy a frame, %llu with errors, %ux%u",
            (unsigned long long)c->winStart, (unsigned long long)(c->st.frames - 1),
            c->winPictures ? c->winDecodeMs / (double)c->winPictures : 0.0, c->winReadMs / (double)LOG_EVERY,
            (unsigned long long)c->winErrors, w, h);
        c->winStart = c->st.frames;
        c->winDecodeMs = c->winReadMs = 0.0;
        c->winPictures = c->winErrors = 0;
    }
    PullLook(c);                        /* so that accepting() knows whether more is waiting */
    return H264_MFT_OK;
}

int h264_mft_core_drain(h264_mft_core *c)
{
    if (!c) return H264_MFT_ERR_INVALID_ARG;
    if (c->fatal) return c->fatal;
    c->draining = 1;
    c->resume = RESUME_DRAIN;           /* also finishes input that a BLOCKED left */
    c->pendingEau = 0;
    return H264_MFT_OK;
}

void h264_mft_core_flush(h264_mft_core *c)
{
    if (!c) return;
    ReleaseLook(c);
    if (c->dec) sunxi_h264_dec_flush(c->dec);
    ResetState(c);
    c->pendingDisc = 1;
    c->discSeq = c->nextSeq + 1;
    c->st.flushes++;
}

void h264_mft_core_end_streaming(h264_mft_core *c)
{
    if (!c) return;
    h264_mft_core_flush(c);
    if (c->deviceOpen) {
        ve_backend_close(c->be);
        c->deviceOpen = 0;
        Log(c, "video engine closed (end of streaming)");
    }
}

int h264_mft_core_get_format(const h264_mft_core *c, h264_mft_format *format)
{
    if (!c || !format) return H264_MFT_ERR_INVALID_ARG;
    *format = c->announced;
    return format->width && format->height ? H264_MFT_OK : H264_MFT_NEED_MORE_INPUT;
}

void h264_mft_core_get_stats(const h264_mft_core *c, h264_mft_stats *stats)
{
    if (c && stats) *stats = c->st;
}

const char *h264_mft_core_error_text(const h264_mft_core *c)
{
    return c ? c->err : "";
}

const char *h264_mft_status_text(int status)
{
    switch (status) {
    case H264_MFT_OK: return "ok";
    case H264_MFT_NOT_ACCEPTING: return "not accepting";
    case H264_MFT_NEED_MORE_INPUT: return "need more input";
    case H264_MFT_FORMAT_CHANGED: return "format changed";
    case H264_MFT_ERR_INVALID_ARG: return "invalid argument";
    case H264_MFT_ERR_NO_MEMORY: return "out of memory";
    case H264_MFT_ERR_UNSUPPORTED: return "unsupported stream";
    case H264_MFT_ERR_DEVICE: return "video engine failure";
    case H264_MFT_ERR_BUSY: return "video engine busy";
    case H264_MFT_ERR_ACCESS_DENIED: return "access to the video engine denied";
    case H264_MFT_ERR_BUFFER_TOO_SMALL: return "buffer too small";
    default: return "?";
    }
}

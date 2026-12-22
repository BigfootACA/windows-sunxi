/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_H264_MFT_CORE_H
#define SUNXI_H264_MFT_CORE_H

/*
 * The portable heart of the H.264 decoder MFT: a sunxi_h264_dec and a
 * ve_backend behind an interface of plain buffers, shaped for a
 * synchronous Media Foundation transform. Portable C99, no Windows.
 *
 * Protocol (what IMFTransform maps onto):
 *
 *   process_input   accepts a chunk of Annex B data (any size, any
 *                   boundaries) or says NOT_ACCEPTING. Input is refused
 *                   while a decoded picture is waiting to be taken, while
 *                   the decoder is blocked or has a format change to show,
 *                   and while a drain is in progress.
 *   process_output  gives the next picture in display order (OK), or says
 *                   NEED_MORE_INPUT (then input is accepted), or
 *                   FORMAT_CHANGED (the next picture has another format: read
 *                   it with get_format, then call process_output again; that
 *                   picture is not lost).
 *   So a client that calls process_input until NOT_ACCEPTING and then
 *   process_output until NEED_MORE_INPUT always makes progress.
 *
 * Each output picture is copied from its picture slot into the caller's
 * buffer and the slot is given back at once (system-memory output).
 *
 * Times are in 100 ns units (Media Foundation's), H264_MFT_TIME_NONE when
 * unknown. A chunk's time goes to the first picture (in decoding order)
 * whose first slice starts in that chunk; a picture without one gets the
 * previous output's time plus one frame duration.
 *
 * Errors in the stream (see h264_mft_core.c, "Decisions"):
 *  - broken data, a slice the engine fails: the picture is output and
 *    flagged decode_error, decoding goes on (the library skips to the next
 *    IDR picture where it must);
 *  - a feature the engine or the library does not handle (field pictures,
 *    more slots than the engine has, ...) before any picture of the stream
 *    was decoded: H264_MFT_ERR_UNSUPPORTED, sticky until flush or
 *    set_input_hint; after pictures were decoded: like broken data;
 *  - the back end cannot be opened or configured, or 16 pictures in a row
 *    fail in every slice: H264_MFT_ERR_DEVICE (or BUSY, ACCESS_DENIED),
 *    sticky until flush or set_input_hint.
 *
 * Not thread-safe: the caller serialises (the MFT holds its lock).
 */

#include <stddef.h>
#include <stdint.h>
#include "ve_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct h264_mft_core h264_mft_core;

typedef enum {
    H264_MFT_OK = 0,
    H264_MFT_NOT_ACCEPTING = 1,         /* process_input: take output first */
    H264_MFT_NEED_MORE_INPUT = 2,       /* process_output: nothing to give */
    H264_MFT_FORMAT_CHANGED = 3,        /* process_output: the next picture has the format get_format now says */
    H264_MFT_ERR_INVALID_ARG = -1,
    H264_MFT_ERR_NO_MEMORY = -2,
    H264_MFT_ERR_UNSUPPORTED = -3,      /* the stream needs something this decoder does not do */
    H264_MFT_ERR_DEVICE = -4,           /* the engine could not be opened, configured, or keeps failing */
    H264_MFT_ERR_BUSY = -5,             /* another decoder has the engine */
    H264_MFT_ERR_ACCESS_DENIED = -6,    /* the device refuses this process */
    H264_MFT_ERR_BUFFER_TOO_SMALL = -7
} h264_mft_status;

#define H264_MFT_TIME_NONE INT64_MIN

/* What the output looks like. Colour fields use the H.264 VUI codes (table E-3..E-5); 2 = unspecified. */
typedef struct {
    uint32_t width, height;             /* visible size; 0 x 0 = not known yet */
    uint32_t fps_num, fps_den;          /* the input hint's if given, else the VUI's, else 0/0 */
    uint32_t sar_num, sar_den;          /* 1:1 unless the VUI says otherwise */
    uint32_t video_full_range;          /* 0: limited (also when not signalled) */
    uint32_t colour_primaries, transfer_characteristics, matrix_coefficients;
    uint32_t from_stream;               /* 1: from a sequence parameter set; 0: from the input hint only */
    /* stream description, from_stream only */
    uint32_t coded_width, coded_height;
    uint32_t profile_idc, level_idc;
    uint32_t slots;
} h264_mft_format;

/* A picture that process_output delivered. */
typedef struct {
    int64_t pts, duration;
    uint32_t pts_synthesised;           /* no input time reached this picture: previous + duration */
    uint32_t idr;                       /* an IDR picture (a clean point) */
    uint32_t discontinuity;             /* the first picture after a flush or after a discontinuous input */
    uint32_t decode_error;              /* decoded with errors (broken data or a failed slice) */
    uint32_t width, height;
    uint32_t crop_x, crop_y;            /* where the visible part sat in the coded frame */
    uint32_t decode_index, display_index;
    uint64_t input_index;               /* the process_input call (counted from 1) its first slice came in */
    double read_ms;                     /* copying it out of its slot */
} h264_mft_frame;

typedef struct {
    uint64_t inputs, input_bytes;
    uint64_t pictures;                  /* decoded (picture_done) */
    uint64_t frames;                    /* delivered by process_output */
    uint64_t error_frames;
    uint64_t slices, failed_slices;
    uint64_t corrupt, unsupported;      /* errors the library reported */
    uint64_t configures, format_changes, flushes;
    double decode_ms, read_ms;          /* summed back end time */
} h264_mft_stats;

/* Sparse log lines (creation of a stream, configure, errors, every 64 frames). */
typedef void (*h264_mft_log_fn)(void *ctx, const char *line);

/* The core takes the back end (and destroys it with itself); the back end is opened at the first input. */
int h264_mft_core_create(ve_backend *backend, h264_mft_core **out);
void h264_mft_core_destroy(h264_mft_core *core);
void h264_mft_core_set_log(h264_mft_core *core, h264_mft_log_fn fn, void *ctx);

/*
 * A new stream: what the container says (0 where unknown) and, optionally,
 * parameter sets in Annex B form that are decoded before the first input.
 * Drops everything (as a flush) and starts a new decoder; the back end
 * stays open.
 */
int h264_mft_core_set_input_hint(h264_mft_core *core, uint32_t width, uint32_t height, uint32_t fps_num,
                                 uint32_t fps_den, const uint8_t *seq_header, size_t seq_header_bytes);

/*
 * A chunk of Annex B data. end_of_au: the chunk ends an access unit (the
 * picture is finished now instead of at the next start code; only when the
 * source says so). OK = taken; NOT_ACCEPTING = not taken; errors < 0.
 */
int h264_mft_core_process_input(h264_mft_core *core, const uint8_t *data, size_t bytes, int64_t pts,
                                int64_t duration, int discontinuity, int end_of_au);

/* 1 when process_input would take data now. */
int h264_mft_core_accepting(const h264_mft_core *core);

/* 1 when process_output may have something (a picture, a format change, or decoding to resume). */
int h264_mft_core_output_pending(const h264_mft_core *core);

/*
 * Without consuming: OK (a picture of the format get_format says is next),
 * FORMAT_CHANGED (the format changed: get_format says the new one; the next
 * call returns OK for the same picture), NEED_MORE_INPUT, or an error.
 * Decoding that was held back by output is resumed here.
 */
int h264_mft_core_prepare_output(h264_mft_core *core);

/*
 * The next picture as NV12 into dst: height rows of luma at pitch bytes,
 * then height / 2 rows of CbCr at the same pitch (pitch 0 = width).
 * dst NULL: the picture is taken and dropped. Returns as prepare_output;
 * OK with *frame filled.
 */
int h264_mft_core_process_output(h264_mft_core *core, uint8_t *dst, size_t dst_bytes, uint32_t pitch,
                                 h264_mft_frame *frame);

/* End of the stream: every picture becomes output (process_output until NEED_MORE_INPUT). Input may follow. */
int h264_mft_core_drain(h264_mft_core *core);

/* Drops buffered input and every picture not yet delivered; decoding resumes at the next IDR picture. */
void h264_mft_core_flush(h264_mft_core *core);

/* Streaming ends: a flush, and the back end is closed (the engine is free). The next input opens it again. */
void h264_mft_core_end_streaming(h264_mft_core *core);

/* The output format: from the hint until the first picture, then the stream's. */
int h264_mft_core_get_format(const h264_mft_core *core, h264_mft_format *format);

void h264_mft_core_get_stats(const h264_mft_core *core, h264_mft_stats *stats);

/* Why the last error happened ("" if none). */
const char *h264_mft_core_error_text(const h264_mft_core *core);

const char *h264_mft_status_text(int status);

#ifdef __cplusplus
}
#endif

#endif

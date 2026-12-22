/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_H264_DEC_H
#define SUNXI_H264_DEC_H

/*
 * User-mode H.264 decoding front end for the Allwinner "Cedar" video
 * engine (sunxi_cedar_ve).
 *
 * The library parses an Annex B elementary stream (parameter sets, slice
 * headers), computes picture order counts, does the reference marking and
 * builds the reference lists, and hands every slice, with a filled
 * SUNXI_VE_H264_PARAMS, to a back end through callbacks. It manages the
 * picture slots of the back end and returns the decoded pictures in display
 * order (the "bumping" process of H.264 C.4.5.3).
 *
 * Handled: frames (progressive or MBAFF), I/P/B slices, CAVLC and CABAC,
 * weighted prediction, scaling lists, long-term references. Reported as
 * SUNXI_H264_ERR_UNSUPPORTED (and skipped until the next IDR picture):
 * field pictures, slice groups, SP/SI slices, data partitioning, gaps in
 * frame_num, anything but 8-bit 4:2:0.
 *
 * Portable C99. No global state: any number of decoders may exist in one
 * process; one decoder must not be used by two threads at the same time.
 * Callbacks run on the thread that called into the decoder and must not
 * call back into the same decoder.
 *
 * Typical use:
 *
 *   sunxi_h264_dec_default_params(&p);  p.callbacks = ...;  p.callback_ctx = ...;
 *   sunxi_h264_dec_create(&p, &dec);
 *   for each chunk of the stream:
 *       rc = sunxi_h264_dec_feed(dec, data, bytes, timestamp);
 *       while rc != SUNXI_H264_OK:
 *           if rc == SUNXI_H264_BLOCKED: take outputs and release slots
 *           else if rc == SUNXI_H264_FORMAT_CHANGE: take outputs and release all slots
 *           else if rc < 0: note the error (sunxi_h264_dec_error_text)
 *           else break                                      (SUNXI_H264_STOPPED)
 *           rc = sunxi_h264_dec_feed(dec, NULL, 0, 0);      (go on with what is buffered)
 *       while (sunxi_h264_dec_get_output(dec, &out) == SUNXI_H264_OK):
 *           show or copy picture slot out.slot, then sunxi_h264_dec_release(dec, out.slot)
 *   at the end: sunxi_h264_dec_drain() the same way, then take the outputs.
 */

#include <stddef.h>
#include <stdint.h>
#include "../ve_hw.h"           /* SUNXI_VE_H264_PARAMS, SUNXI_VE_H264_MAX_FRAMES */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sunxi_h264_dec sunxi_h264_dec;

/* Return codes. Positive: no error, the caller has something to do. */
typedef enum {
    SUNXI_H264_OK = 0,
    SUNXI_H264_NEED_MORE_DATA = 1,      /* get_output / get_format: nothing yet, feed more input */
    SUNXI_H264_BLOCKED = 2,             /* input is kept; the next picture needs a slot: take the
                                           outputs, release slots, then call feed (NULL, 0) or drain again */
    SUNXI_H264_STOPPED = 3,             /* the picture_done callback asked to stop: input is ignored
                                           until sunxi_h264_dec_flush; drain still outputs everything */
    SUNXI_H264_FORMAT_CHANGE = 4,       /* input is kept; the next picture needs another configuration:
                                           take every output and release every slot, then call again
                                           (configure is called, then format_changed says 1) */
    SUNXI_H264_ERR_UNSUPPORTED = -1,    /* a stream feature this decoder does not handle (error text says which) */
    SUNXI_H264_ERR_BACKEND = -2,        /* a callback failed (configure, or decoding a slice) */
    SUNXI_H264_ERR_NO_MEMORY = -3,
    SUNXI_H264_ERR_CORRUPT = -4,        /* broken data; the NAL unit is dropped, decoding goes on */
    SUNXI_H264_ERR_INVALID_ARG = -5
} sunxi_h264_status;

/*
 * The stream's format, from the active sequence parameter set. Also what
 * the configure callback gets.
 */
typedef struct {
    /* visible picture: the crop rectangle inside the coded frame */
    uint32_t width, height;
    uint32_t crop_x, crop_y;
    /* coded frame, in whole macroblocks; NV12 of it is frame_bytes */
    uint32_t coded_width, coded_height;
    uint32_t width_mbs, height_map_units;   /* as SUNXI_VE_H264_PARAMS.PicWidthInMbs / PicHeightInMapUnits */
    uint32_t frame_mbs_only, mbaff, direct_8x8_inference;
    uint32_t frame_bytes;
    /* picture slots: the back end must provide slots 0 .. slots - 1 */
    uint32_t slots;
    uint32_t max_num_ref_frames;
    uint32_t dpb_frames;                    /* DPB size used for output (references + waiting pictures) */
    uint32_t num_reorder_frames;
    uint32_t extra_slots;                   /* as given at creation */
    uint32_t dpb_capped;                    /* 1: no VUI limit and the level's DPB size did not fit; lowered */
    /* stream description */
    uint32_t profile_idc, constraint_flags, level_idc;
    uint32_t fps_num, fps_den;              /* from VUI timing_info; 0/0 if not signalled */
    uint32_t fixed_frame_rate;
    uint32_t sar_num, sar_den;              /* sample aspect ratio from the VUI; 0/0 if not signalled */
    uint32_t video_full_range;              /* video_full_range_flag; 0 if not signalled */
    uint32_t colour_primaries, transfer_characteristics, matrix_coefficients;   /* 2 = unspecified */
} sunxi_h264_format;

/* What the decode_slice callback gets besides the parameters, mostly for logs and tests. */
typedef struct {
    uint32_t decode_index;                  /* picture, counted in decoding order from 0 */
    uint32_t slice_index;                   /* within the picture */
    uint32_t slice_type;                    /* 0 = P, 1 = B, 2 = I */
    uint32_t idr;
    uint32_t dropped_outputs;               /* as in sunxi_h264_picture_info */
    uint32_t first_mb;
    int32_t slice_qp;
    uint32_t use_weights;
    /* the reference lists: order count of each entry, and its long-term index or -1 */
    int32_t ref_poc[2][SUNXI_VE_H264_MAX_REFS];
    int32_t ref_long_term_idx[2][SUNXI_VE_H264_MAX_REFS];
} sunxi_h264_slice_info;

/* A picture whose slices are all decoded (picture_done callback). */
typedef struct {
    uint32_t decode_index;
    uint32_t slot;
    uint32_t slice_type;                    /* of its first slice */
    uint32_t idr;
    uint32_t nal_ref_idc;
    uint32_t frame_num;
    int32_t top_poc, bottom_poc;            /* as decoded */
    int32_t poc;                            /* for output (after a memory_management_control_operation 5: 0) */
    uint32_t mmco5;
    uint32_t slices, failed_slices;         /* failed: the back end refused or failed it */
    uint32_t error;                         /* 1: decoded with errors (failed or dropped slices) */
    uint32_t dropped_outputs;               /* pictures that waited for output and were dropped, not
                                               output, when this IDR picture started (no_output_of_prior_pics_flag) */
    uint64_t tag;
} sunxi_h264_picture_info;

/* A picture to show, in display order. */
typedef struct {
    uint32_t slot;
    uint32_t display_index;                 /* counted from 0 over the decoder's life */
    uint32_t decode_index;
    int32_t poc;
    uint32_t idr;
    uint32_t error;                         /* 1: decoded with errors */
    uint64_t tag;                           /* of the chunk in which the picture's first slice started */
    uint32_t width, height, crop_x, crop_y;
    uint32_t coded_width, coded_height;
} sunxi_h264_output;

typedef struct {
    /*
     * Called before the first picture, and again before an IDR picture that
     * needs other geometry or another number of slots (width_mbs,
     * height_map_units, frame_mbs_only, direct_8x8_inference or slots
     * changed). By then every slot is free and released. 0 = ready.
     */
    int (*configure)(void *ctx, const sunxi_h264_format *format);

    /*
     * One slice: p as the driver's SUNXI_VE_H264_PARAMS (Frames[i].LumaPhys
     * is 1 for a slot in use: the current picture or a reference; the back
     * end puts in the addresses), the NAL unit from its header byte without
     * start code and with its emulation prevention bytes, and the bit offset
     * of slice_data() counted from the header byte without them. 0 = decoded;
     * otherwise the picture is marked as having errors and decoding goes on.
     */
    int (*decode_slice)(void *ctx, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nal_bytes,
                        uint32_t header_bits, const sunxi_h264_slice_info *info);

    /* All slices of a picture were handed over. Not 0: stop (see SUNXI_H264_STOPPED). */
    int (*picture_done)(void *ctx, const sunxi_h264_picture_info *picture);
} sunxi_h264_callbacks;

typedef struct {
    sunxi_h264_callbacks callbacks;         /* any of them may be NULL */
    void *callback_ctx;
    /* slots the caller may hold after get_output before releasing them (default 1) */
    uint32_t extra_slots;
    /* slots the back end has at most (default and limit SUNXI_VE_H264_MAX_FRAMES) */
    uint32_t max_slots;
} sunxi_h264_dec_params;

void sunxi_h264_dec_default_params(sunxi_h264_dec_params *params);

/* params NULL: defaults, no callbacks (parsing only). */
int sunxi_h264_dec_create(const sunxi_h264_dec_params *params, sunxi_h264_dec **out);
void sunxi_h264_dec_destroy(sunxi_h264_dec *dec);

/*
 * Input: any piece of an Annex B stream. A NAL unit is decoded once its end
 * is known: the next start code, end_of_au, feed_nal or drain. tag: an
 * opaque value (a timestamp) that the pictures starting in this chunk carry.
 * Returns OK when all complete NAL units are processed, else stops at the
 * first event (BLOCKED, FORMAT_CHANGE, STOPPED or an error); the data is
 * kept, and feed (dec, NULL, 0, 0) goes on from there.
 */
int sunxi_h264_dec_feed(sunxi_h264_dec *dec, const void *data, size_t bytes, uint64_t tag);

/* One complete NAL unit, header byte first, no start code. Ends what feed left open. */
int sunxi_h264_dec_feed_nal(sunxi_h264_dec *dec, const void *nal, size_t bytes, uint64_t tag);

/* The input so far ends an access unit: decode what is buffered and finish the picture. */
int sunxi_h264_dec_end_of_au(sunxi_h264_dec *dec);

/*
 * End of the stream: decode what is buffered, finish the picture, and
 * queue every picture for output. Call again after BLOCKED, FORMAT_CHANGE
 * or an error until it returns OK. Reference pictures are kept: the stream
 * may go on.
 */
int sunxi_h264_dec_drain(sunxi_h264_dec *dec);

/*
 * Drops buffered input, the picture being decoded, all references and every
 * picture not yet taken with get_output. Parameter sets and the
 * configuration are kept; slots the caller holds stay held until released.
 * Decoding resumes at the next IDR picture.
 */
void sunxi_h264_dec_flush(sunxi_h264_dec *dec);

/*
 * The next picture in display order: OK, or NEED_MORE_DATA. The slot stays
 * the caller's (its contents unchanged) until sunxi_h264_dec_release.
 */
int sunxi_h264_dec_get_output(sunxi_h264_dec *dec, sunxi_h264_output *out);
int sunxi_h264_dec_release(sunxi_h264_dec *dec, uint32_t slot);

/* OK once a sequence parameter set has been activated, else NEED_MORE_DATA. */
int sunxi_h264_dec_get_format(const sunxi_h264_dec *dec, sunxi_h264_format *format);

/* 1 once after each change of the format (the first activation included), else 0. */
int sunxi_h264_dec_format_changed(sunxi_h264_dec *dec);

/* Why the last error happened: a static string ("" if none). */
const char *sunxi_h264_dec_error_text(const sunxi_h264_dec *dec);

/* Name of a return code, for logs. */
const char *sunxi_h264_status_text(int status);

#ifdef __cplusplus
}
#endif

#endif

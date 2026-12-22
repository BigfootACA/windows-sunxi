/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_H264_DEC_INTERNAL_H
#define SUNXI_H264_DEC_INTERNAL_H

#include <stdlib.h>
#include <string.h>
#include "sunxi_h264_dec.h"

/* ---- bits ------------------------------------------------------------------ */

typedef struct {
    const uint8_t *d;
    size_t nbits;
    size_t pos;
    int err;
} BR;

/* ---- parameter sets ---------------------------------------------------------- */

/* What the VUI (annex E) says; only used for the format and the output (DPB) size. */
typedef struct {
    int present;
    int aspect_idc, sar_w, sar_h;
    int full_range, colour_primaries, transfer, matrix;
    int timing, fixed_rate;
    uint32_t num_units_in_tick, time_scale;
    int restriction, max_num_reorder, max_dec_frame_buffering;
} VUI;

typedef struct {
    int valid;
    int profile, chroma_format_idc, bit_depth_luma, bit_depth_chroma;
    int constraint_flags, level;
    int log2_max_frame_num, poc_type, log2_max_poc_lsb, delta_always_zero;
    int offset_non_ref, offset_top_bottom, poc_cycle_len;
    int offset_ref_frame[256];
    int max_num_ref_frames, gaps_allowed, width_mbs, height_map_units, frame_mbs_only, mbaff, direct_8x8;
    int crop_l, crop_r, crop_t, crop_b;
    int scaling_present;
    uint8_t sl4[6][16], sl8[2][64];     /* in coding order; flat without a matrix */
    VUI vui;
} SPS;

typedef struct {
    int valid, sps_id;
    int cabac, bottom_field_pic_order, num_slice_groups;
    int num_ref[2], weighted_pred, weighted_bipred_idc, pic_init_qp, chroma_qp_off, second_chroma_qp_off;
    int deblocking_control, constrained_intra, redundant_pic_cnt, transform_8x8;
    int scaling_present;
    uint8_t sl4[6][16], sl8[2][64];
} PPS;

/* ---- slice header ------------------------------------------------------------ */

enum { SliceP = 0, SliceB = 1, SliceI = 2 };

typedef struct {
    int nal_ref_idc, idr, first_mb, slice_type, pps_id, frame_num, field_pic, bottom_field, idr_pic_id;
    int poc_lsb, delta_poc_bottom, delta_poc[2], redundant_pic_cnt, direct_spatial, num_ref[2];
    int rplm_count[2];
    struct { uint8_t idc; uint32_t val; } rplm[2][66];
    int use_weights, luma_denom, chroma_denom;
    SUNXI_VE_H264_WEIGHT w[2][32];
    int no_output_of_prior_pics, long_term_reference, adaptive_marking, mmco_count;
    struct { int op; uint32_t a, b; } mmco[66];
    int cabac_init_idc, slice_qp, disable_deblock, alpha, beta;
    uint32_t header_bits;               /* from the NAL header byte to slice_data() */
} SLICE;

/* ---- decoder state ------------------------------------------------------------ */

#define MAX_SLOTS 18
#if MAX_SLOTS != SUNXI_VE_H264_MAX_FRAMES
#error "MAX_SLOTS must be the driver's frame list size"
#endif

#define PS_MAX_BYTES 65536u             /* a parameter set larger than this is refused */
#define SLICE_HEADER_BYTES 8192u        /* escaped bytes of a slice that are looked at for its header */
#define NAL_MAX_BYTES (32u * 1024u * 1024u)
#define NO_NAL ((size_t)-1)

typedef struct {
    int is_ref, is_long;
    int frame_num, long_idx;
    int top_poc, bottom_poc;
} FRAME;

/* Where a slot is, besides FRAME.is_ref (which the marking code owns). */
typedef struct {
    int current;                /* the picture being decoded */
    int waiting;                /* decoded, in the DPB, needed for output */
    int queued;                 /* bumped: in the output queue, not yet taken */
    int held;                   /* taken by the caller, not yet released */
    /* of the picture in it */
    uint32_t decode_index;
    int32_t poc;
    uint32_t idr, error;
    uint32_t dropped;           /* waiting pictures dropped when it started */
    uint64_t tag;
    uint32_t width, height, crop_x, crop_y, coded_width, coded_height;
} SLOTSTATE;

typedef struct {
    size_t pos;
    uint64_t tag;
} TAGMARK;

struct sunxi_h264_dec {
    sunxi_h264_dec_params prm;

    SPS sps[32];
    PPS pps[256];
    SPS spsTmp;
    PPS ppsTmp;
    uint8_t rbsp[SLICE_HEADER_BYTES];
    uint8_t full[PS_MAX_BYTES];
    SUNXI_VE_H264_PARAMS params;
    sunxi_h264_slice_info sliceInfo;

    /* the state of tools/ve-h264-test.c ("g") */
    FRAME dpb[MAX_SLOTS];
    int slots;
    int open;                   /* a picture is being decoded */
    int slot;
    SLICE first;                /* first slice of the open picture */
    int slices, badSlices;
    int epoch;
    int prevPocMsb, prevPocLsb, prevFrameNum, prevFrameNumOffset;
    int pocMsb, frameNumOffset;
    int pictures;

    /* new: gaps in frame_num */
    int prevRefFrameNum, havePrevRef;

    /* configuration and format */
    int configured, activeSps;
    sunxi_h264_format fmt;
    int haveFormat, formatChanged;

    /* slots and output */
    SLOTSTATE ss[MAX_SLOTS];
    uint32_t outQueue[MAX_SLOTS];
    int outHead, outCount;
    uint32_t displayCount;
    uint32_t droppedPending;    /* by no_output_of_prior_pics_flag, not yet told */
    int dpbFrames, reorderFrames;

    /* control */
    int needIdr;
    int stopped;
    const char *errText;

    /* input */
    uint8_t *in;
    size_t inLen, inCap;
    size_t nalStart;            /* first byte after the start code of the NAL being collected, or NO_NAL */
    size_t scan;                /* where to look for the next start code */
    TAGMARK *marks;             /* chunk starts, ascending */
    size_t markCount, markCap;
    size_t *auEnds;             /* end_of_au positions not yet reached */
    size_t auEndCount, auEndCap;
};

typedef struct sunxi_h264_dec DEC;

/* sunxi_h264_dec.c */
int sunxi_h264_fail(DEC *d, int rc, const char *why);

/* sunxi_h264_dec_parse.c */
extern const uint8_t sunxi_h264_zigzag4[16];
extern const uint8_t sunxi_h264_zigzag8[64];
size_t sunxi_h264_unescape(const uint8_t *in, size_t n, uint8_t *out);
int sunxi_h264_parse_sps(DEC *d, const uint8_t *rbsp, size_t n);
int sunxi_h264_parse_pps(DEC *d, const uint8_t *rbsp, size_t n);
int sunxi_h264_parse_slice(DEC *d, const uint8_t *rbsp, size_t n, int nalType, int nalRefIdc, SLICE *s, const char **why);
const char *sunxi_h264_check_slice(const SLICE *s, const SPS *sps);

/* sunxi_h264_dec_dpb.c */
int sunxi_h264_poc(const FRAME *f);
int sunxi_h264_build_ref_lists(DEC *d, const SLICE *s, const SPS *sps, int lists[2][33], int cur, const char **why);
void sunxi_h264_bump_all(DEC *d);
int sunxi_h264_finish_picture(DEC *d);
int sunxi_h264_start_picture(DEC *d, const SLICE *s, uint64_t tag);
int sunxi_h264_is_new_picture(const DEC *d, const SLICE *s);

#endif

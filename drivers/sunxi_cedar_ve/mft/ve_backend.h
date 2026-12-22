/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_VE_BACKEND_H
#define SUNXI_VE_BACKEND_H

/*
 * The back end of the H.264 decoder MFT: whatever turns one slice with a
 * filled SUNXI_VE_H264_PARAMS into pixels in a picture slot, and copies a
 * slot out as NV12.
 *
 *  - ve_backend_ioctl.c: sunxi_cedar_ve's bring-up IOCTLs (Windows), the same
 *    sequence and buffer layout as tools/ve-h264-test.c.
 *  - ve_backend_fake.c: host tests only; "decodes" every picture into a
 *    pattern that names it.
 *
 * Sequence: open, configure (again whenever the stream's geometry changes),
 * decode_slice per slice, read_frame per output picture, close. A back end
 * may be opened and closed again; configure must follow each open.
 * Every call that fails leaves a sentence in ve_backend_error_text().
 * Not thread-safe: the caller serialises.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "../ve_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    VE_BACKEND_OK = 0,
    VE_BACKEND_ERR = -1,                /* anything else: the text says what */
    VE_BACKEND_NO_DEVICE = -2,          /* no video engine device interface is present */
    VE_BACKEND_BUSY = -3,               /* another decoder of this kind has the engine */
    VE_BACKEND_ACCESS_DENIED = -4,      /* the device's ACL refuses this process (not elevated?) */
    VE_BACKEND_NO_MEMORY = -5,
    VE_BACKEND_UNSUPPORTED = -6         /* the driver cannot hold this stream (pool, interface version) */
};

/* What the engine's driver says about itself (IOCTL_SUNXI_VE_QUERY). */
typedef struct {
    uint32_t abi;
    uint32_t supported_codecs;
    uint64_t ip_version;                /* 0: the engine did not answer when the driver started */
    uint32_t quirks;
    uint32_t pool_bytes;
    uint32_t max_nal_bytes;
    uint32_t slices_completed;
    uint32_t faults;
} ve_backend_info;

/* One stream's geometry (from sunxi_h264_format). */
typedef struct {
    uint32_t width_mbs, height_map_units;
    uint32_t frame_mbs_only, direct_8x8_inference;
    uint32_t slots;                     /* picture slots the decoder needs */
    uint32_t frame_bytes;               /* NV12 of the whole coded frame */
    /* out */
    uint32_t slots_granted;             /* what the driver made room for */
    uint32_t quirks_in_effect;
    uint64_t ip_version;
} ve_backend_config;

/* What the engine did with a slice. */
typedef struct {
    uint32_t check;                     /* SUNXI_VE_SLICE_CHECK: not 0 = refused before the engine saw it */
    uint32_t irq_status;
    uint32_t decoded_mbs;
    double ms;                          /* the request, end to end */
} ve_slice_result;

/* The visible rectangle of a picture inside its coded frame. */
typedef struct {
    uint32_t x, y, width, height;
} ve_crop;

typedef struct ve_backend ve_backend;

typedef struct {
    int (*open)(ve_backend *b);
    int (*query)(ve_backend *b, ve_backend_info *info);
    int (*configure)(ve_backend *b, ve_backend_config *cfg);
    /* 0 = the engine decoded the slice; res may be NULL */
    int (*decode_slice)(ve_backend *b, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nal_bytes,
                        uint32_t header_bits, ve_slice_result *res);
    /* the visible part of a slot as NV12: crop->height luma rows at y, crop->height / 2 rows of CbCr at uv */
    int (*read_frame)(ve_backend *b, uint32_t slot, const ve_crop *crop, uint8_t *y, size_t y_pitch, uint8_t *uv,
                      size_t uv_pitch);
    void (*close)(ve_backend *b);
    void (*destroy)(ve_backend *b);
} ve_backend_ops;

struct ve_backend {
    const ve_backend_ops *ops;
    char error[320];
};

static inline int ve_backend_open(ve_backend *b) { return b->ops->open(b); }
static inline int ve_backend_query(ve_backend *b, ve_backend_info *i) { return b->ops->query(b, i); }
static inline int ve_backend_configure(ve_backend *b, ve_backend_config *c) { return b->ops->configure(b, c); }
static inline int ve_backend_decode_slice(ve_backend *b, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal,
                                          size_t nal_bytes, uint32_t header_bits, ve_slice_result *res)
{
    return b->ops->decode_slice(b, p, nal, nal_bytes, header_bits, res);
}
static inline int ve_backend_read_frame(ve_backend *b, uint32_t slot, const ve_crop *crop, uint8_t *y, size_t y_pitch,
                                        uint8_t *uv, size_t uv_pitch)
{
    return b->ops->read_frame(b, slot, crop, y, y_pitch, uv, uv_pitch);
}
static inline void ve_backend_close(ve_backend *b) { b->ops->close(b); }
static inline void ve_backend_destroy(ve_backend *b) { if (b) b->ops->destroy(b); }
static inline const char *ve_backend_error_text(const ve_backend *b) { return b->error; }

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static inline void ve_backend_set_error(ve_backend *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b->error, sizeof(b->error), fmt, ap);
    va_end(ap);
}

/* Back ends. */
#ifdef _WIN32
/* quirks: SUNXI_VE_QUIRK_* for configure, or 0xFFFFFFFF to keep the driver's (what ve-h264-test does by default) */
int ve_backend_ioctl_create(uint32_t quirks, ve_backend **out);
#endif

typedef struct {
    uint32_t fail_slice_every;          /* 0: never; n: every n-th slice fails in the "engine" */
    uint32_t fail_open;                 /* return this VE_BACKEND_* from open (0: succeed) */
    uint32_t max_slots;                 /* slots the "pool" grants (0: as many as asked) */
} ve_backend_fake_params;

int ve_backend_fake_create(const ve_backend_fake_params *params, ve_backend **out);
/* pictures the fake has started (first slices seen) since creation */
uint32_t ve_backend_fake_pictures(const ve_backend *b);
/* times open / configure succeeded */
uint32_t ve_backend_fake_opens(const ve_backend *b);
uint32_t ve_backend_fake_configures(const ve_backend *b);
int ve_backend_fake_is_open(const ve_backend *b);

/*
 * The fake's pattern, for tests: picture serial s (counted from 0 by the
 * fake), coded position (x, y). Chroma at (x, y) of the CbCr plane, x
 * counted in bytes.
 */
static inline uint8_t ve_fake_luma(uint32_t s, uint32_t x, uint32_t y) { return (uint8_t)(s * 7u + x + 3u * y); }
static inline uint8_t ve_fake_chroma(uint32_t s, uint32_t x, uint32_t y)
{
    return (uint8_t)(s * 13u + 2u * x + 5u * y + 128u);
}

#ifdef __cplusplus
}
#endif

#endif

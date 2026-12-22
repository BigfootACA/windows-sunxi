/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A ve_backend for host tests: no engine. Every picture (a slice with
 * FirstSliceOfPicture) is "decoded" by filling its slot with the pattern of
 * ve_fake_luma / ve_fake_chroma for a serial number counted here, so a test
 * can tell from the pixels of an output frame which picture it is, and
 * whether the crop and the pitch were right.
 *
 * It checks what the driver would: geometry against the configuration,
 * slots in range, references that were decoded into, the NAL size limit.
 */
#include <stdlib.h>
#include <string.h>
#include "ve_backend.h"

#define FAKE_MAX_NAL (2u * 1024u * 1024u - 64u)     /* as the driver: VE_BITSTREAM_BYTES - VE_BITSTREAM_TAIL */

typedef struct {
    ve_backend base;
    ve_backend_fake_params prm;
    int open, configured;
    ve_backend_config cfg;
    uint8_t *pool;
    uint32_t slots;
    int written[SUNXI_VE_H264_MAX_FRAMES];
    uint32_t pictures, slices, opens, configures;
} FAKE;

static FAKE *Self(ve_backend *b) { return (FAKE *)b; }
static const FAKE *ConstSelf(const ve_backend *b) { return (const FAKE *)b; }

static int FakeOpen(ve_backend *b)
{
    FAKE *s = Self(b);
    if (s->prm.fail_open) {
        ve_backend_set_error(b, "fake: open refused (%d)", (int)s->prm.fail_open);
        return (int)s->prm.fail_open;
    }
    if (!s->open) s->opens++;
    s->open = 1;
    return VE_BACKEND_OK;
}

static int FakeQuery(ve_backend *b, ve_backend_info *info)
{
    FAKE *s = Self(b);
    if (!s->open) {
        ve_backend_set_error(b, "fake: not open");
        return VE_BACKEND_ERR;
    }
    memset(info, 0, sizeof(*info));
    info->abi = 2;
    info->supported_codecs = 1;
    info->ip_version = 0x1234;
    info->max_nal_bytes = FAKE_MAX_NAL;
    info->slices_completed = s->slices;
    return VE_BACKEND_OK;
}

static int FakeConfigure(ve_backend *b, ve_backend_config *cfg)
{
    FAKE *s = Self(b);
    s->configured = 0;
    if (!s->open) {
        ve_backend_set_error(b, "fake: configure while closed");
        return VE_BACKEND_ERR;
    }
    const uint32_t rows = cfg->height_map_units * (cfg->frame_mbs_only ? 1u : 2u);
    if (cfg->width_mbs == 0 || cfg->width_mbs > 256 || rows == 0 || rows > 256 || cfg->slots == 0 ||
        cfg->slots > SUNXI_VE_H264_MAX_FRAMES || cfg->frame_bytes != cfg->width_mbs * 16u * rows * 16u * 3u / 2u) {
        ve_backend_set_error(b, "fake: bad configuration");
        return VE_BACKEND_ERR;
    }
    uint32_t grant = cfg->slots;
    if (s->prm.max_slots && grant > s->prm.max_slots) grant = s->prm.max_slots;
    cfg->slots_granted = grant;
    cfg->quirks_in_effect = 0;
    cfg->ip_version = 0x1234;
    if (grant < cfg->slots) {
        ve_backend_set_error(b, "the stream needs %u frame slots; the driver's pool holds %u at this size", cfg->slots,
                             grant);
        return VE_BACKEND_UNSUPPORTED;
    }
    free(s->pool);
    s->pool = (uint8_t *)calloc(grant, cfg->frame_bytes);
    if (!s->pool) {
        ve_backend_set_error(b, "out of memory");
        return VE_BACKEND_NO_MEMORY;
    }
    s->slots = grant;
    s->cfg = *cfg;
    memset(s->written, 0, sizeof(s->written));
    s->configured = 1;
    s->configures++;
    return VE_BACKEND_OK;
}

static void Paint(FAKE *s, uint32_t slot, uint32_t serial)
{
    const uint32_t cw = s->cfg.width_mbs * 16u, ch = s->cfg.frame_bytes / 3u * 2u / cw;
    uint8_t *f = s->pool + (size_t)slot * s->cfg.frame_bytes;
    for (uint32_t y = 0; y < ch; ++y) {
        for (uint32_t x = 0; x < cw; ++x) f[(size_t)y * cw + x] = ve_fake_luma(serial, x, y);
    }
    uint8_t *c = f + (size_t)cw * ch;
    for (uint32_t y = 0; y < ch / 2u; ++y) {
        for (uint32_t x = 0; x < cw; ++x) c[(size_t)y * cw + x] = ve_fake_chroma(serial, x, y);
    }
}

static int FakeDecodeSlice(ve_backend *b, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes,
                           uint32_t headerBits, ve_slice_result *res)
{
    FAKE *s = Self(b);
    if (res) memset(res, 0, sizeof(*res));
    if (!s->configured) {
        ve_backend_set_error(b, "slice before the engine was configured");
        return VE_BACKEND_ERR;
    }
    if (nalBytes > FAKE_MAX_NAL) {
        ve_backend_set_error(b, "slice of %zu bytes: more than the driver takes (%u)", nalBytes, FAKE_MAX_NAL);
        return VE_BACKEND_ERR;
    }
    if (!nal || nalBytes == 0 || headerBits > nalBytes * 8u) {
        ve_backend_set_error(b, "fake: bad slice data");
        return VE_BACKEND_ERR;
    }
    if (p->PicWidthInMbs != s->cfg.width_mbs || p->PicHeightInMapUnits != s->cfg.height_map_units ||
        (p->FrameMbsOnly ? 1u : 0u) != (s->cfg.frame_mbs_only ? 1u : 0u)) {
        if (res) res->check = 2;
        ve_backend_set_error(b, "the driver refused the slice: unsupported");
        return VE_BACKEND_ERR;
    }
    const uint32_t cur = p->CurrentFrame;
    for (uint32_t i = 0; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        if (!p->Frames[i].LumaPhys) continue;
        if (i >= s->slots || (i != cur && !s->written[i])) {
            if (res) res->check = 6;
            ve_backend_set_error(b, "the driver refused the slice: bad frame slot");
            return VE_BACKEND_ERR;
        }
    }
    if (cur >= s->slots || !p->Frames[cur].LumaPhys) {
        if (res) res->check = 6;
        ve_backend_set_error(b, "the driver refused the slice: bad frame slot");
        return VE_BACKEND_ERR;
    }
    if (p->FirstSliceOfPicture) {
        Paint(s, cur, s->pictures++);
        s->written[cur] = 1;
    }
    s->slices++;
    if (res) {
        res->irq_status = 1;
        res->decoded_mbs = p->FirstMbInSlice + 1u;
        res->ms = 0.01;
    }
    if (s->prm.fail_slice_every && s->slices % s->prm.fail_slice_every == 0) {
        if (res) res->irq_status = 2;
        ve_backend_set_error(b, "engine status 0x2 (decode error), %u macroblocks", p->FirstMbInSlice);
        return VE_BACKEND_ERR;
    }
    return VE_BACKEND_OK;
}

static int FakeReadFrame(ve_backend *b, uint32_t slot, const ve_crop *crop, uint8_t *y, size_t yPitch, uint8_t *uv,
                         size_t uvPitch)
{
    FAKE *s = Self(b);
    if (!s->configured || slot >= s->slots || !s->written[slot]) {
        ve_backend_set_error(b, "reading frame slot %u failed: not decoded into", slot);
        return VE_BACKEND_ERR;
    }
    const uint32_t cw = s->cfg.width_mbs * 16u, ch = s->cfg.frame_bytes / 3u * 2u / cw;
    if (crop->x + crop->width > cw || crop->y + crop->height > ch || ((crop->y | crop->height) & 1u) ||
        yPitch < crop->width || uvPitch < crop->width) {
        ve_backend_set_error(b, "crop %ux%u at %u,%u does not fit the %ux%u frame or the pitch", crop->width,
                             crop->height, crop->x, crop->y, cw, ch);
        return VE_BACKEND_ERR;
    }
    const uint8_t *f = s->pool + (size_t)slot * s->cfg.frame_bytes;
    for (uint32_t r = 0; r < crop->height; ++r) {
        memcpy(y + (size_t)r * yPitch, f + (size_t)(crop->y + r) * cw + crop->x, crop->width);
    }
    const uint8_t *c = f + (size_t)cw * ch;
    for (uint32_t r = 0; r < crop->height / 2u; ++r) {
        memcpy(uv + (size_t)r * uvPitch, c + (size_t)(crop->y / 2u + r) * cw + crop->x, crop->width);
    }
    return VE_BACKEND_OK;
}

static void FakeClose(ve_backend *b)
{
    FAKE *s = Self(b);
    s->open = 0;
    s->configured = 0;
    memset(s->written, 0, sizeof(s->written));
}

static void FakeDestroy(ve_backend *b)
{
    FAKE *s = Self(b);
    free(s->pool);
    free(s);
}

static const ve_backend_ops kFakeOps = { FakeOpen, FakeQuery, FakeConfigure, FakeDecodeSlice, FakeReadFrame, FakeClose,
                                         FakeDestroy };

int ve_backend_fake_create(const ve_backend_fake_params *params, ve_backend **out)
{
    *out = NULL;
    FAKE *s = (FAKE *)calloc(1, sizeof(*s));
    if (!s) return VE_BACKEND_NO_MEMORY;
    s->base.ops = &kFakeOps;
    if (params) s->prm = *params;
    *out = &s->base;
    return VE_BACKEND_OK;
}

uint32_t ve_backend_fake_pictures(const ve_backend *b) { return ConstSelf(b)->pictures; }
uint32_t ve_backend_fake_opens(const ve_backend *b) { return ConstSelf(b)->opens; }
uint32_t ve_backend_fake_configures(const ve_backend *b) { return ConstSelf(b)->configures; }
int ve_backend_fake_is_open(const ve_backend *b) { return ConstSelf(b)->open; }

/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_VE_HW_ENC_HEVC_H
#define SUNXI_VE_HW_ENC_HEVC_H
#include "ve_hw_enc.h"

/* Scratch for HEVC +0x9c, +0x60/64 and +0xa8, in that order. */
bool SunxiVeEncHevcWorkSizes(uint32_t width, uint32_t height, uint32_t sizes[3]);

/* Annex B VPS/SPS/PPS. Visible size in luma samples, Main 8-bit 4:2:0.
 * Returns zero for invalid geometry, unsupported level or insufficient room. */
uint32_t SunxiVeEncHevcHeaders(uint8_t *dst, uint32_t capacity, uint32_t width,
                              uint32_t height, uint8_t levelIdc);
uint32_t SunxiVeEncHevcPrefix(uint8_t *dst, uint32_t capacity, uint32_t width,
                              uint32_t height, uint8_t levelIdc, const VE_ENC_RATE *rate, bool predicted);
/* work[3] is the previous motion table. work[4] holds per-CTU control data. */
#define SUNXI_VE_HEVC_CONTROL_BYTES(w,h) ((((w)+127u)/128u)*96u*(((h)+31u)/32u))
bool SunxiVeEncHevcStart(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_PICTURE *f, const uint64_t work[5], const uint8_t *headers, uint32_t length);
#endif

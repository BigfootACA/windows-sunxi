/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_VE_HW_ENC_JPEG_H
#define SUNXI_VE_HW_ENC_JPEG_H
#include "ve_hw_enc.h"

/* SOI through SOS inclusive. The entropy payload follows in the same buffer. */
#define VE_JPEG_HEADER_BYTES 623u
#define VE_JPEG_START 0x10008u

/* Called before arming the completion IRQ. Produce baseline 4:2:0 using
 * the hardware bit writer. Quality is independent of the AVC QP. */
bool SunxiVeEncJpegPrepare(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_PICTURE *f, uint32_t quality);
/* Hardware reports a bit count without EOI. Return the completed file size. */
uint32_t SunxiVeEncJpegFinish(uint8_t *dst, uint32_t capacity, uint32_t bits);
#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
/* cc -std=c11 -Wall -Wextra -Werror test_ve_hw_enc_jpeg.c ve_hw_enc.c ve_hw_enc_jpeg.c -ljpeg -o test-jpeg */
#include "ve_hw_enc_jpeg.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>

typedef struct {
    uint8_t data[VE_JPEG_HEADER_BYTES+3u];
    uint32_t count, qcount, byte, polls, writes;
    uint32_t sram[128], regs[0x400];
    bool stuck;
} Capture;

static uint32_t Read(void *ctx, uint32_t off)
{
    Capture *c = ctx;
    if (off == 0x800u) return 0x41u;
    assert(off == 0xb1cu);
    ++c->polls;
    return c->stuck ? 0u : 0x200u;
}

static void Write(void *ctx, uint32_t off, uint32_t val)
{
    Capture *c = ctx;
    assert(!(off & 3u) && (off == 0x800u || (off >= 0xa00u && off < 0xc00u)));
    c->regs[off/4u] = val;
    ++c->writes;
    if (off == 0xb20u) c->byte = val;
    if (off == 0xb18u && val != 0x10000u) {
        assert(val == 0x10801u && c->byte < 256u && c->count < VE_JPEG_HEADER_BYTES);
        c->data[c->count++] = (uint8_t)c->byte;
    }
    if (off == 0xbe4u) {
        assert(c->qcount < 128u);
        c->sram[c->qcount++] = val;
    }
}

static void Compare(Capture *c, unsigned width, unsigned height, unsigned quality)
{
    struct jpeg_compress_struct j;
    struct jpeg_error_mgr err;
    unsigned char *reference = NULL;
    unsigned long size = 0;
    j.err = jpeg_std_error(&err);
    jpeg_create_compress(&j);
    jpeg_mem_dest(&j, &reference, &size);
    j.image_width = width;
    j.image_height = height;
    j.input_components = 3;
    j.in_color_space = JCS_RGB;
    jpeg_set_defaults(&j);
    jpeg_set_quality(&j, (int)quality, TRUE);
    jpeg_start_compress(&j, TRUE);
    for (unsigned i = 0; i < 128u; ++i) {
        const unsigned div = j.quant_tbl_ptrs[i/64u]->quantval[i%64u];
        unsigned reciprocal = 65536u / div + 1u;
        if (reciprocal > 65535u) reciprocal = 65535u;
        assert(c->sram[i] == ((div/2u << 16) | reciprocal));
    }
    JSAMPROW row = calloc(width, 3u);
    assert(row);
    while (j.next_scanline < j.image_height) {
        const JDIMENSION done = jpeg_write_scanlines(&j, &row, 1);
        assert(done == 1);
    }
    jpeg_finish_compress(&j);
    assert(size > c->count && !memcmp(c->data, reference, c->count));
    jpeg_destroy_compress(&j);
    free(row);
    free(reference);
}

int main(void)
{
    Capture c = {0};
    SUNXI_VE_HW_IO io = {&c, Read, Write};
    SUNXI_VE_ENC_PICTURE f = {0};
    f.Seq = (SUNXI_VE_ENC_SEQ){318,178,66,40,0,false};
    f.LumaStride = 320;
    f.SrcY = 0x40000000; f.SrcC = f.SrcY + 320u * 192u;
    f.BsStart = 0x47000000; f.BsEnd = 0x47400000;
    assert(SunxiVeEncIoValid(&f) && !SunxiVeEncPictureValid(&f));
    f.Predicted = true;
    assert(!SunxiVeEncJpegPrepare(&io, &f, 80));
    f.Predicted = false;
    f.SrcC++;
    assert(!SunxiVeEncJpegPrepare(&io, &f, 80));
    f.SrcC--;
    assert(!SunxiVeEncJpegPrepare(&io, &f, 0));
    assert(!SunxiVeEncJpegPrepare(&io, &f, 101));
    f.BsOffset = 1;
    assert(!SunxiVeEncJpegPrepare(&io, &f, 80));
    f.BsOffset = 0;
    assert(!c.writes);
    c.stuck = true;
    assert(!SunxiVeEncJpegPrepare(&io, &f, 80));
    assert(c.polls == 10000 && c.count == 1 && !c.qcount);
    for (unsigned quality = 1; quality <= 100; ++quality) {
        memset(&c, 0, sizeof(c));
        assert(SunxiVeEncJpegPrepare(&io, &f, quality));
        assert(c.count == VE_JPEG_HEADER_BYTES && c.qcount == 128);
        assert(c.regs[0x800/4] == 0x81 && c.regs[0xa00/4] == 0x280017);
        assert(c.regs[0xb80/4] == 0x470000 && c.regs[0xb84/4] == 0x473fff);
        assert(c.regs[0xb8c/4] == (0x400000u-2u)*8u);
        Compare(&c, f.Seq.Width, f.Seq.Height, quality);
    }
    const uint32_t bits = (c.count + 1u) * 8u;
    assert(!SunxiVeEncJpegFinish(c.data, sizeof(c.data), bits-1));
    assert(!SunxiVeEncJpegFinish(c.data, sizeof(c.data)-1, bits));
    assert(!SunxiVeEncJpegFinish(c.data, sizeof(c.data), bits-8));
    assert(SunxiVeEncJpegFinish(c.data, sizeof(c.data), bits) == sizeof(c.data));
    assert(c.data[c.count+1] == 0xff && c.data[c.count+2] == 0xd9);
    puts("JPEG 4:2:0 headers match libjpeg at qualities 1..100, SRAM, timeout and EOI bounds passed");
    return 0;
}

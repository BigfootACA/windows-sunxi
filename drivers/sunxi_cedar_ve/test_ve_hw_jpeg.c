/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the JPEG register layer (ve_hw_jpeg.c) against a model of the
 * register file: values compared with out/ref/ve-notes/mjpeg-a733-programming.md
 * §2 (literal offsets and bits here), the order of the writes that matter
 * (format before the tables, the start last), the checks driven to every
 * refusal and the interrupt status normalisation.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw_jpeg.c test_ve_hw_jpeg.c -o t && ./t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];
    uint32_t iq[128];
    unsigned iqCount;
    uint32_t sram[512];
    unsigned sramCount;
    uint32_t sramOffsetWrites;
    uint32_t triggers[4];
    unsigned triggerCount;
    uint32_t triggerAtFirstIq;
    uint32_t ctrlAtStart;
    unsigned writesAfterStart;
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off) { return ((MOCK *)ctx)->regs[off / 4u]; }

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (m->triggerCount && (m->triggers[m->triggerCount - 1] & 0xFu)) m->writesAfterStart++;
    if (off == 0x180u) {
        if (m->iqCount == 0) m->triggerAtFirstIq = m->triggerCount ? m->triggers[m->triggerCount - 1] : 0;
        if (m->iqCount < 128) m->iq[m->iqCount++] = v;
        return;
    }
    if (off == 0x1E4u) { if (m->sramCount < 512) m->sram[m->sramCount++] = v; return; }
    if (off == 0x1E0u) { m->sramOffsetWrites++; m->sramCount = v; return; }
    if (off == 0x11Cu) { m->regs[off / 4u] &= ~v; return; }
    if (off == 0x118u) {
        if (m->triggerCount < 4) m->triggers[m->triggerCount++] = v;
        if (v & 0xFu) m->ctrlAtStart = m->regs[0x114u / 4u];
        return;
    }
    m->regs[off / 4u] = v;
}

static unsigned failures;
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)
#define R(off) (m->regs[(off) / 4u])

/* 1280 x 720 4:2:2 (MCU 16 x 8): 80 x 90 MCUs, restart every 80 MCUs. */
static void Make(SUNXI_VE_JPEG_DESC *d, SUNXI_VE_JPEG_EXTENTS *e)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_JPEG_PARAMS *p = &d->Jpeg;
    p->Format = SUNXI_VE_JPEG_422; p->RestartInterval = 80;
    p->McuColumns = 80; p->McuRows = 90;
    for (unsigned i = 0; i < 64; ++i) { p->QuantLuma[i] = (uint8_t)(1 + i); p->QuantChroma[i] = (uint8_t)(200 - i); }
    for (unsigned i = 0; i < 512; ++i) p->Huffman[i] = 0x01000000u * (i & 0xFF) + i;
    p->Output.LumaPhys = 0x50000000u; p->Output.ChromaPhys = 0x50000000u + 1280u * 720u;
    d->BitstreamPhys = 0x40000020u; d->BitstreamBytes = 100000; d->DataOffset = 623; d->Pitch = 1280;
    e->Bitstream = 100064; e->Luma = 1280u * 720u; e->Chroma = 1280u * 360u;
}

static void TestPicture(void)
{
    SUNXI_VE_JPEG_DESC d; SUNXI_VE_JPEG_EXTENTS e;
    Make(&d, &e);
    EXPECT_EQ(SunxiVeHwJpegCheckPicture(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwJpegPictureFits(&d, &e), 1);
    e.Chroma -= 1; EXPECT_EQ(SunxiVeHwJpegPictureFits(&d, &e), 0);
    e.Chroma += 1; e.Luma -= 1; EXPECT_EQ(SunxiVeHwJpegPictureFits(&d, &e), 0);
    e.Luma += 1; e.Bitstream -= 1; EXPECT_EQ(SunxiVeHwJpegPictureFits(&d, &e), 0);

    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    m->regs[0x0ECu / 4u] = 0x30077u;
    EXPECT_EQ(SunxiVeHwJpegStartPicture(&io, SUNXI_VE_QUIRKS_DEFAULT, &d), 1);
    EXPECT_EQ(R(0x000), (3u << 16) | (1u << 20));
    EXPECT_EQ(R(0x1C0), 80u);
    EXPECT_EQ(m->triggerCount, 2);
    EXPECT_EQ(m->triggers[0], (3u << 24) | (2u << 27));            /* byte 3 = 2 << 3 | 3, as mjhal:392 */
    EXPECT_EQ(m->triggerAtFirstIq, m->triggers[0]);                /* the format is set before the tables */
    EXPECT_EQ(m->iqCount, 128);
    EXPECT_EQ(m->iq[0], (1u << 14) | 1u);
    EXPECT_EQ(m->iq[63], (1u << 14) | (63u << 8) | 64u);
    EXPECT_EQ(m->iq[64], 200u);
    EXPECT_EQ(m->iq[127], (63u << 8) | 137u);
    EXPECT_EQ(R(0x1CC), 0x50000000u);
    EXPECT_EQ(R(0x1D0), 0x50000000u + 1280u * 720u);
    EXPECT_EQ(R(0x1B8), (89u << 16) | 79u);
    EXPECT_EQ(R(0x1D4), 0u);
    EXPECT_EQ(m->sramOffsetWrites, 1);
    EXPECT_EQ(m->sramCount, 512);
    EXPECT_EQ(m->sram[0], 0u);
    EXPECT_EQ(m->sram[511], 0xFF000000u + 511u);
    EXPECT_EQ(R(0x134), 0x40000020u + 100000u);
    /* linear NV12 through the rotate/scale output; 4:2:2 forced to 4:2:0 (bit 18) */
    EXPECT_EQ(m->ctrlAtStart, 0x180u | 0x40000u | 0x7Cu);
    EXPECT_EQ(R(0x0C4), 1280u * 720u / 4u);
    EXPECT_EQ(R(0x0C8), 1280u | (640u << 16));
    EXPECT_EQ(R(0x0EC), 0x30000u | (4u << 4) | 4u);
    EXPECT_EQ(R(0x0E8), (1u << 30) | (1u << 29) | (1280u * 720u / 4u));
    EXPECT_EQ(R(0x0CC), 1280u | (640u << 16));
    EXPECT_EQ(R(0x12C), 623u * 8u);
    EXPECT_EQ(R(0x130), 100000u * 8u);
    EXPECT_EQ(R(0x128), 0x40000020u | 4u | 0x70000000u);
    EXPECT_EQ(m->triggers[1], (3u << 24) | (2u << 27) | 0x0Eu);
    EXPECT_EQ(m->writesAfterStart, 0);

    /* 4:2:0 grey-flagged, 4:1:1: no bit 18; grey sets RESTART bit 31; last-byte VLD_END */
    memset(m, 0, sizeof(*m));
    d.Jpeg.Format = SUNXI_VE_JPEG_420; d.Jpeg.Grey = 1; d.Jpeg.McuRows = 45; d.Jpeg.RestartInterval = 0;
    EXPECT_EQ(SunxiVeHwJpegCheckPicture(&d), SunxiVeSliceOk);
    SunxiVeHwJpegStartPicture(&io, SUNXI_VE_QUIRK_VLD_END_LAST_BYTE, &d);
    EXPECT_EQ(R(0x1C0), 1u << 31);
    EXPECT_EQ(m->ctrlAtStart, 0x180u | 0x7Cu);
    EXPECT_EQ(m->triggers[1], (3u << 24) | 0x0Eu);
    EXPECT_EQ(R(0x134), 0x40000020u + 99999u);
    /* A7Z, 320x240 MJPEG with VE translation disabled. */
    memset(m, 0, sizeof(*m));
    d.BitstreamPhys = 0xFBBD0000u;
    d.BitstreamBytes = 8891u;
    EXPECT_EQ(SunxiVeHwJpegCheckPicture(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwJpegStartPicture(&io, 0, &d), 1);
    EXPECT_EQ(R(0x128), 0x7BBD000Fu);
    EXPECT_EQ(R(0x134), 0xFBBD22BBu);
    memset(m, 0, sizeof(*m));
    d.Jpeg.Format = SUNXI_VE_JPEG_444; d.Jpeg.Grey = 0; d.Jpeg.McuColumns = 160; d.Jpeg.McuRows = 90;
    SunxiVeHwJpegStartPicture(&io, 0, &d);
    EXPECT_EQ(m->ctrlAtStart, 0x180u | 0x40000u | 0x7Cu);
    EXPECT_EQ(m->triggers[1], (3u << 24) | (3u << 27) | 0x0Eu);
    free(m);
}

static void TestGeometry(void)
{
    const uint32_t w[6] = { 16, 32, 16, 8, 8, 8 }, h[6] = { 16, 8, 8, 8, 16, 8 };
    for (uint32_t f = 0; f < 6; ++f) {
        EXPECT_EQ(SunxiVeHwJpegMcuWidth(f), w[f]);
        EXPECT_EQ(SunxiVeHwJpegMcuHeight(f), h[f]);
    }
    EXPECT_EQ(SunxiVeHwJpegMcuWidth(6), 0);
    /* 4:2:2T 1280 x 720: 160 x 45 MCUs, 720 rows */
    SUNXI_VE_JPEG_DESC d; SUNXI_VE_JPEG_EXTENTS e;
    Make(&d, &e);
    d.Jpeg.Format = SUNXI_VE_JPEG_422T; d.Jpeg.McuColumns = 160; d.Jpeg.McuRows = 45;
    EXPECT_EQ(SunxiVeHwJpegCheckPicture(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwJpegPictureFits(&d, &e), 1);
    d.Jpeg.McuRows = 46; EXPECT_EQ(SunxiVeHwJpegPictureFits(&d, &e), 0);
}

static void TestRefusals(void)
{
    SUNXI_VE_JPEG_DESC d; SUNXI_VE_JPEG_EXTENTS e;
#define REFUSE(stmt, want) do { Make(&d, &e); stmt; EXPECT_EQ(SunxiVeHwJpegCheckPicture(&d), want); } while (0)
    EXPECT_EQ(SunxiVeHwJpegCheckPicture(NULL), SunxiVeSliceBadArgument);
    REFUSE(d.Jpeg.Format = 6, SunxiVeSliceUnsupported);
    REFUSE(d.Jpeg.Grey = 2, SunxiVeSliceBadValue);
    REFUSE(d.Jpeg.McuColumns = 0, SunxiVeSliceUnsupported);
    REFUSE(d.Jpeg.McuRows = 0, SunxiVeSliceUnsupported);
    REFUSE((d.Jpeg.McuColumns = 1025, d.Pitch = 16400), SunxiVeSliceUnsupported);     /* 16400 pixels */
    REFUSE(d.Jpeg.McuRows = 2049, SunxiVeSliceUnsupported);                           /* 16392 rows */
    REFUSE(d.Jpeg.QuantLuma[9] = 0, SunxiVeSliceBadValue);
    REFUSE(d.Jpeg.QuantChroma[63] = 0, SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamBytes = 1, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamBytes = 16u * 1024u * 1024u + 1u, SunxiVeSliceBadArgument);
    REFUSE(d.DataOffset = 100000, SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys += 4, SunxiVeSliceBadAlignment);
    REFUSE(d.BitstreamPhys = 0xFFFF0000u, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Pitch = 1264, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 1288, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 0x10000, SunxiVeSliceBadValue);
    REFUSE(d.Jpeg.Output.LumaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Jpeg.Output.ChromaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Jpeg.Output.ChromaPhys += 128, SunxiVeSliceBadAlignment);
    REFUSE(d.Jpeg.Output.LumaPhys = 0x100000000ull, SunxiVeSliceAddressAbove4G);
#undef REFUSE
}

static void TestIrq(void)
{
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    R(0x114) = 0x40180u | 0x7Cu;
    R(0x11C) = 0;
    EXPECT_EQ(SunxiVeHwJpegAckIrq(&io), 0);
    EXPECT_EQ(R(0x114), 0x40180u | 0x7Cu);                         /* not ours: left alone */
    R(0x11C) = 1u << 3;                                            /* rotate/scale output done only */
    EXPECT_EQ(SunxiVeHwJpegAckIrq(&io), 1u);
    EXPECT_EQ(R(0x114), 0x40180u);
    EXPECT_EQ(R(0x11C), 0u);
    R(0x11C) = 1u | (1u << 20) | (1u << 3);                        /* done with a restart error: an error */
    EXPECT_EQ(SunxiVeHwJpegAckIrq(&io), 3u);
    EXPECT_EQ(R(0x11C), 0u);
    R(0x11C) = (1u << 2) | (1u << 8);                              /* data request, VLD busy */
    EXPECT_EQ(SunxiVeHwJpegAckIrq(&io), 4u);
    EXPECT_EQ(R(0x11C), 1u << 8);
    R(0x000) = 0x30001u; R(0x114) = 0x40180u | 0x7Cu; R(0x11C) = 0xFu;
    SunxiVeHwJpegQuiesce(&io);
    EXPECT_EQ(R(0x000), 0x30000u);
    EXPECT_EQ(R(0x114), 0x40080u);
    EXPECT_EQ(R(0x11C), 0u);
    free(m);
}

int main(void)
{
    TestPicture();
    TestGeometry();
    TestRefusals();
    TestIrq();
    if (failures) { printf("%u failure(s)\n", failures); return 1; }
    printf("test_ve_hw_jpeg: all passed\n");
    return 0;
}

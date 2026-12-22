/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the MPEG-1/2 register layer (ve_hw_mpeg12.c) against a model
 * of the register file: each value compared with the field layout of
 * cedrus_regs.h as restated in ve_hw.h, the checks driven to every refusal.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw.c ve_hw_mpeg12.c test_ve_hw_mpeg12.c -o t && ./t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];
    uint32_t iq[128];
    unsigned iqCount;
    uint32_t trigger;
    uint32_t ctrlAtTrigger;
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off) { return ((MOCK *)ctx)->regs[off / 4u]; }

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (off == SUNXI_VE_MPEG_IQ_INPUT) {
        if (m->iqCount < 128) m->iq[m->iqCount++] = v;
        return;
    }
    if (off == SUNXI_VE_MPEG_STATUS) { m->regs[off / 4u] &= ~v; return; }
    if (off == SUNXI_VE_MPEG_TRIGGER) { m->trigger = v; m->ctrlAtTrigger = m->regs[SUNXI_VE_MPEG_CTRL / 4u]; return; }
    m->regs[off / 4u] = v;
}

static unsigned failures;
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)

static void Make(SUNXI_VE_MPEG12_DESC *d, SUNXI_VE_MPEG12_EXTENTS *e)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_MPEG12_PARAMS *p = &d->Mpeg;
    p->PictureCodingType = SUNXI_VE_MPEG_PIC_B;
    p->PictureStructure = SUNXI_VE_MPEG_FRAME;
    p->WidthInMbs = 45; p->HeightInMbs = 36;             /* 720 x 576 */
    p->FCode[0][0] = 2; p->FCode[0][1] = 3; p->FCode[1][0] = 4; p->FCode[1][1] = 5;
    p->IntraDcPrecision = 2; p->TopFieldFirst = 1; p->ConcealmentMotionVectors = 1; p->QScaleType = 1;
    p->IntraVlcFormat = 1; p->AlternateScan = 1;
    for (unsigned i = 0; i < 64; ++i) { p->IntraMatrix[i] = (uint8_t)(8 + i); p->NonIntraMatrix[i] = 16; }
    for (unsigned k = 0; k < 3; ++k) {
        p->Frames[k].LumaPhys = 0x50000000ull + 0x100000ull * k;
        p->Frames[k].ChromaPhys = p->Frames[k].LumaPhys + 768u * 576u;
        e->Frames[k].Luma = 768u * 576u * 3u / 2u;
        e->Frames[k].Chroma = 768u * 576u / 2u;
    }
    d->BitstreamPhys = 0x40000010u; d->BitstreamBytes = 5000; d->Pitch = 768;
    e->Bitstream = 5064;
}

static void TestFrame(void)
{
    SUNXI_VE_MPEG12_DESC d; SUNXI_VE_MPEG12_EXTENTS e;
    Make(&d, &e);
    EXPECT_EQ(SunxiVeHwMpeg12CheckPicture(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwMpeg12PictureFits(&d, &e), 1);
    e.Bitstream = 5063; EXPECT_EQ(SunxiVeHwMpeg12PictureFits(&d, &e), 0);
    e.Bitstream = 5064; e.Frames[2].Chroma -= 1; EXPECT_EQ(SunxiVeHwMpeg12PictureFits(&d, &e), 0);

    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    m->regs[SUNXI_VE_BUF_CTRL / 4u] = 5;
    SunxiVeHwMpeg12StartPicture(&io, SUNXI_VE_QUIRKS_DEFAULT, &d);
    EXPECT_EQ(m->regs[SUNXI_VE_MODE / 4u], (3u << 16) | (1u << 20));
    EXPECT_EQ(m->regs[SUNXI_VE_BUF_CTRL / 4u], 0);
    EXPECT_EQ(m->regs[SUNXI_VE_PRIMARY_STRIDE / 4u], 768u | (384u << 16));
    EXPECT_EQ(m->iqCount, 128);
    EXPECT_EQ(m->iq[0], 0x4000u | 8u);
    EXPECT_EQ(m->iq[63], 0x4000u | (63u << 8) | 71u);
    EXPECT_EQ(m->iq[64], 16u);
    EXPECT_EQ(m->iq[127], (63u << 8) | 16u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_PIC_HDR / 4u],
              (3u << 28) | (2u << 24) | (3u << 20) | (4u << 16) | (5u << 12) | (2u << 10) | (3u << 8) | 0x80u | 0x20u |
                  0x10u | 0x08u | 0x04u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_CODED_SIZE / 4u], (45u << 8) | 36u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_BOUND_SIZE / 4u], (720u << 16) | 576u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_REC_LUMA / 4u], 0x50000000u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_FWD_LUMA / 4u], 0x50100000u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_BWD_CHROMA / 4u], 0x50200000u + 768u * 576u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_VLD_LEN / 4u], 40000u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_VLD_ADDR / 4u], 0x00000010u | 0x4u | (7u << 28));
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_VLD_END / 4u], 0x40000010u + 5000u);
    EXPECT_EQ(m->ctrlAtTrigger, 0x800001B8u);
    EXPECT_EQ(m->trigger, 0x8200000Fu);
    /* the picture through the rotate/scale output at 1:1 into the current frame, linear NV12 */
    EXPECT_EQ(m->regs[SUNXI_VE_JPEG_OUT_LUMA / 4u], m->regs[SUNXI_VE_MPEG_REC_LUMA / 4u]);
    EXPECT_EQ(m->regs[SUNXI_VE_JPEG_OUT_CHROMA / 4u], m->regs[SUNXI_VE_MPEG_REC_CHROMA / 4u]);
    EXPECT_EQ(m->regs[SUNXI_VE_JPEG_SCALE / 4u], 0u);
    EXPECT_EQ(m->regs[SUNXI_VE_PRIMARY_OUT_FMT / 4u] & 0x77u, 0x44u);
    EXPECT_EQ(m->regs[SUNXI_VE_SECONDARY_OUT / 4u], (3u << 29) | (768u * 576u / 4u));
    EXPECT_EQ(m->regs[SUNXI_VE_SECONDARY_STRIDE / 4u], 768u | (384u << 16));
    free(m);
}

static void TestFieldAndMpeg1(void)
{
    SUNXI_VE_MPEG12_DESC d; SUNXI_VE_MPEG12_EXTENTS e;
    Make(&d, &e);
    SUNXI_VE_MPEG12_PARAMS *p = &d.Mpeg;
    /* the second (bottom) field of a P frame: no forward reference given, backward = current */
    p->PictureCodingType = SUNXI_VE_MPEG_PIC_P;
    p->PictureStructure = SUNXI_VE_MPEG_BOTTOM_FIELD;
    p->SecondField = 1;
    p->TopFieldFirst = 0;
    p->Frames[1].LumaPhys = p->Frames[1].ChromaPhys = 0;
    p->Frames[2].LumaPhys = p->Frames[2].ChromaPhys = 0;
    EXPECT_EQ(SunxiVeHwMpeg12CheckPicture(&d), SunxiVeSliceOk);
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    SunxiVeHwMpeg12StartPicture(&io, 0, &d);
    EXPECT_EQ((m->regs[SUNXI_VE_MPEG_PIC_HDR / 4u] >> 8) & 3u, 2u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_PIC_HDR / 4u] & 0x80u, 0x80u);    /* top field first: the bottom one is second */
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_CODED_SIZE / 4u], (45u << 8) | 18u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_BOUND_SIZE / 4u], (720u << 16) | 288u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_FWD_LUMA / 4u], 0x50000000u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_BWD_LUMA / 4u], 0x50000000u);
    /* first top field */
    p->PictureStructure = SUNXI_VE_MPEG_TOP_FIELD; p->SecondField = 0; p->PictureCodingType = SUNXI_VE_MPEG_PIC_I;
    SunxiVeHwMpeg12StartPicture(&io, 0, &d);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_PIC_HDR / 4u] & 0x80u, 0x80u);
    p->PictureStructure = SUNXI_VE_MPEG_BOTTOM_FIELD;
    SunxiVeHwMpeg12StartPicture(&io, 0, &d);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_PIC_HDR / 4u] & 0x80u, 0u);       /* bottom field first */

    /* MPEG-1 */
    Make(&d, &e);
    p->Mpeg1 = 1; p->IntraDcPrecision = 0; p->AlternateScan = 1; p->QScaleType = 1;
    p->FCode[0][0] = p->FCode[0][1] = 3; p->FCode[1][0] = p->FCode[1][1] = 7; p->FullPelBackward = 1;
    EXPECT_EQ(SunxiVeHwMpeg12CheckPicture(&d), SunxiVeSliceOk);
    SunxiVeHwMpeg12StartPicture(&io, 0, &d);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_PIC_HDR / 4u],
              (3u << 28) | (3u << 24) | (3u << 20) | (7u << 16) | (7u << 12) | 0x3C0u | 0x1u);
    EXPECT_EQ(m->trigger, 0x8100000Fu);
    /* interrupt */
    m->regs[SUNXI_VE_MPEG_CTRL / 4u] = 0x800000B8u;
    m->regs[SUNXI_VE_MPEG_STATUS / 4u] = 0x101u;
    EXPECT_EQ(SunxiVeHwMpeg12AckIrq(&io), 1u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_CTRL / 4u], 0x80000080u);
    EXPECT_EQ(m->regs[SUNXI_VE_MPEG_STATUS / 4u], 0x100u);
    EXPECT_EQ(SunxiVeHwMpeg12AckIrq(&io), 0u);
    free(m);
}

static void TestChecks(void)
{
    struct { int what; SUNXI_VE_SLICE_CHECK want; } c[] = {
        { 1, SunxiVeSliceUnsupported }, { 2, SunxiVeSliceUnsupported }, { 3, SunxiVeSliceBadValue },
        { 4, SunxiVeSliceBadValue }, { 5, SunxiVeSliceBadValue }, { 6, SunxiVeSliceBadValue },
        { 7, SunxiVeSliceBadValue }, { 8, SunxiVeSliceBadValue }, { 9, SunxiVeSliceBadAlignment },
        { 10, SunxiVeSliceBadArgument }, { 11, SunxiVeSliceBadValue }, { 12, SunxiVeSliceBadFrame },
        { 13, SunxiVeSliceBadFrame }, { 14, SunxiVeSliceBadAlignment }, { 15, SunxiVeSliceAddressAbove4G },
        { 16, SunxiVeSliceBadValue }, { 17, SunxiVeSliceBadFrame }, { 18, SunxiVeSliceBadValue },
        { 19, SunxiVeSliceOk },
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); ++i) {
        SUNXI_VE_MPEG12_DESC d; SUNXI_VE_MPEG12_EXTENTS e;
        Make(&d, &e);
        SUNXI_VE_MPEG12_PARAMS *p = &d.Mpeg;
        switch (c[i].what) {
        case 1: p->WidthInMbs = 256; break;
        case 2: p->PictureCodingType = 4; break;
        case 3: p->PictureStructure = 0; break;
        case 4: p->Mpeg1 = 1; p->IntraDcPrecision = 0; p->PictureStructure = 1; break;
        case 5: p->PictureStructure = 1; p->HeightInMbs = 35; break;
        case 6: p->FCode[1][1] = 10; break;
        case 7: p->FullPelForward = 1; break;
        case 8: p->IntraMatrix[5] = 0; break;
        case 9: d.BitstreamPhys += 4; break;
        case 10: d.BitstreamBytes = 0; break;
        case 11: d.Pitch = 712; break;
        case 12: p->Frames[0].LumaPhys = 0; break;
        case 13: p->Frames[2].LumaPhys = 0; p->Frames[2].ChromaPhys = 0; break;   /* B without backward */
        case 14: p->Frames[1].ChromaPhys += 16; break;
        case 15: p->Frames[1].LumaPhys = 0x100000000ull; break;
        case 16: p->SecondField = 1; break;                                     /* frame picture, second field */
        case 17: p->PictureCodingType = 2; p->Frames[1].LumaPhys = 0; break;      /* P without forward */
        case 18: p->Mpeg1 = 1; p->IntraDcPrecision = 0; p->FCode[0][0] = 9; break;
        case 19: p->FCode[1][0] = p->FCode[1][1] = 15; break;
        }
        const SUNXI_VE_SLICE_CHECK got = SunxiVeHwMpeg12CheckPicture(&d);
        if (got != c[i].want) { printf("FAIL check case %d: %d, want %d\n", c[i].what, (int)got, (int)c[i].want); failures++; }
    }
}

int main(void)
{
    TestFrame();
    TestFieldAndMpeg1();
    TestChecks();
    if (failures) { printf("%u failure(s)\n", failures); return 1; }
    printf("test_ve_hw_mpeg12: all passed\n");
    return 0;
}

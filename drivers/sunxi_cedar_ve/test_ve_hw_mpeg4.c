/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the MPEG-4 Part 2 register layer (ve_hw_mpeg4.c) against a
 * model of the register file: each value compared with the field layout of
 * the vendor's LGPL mp4_register.h as written out in
 * out/ref/ve-notes/mpeg4-a733-programming.md §2 (literal constants here, not
 * the ve_hw.h names), the checks driven to every refusal.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw_mpeg4.c test_ve_hw_mpeg4.c -o t && ./t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];
    uint32_t iq[128];
    unsigned iqCount;
    uint32_t triggers[4];
    unsigned triggerCount;
    uint32_t ctrlAtTrigger;
    unsigned writesAfterStart;
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off) { return ((MOCK *)ctx)->regs[off / 4u]; }

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (m->triggerCount && (m->triggers[m->triggerCount - 1] & 0xFu)) m->writesAfterStart++;
    if (off == 0x180u) {
        if (m->iqCount < 128) m->iq[m->iqCount++] = v;
        return;
    }
    if (off == 0x11Cu) { m->regs[off / 4u] &= ~v; return; }
    if (off == 0x118u) {
        if (m->triggerCount < 4) m->triggers[m->triggerCount++] = v;
        m->ctrlAtTrigger = m->regs[0x114u / 4u];
        return;
    }
    m->regs[off / 4u] = v;
}

static unsigned failures;
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)
#define R(off) (m->regs[(off) / 4u])

/* 720 x 576 ASP, a P-VOP: quarter-pel, MPEG matrices, interlaced, the second packet of four. */
static void Make(SUNXI_VE_MPEG4_DESC *d, SUNXI_VE_MPEG4_EXTENTS *e)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_MPEG4_PARAMS *p = &d->Mpeg4;
    p->WidthInMbs = 45; p->HeightInMbs = 36;
    p->BoundaryWidth = 720; p->BoundaryHeight = 576;
    p->VopCodingType = 1; p->FcodeForward = 2; p->FcodeBackward = 1;
    p->IntraDcVlcThr = 3; p->RoundingType = 1; p->Interlaced = 1; p->TopFieldFirst = 1;
    p->AlternateVerticalScan = 1; p->QuarterSample = 1; p->QuantType = 1;
    p->QpelRounding = SUNXI_VE_MPEG4_QPEL_DIVX503;
    for (unsigned i = 0; i < 64; ++i) { p->IntraMatrix[i] = (uint8_t)(8 + i); p->NonIntraMatrix[i] = (uint8_t)(16 + (i & 7)); }
    for (unsigned k = 0; k < 3; ++k) {
        p->Frames[k].LumaPhys = 0x50000000ull + 0x100000ull * k;
        p->Frames[k].ChromaPhys = p->Frames[k].LumaPhys + 720u * 576u;
        e->Frames[k].Luma = 720u * 576u;
        e->Frames[k].Chroma = 720u * 576u / 2u;
    }
    p->Frames[2].LumaPhys = p->Frames[2].ChromaPhys = 0;     /* a P-VOP names no backward reference */
    p->MbInfoPhys = 0x60000000u; p->DcAcPhys = 0x60020000u; p->NotCodedPhys = 0x60030000u;
    e->MbInfo = 2048u * 36u; e->DcAc = 64u * 46u; e->NotCoded = 16u * 36u;
    d->BitstreamPhys = 0x40000010u; d->BitstreamBytes = 6000; d->Pitch = 720;
    d->StartBit = 12345; d->FirstMb = 405; d->MbCount = 400; d->Quantizer = 7;
    e->Bitstream = 6064;
}

static void TestPacket(void)
{
    SUNXI_VE_MPEG4_DESC d; SUNXI_VE_MPEG4_EXTENTS e;
    Make(&d, &e);
    EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 1);

    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    m->regs[0x050u / 4u] = 0xF5u;
    m->regs[0x0ECu / 4u] = 0x77u;
    EXPECT_EQ(SunxiVeHwMpeg4StartPacket(&io, SUNXI_VE_QUIRKS_DEFAULT, &d), 1);
    EXPECT_EQ(R(0x000), (3u << 16) | (1u << 20));                 /* MPEG engine, DDR 128, REC 2 MB */
    EXPECT_EQ(R(0x050), 0xF0u);
    EXPECT_EQ(R(0x0EC), 0x44u);                                   /* primary and secondary (rotate/scale) out NV12 */
    EXPECT_EQ(R(SUNXI_VE_SECONDARY_OUT), (1u << 30) | (1u << 29) | (720u * 576u / 4u));
    EXPECT_EQ(R(SUNXI_VE_SECONDARY_STRIDE), 720u | (360u << 16));
    EXPECT_EQ(R(SUNXI_VE_JPEG_OUT_LUMA), 0x50000000u);            /* rotate/scale output = the current frame */
    EXPECT_EQ(R(SUNXI_VE_JPEG_OUT_CHROMA), 0x50000000u + 720u * 576u);
    EXPECT_EQ(R(SUNXI_VE_JPEG_SCALE), 0u);
    EXPECT_EQ(R(0x0C4), 720u * 576u / 4u);
    EXPECT_EQ(R(0x0C8), 720u | (360u << 16));
    EXPECT_EQ(m->iqCount, 128);
    EXPECT_EQ(m->iq[0], 0x4000u | 8u);
    EXPECT_EQ(m->iq[63], 0x4000u | (63u << 8) | 71u);
    EXPECT_EQ(m->iq[64], 16u);
    EXPECT_EQ(m->iq[127], (63u << 8) | 23u);
    /* MVOPHR: fcode_b 1, fcode_f 2 << 3, alt 6, tff 7, dc_thr 3 << 8, rnd 17, P << 18, qpel 23, quant 24, interlaced 30 */
    EXPECT_EQ(R(0x104), 1u | (2u << 3) | (1u << 6) | (1u << 7) | (3u << 8) | (1u << 17) | (1u << 18) | (1u << 23) |
                            (1u << 24) | (1u << 30));
    EXPECT_EQ(R(0x108), 36u | (45u << 8) | (46u << 16));
    EXPECT_EQ(R(0x10C), 576u | (720u << 16));
    EXPECT_EQ(R(0x110), 9u | (0u << 8));                           /* MB 405 = row 9, column 0 */
    EXPECT_EQ(R(0x184), 7u);
    /* CTRL: IRQs 3..5, no reconstruction 7, rotate/scale out 8, NCF out 12, QP/AC/DC 14, fld qpel 1 << 20, mv1 2 << 22, mv4 1 << 24, cache 31 */
    EXPECT_EQ(m->ctrlAtTrigger, 0x180u | 0x38u | (1u << 12) | (1u << 14) | (1u << 20) | (2u << 22) | (1u << 24) | (1u << 31));
    EXPECT_EQ(R(0x148), 0x50000000u);
    EXPECT_EQ(R(0x14C), 0x50000000u + 720u * 576u);
    EXPECT_EQ(R(0x150), 0x50100000u);
    EXPECT_EQ(R(0x158), 0x50000000u);                              /* no backward reference: the current frame */
    EXPECT_EQ(R(0x138), 0x60000000u);
    EXPECT_EQ(R(0x13C), 0x60020000u);
    EXPECT_EQ(R(0x144), 0x60030000u);
    EXPECT_EQ(R(0x124), 0u);
    EXPECT_EQ(R(0x1C8), 0u);
    EXPECT_EQ(R(0x1C4), 0u);
    EXPECT_EQ(R(0x12C), 12345u);
    EXPECT_EQ(R(0x130), ((6000u * 8u - 12345u) + 31u) & ~31u);
    EXPECT_EQ(R(0x134), 0x40000010u + 6000u);
    EXPECT_EQ(R(0x128), 0x40000010u | 4u | 0x70000000u);
    EXPECT_EQ(m->triggerCount, 2);
    EXPECT_EQ(m->triggers[0], 4u << 24);                           /* format, no start */
    EXPECT_EQ(m->triggers[1], 0xDu | (400u << 8) | (4u << 24) | (1u << 31));
    EXPECT_EQ(m->writesAfterStart, 0);

    /* VLD_END on the last byte with the quirk */
    memset(m, 0, sizeof(*m));
    SunxiVeHwMpeg4StartPacket(&io, SUNXI_VE_QUIRK_VLD_END_LAST_BYTE, &d);
    EXPECT_EQ(R(0x134), 0x40000010u + 5999u);
    for (uint32_t hi = 0; hi < 16u; ++hi) {
        memset(m, 0, sizeof(*m));
        d.BitstreamPhys = (hi << 28) | 0x01234560u;
        EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(&d), SunxiVeSliceOk);
        EXPECT_EQ(SunxiVeHwMpeg4StartPacket(&io, 0, &d), 1);
        EXPECT_EQ(R(0x128), 0x71234560u | hi);
        EXPECT_EQ(R(0x134), (uint32_t)d.BitstreamPhys + 6000u);
    }
    free(m);
}

static void TestBAndSprite(void)
{
    SUNXI_VE_MPEG4_DESC d; SUNXI_VE_MPEG4_EXTENTS e;
    Make(&d, &e);
    SUNXI_VE_MPEG4_PARAMS *p = &d.Mpeg4;
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };

    /* B-VOP, XviD rounding: mv1 0, mv4 0, fld 1; co-located S; TRB/TRD frame and field; no NCF output */
    p->VopCodingType = 2; p->ColocatedVopType = 3; p->FcodeBackward = 3; p->QpelRounding = SUNXI_VE_MPEG4_QPEL_XVID;
    p->Frames[2].LumaPhys = 0x50200000u; p->Frames[2].ChromaPhys = 0x50200000u + 720u * 576u;
    p->Trd = 300; p->Trb = 100; p->TrdField = 30; p->TrbField = 10;
    EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(&d), SunxiVeSliceOk);
    SunxiVeHwMpeg4StartPacket(&io, 0, &d);
    EXPECT_EQ((R(0x104) >> 18) & 3u, 2u);
    EXPECT_EQ((R(0x104) >> 28) & 3u, 3u);
    EXPECT_EQ(R(0x104) & 7u, 3u);
    EXPECT_EQ(m->ctrlAtTrigger, 0x180u | 0x38u | (1u << 14) | (1u << 20) | (1u << 31));
    EXPECT_EQ(R(0x124), 300u | (100u << 16));
    EXPECT_EQ(R(0x120), 30u | (10u << 8));
    EXPECT_EQ(R(0x158), 0x50200000u);

    /* B, DivX: mv1 1, mv4 2, fld 1 */
    memset(m, 0, sizeof(*m));
    p->QpelRounding = SUNXI_VE_MPEG4_QPEL_DIVX_OLD;
    SunxiVeHwMpeg4StartPacket(&io, 0, &d);
    EXPECT_EQ(m->ctrlAtTrigger, 0x180u | 0x38u | (1u << 14) | (1u << 20) | (1u << 22) | (2u << 24) | (1u << 31));

    /* P, old DivX: mv1 1, mv4 1, fld 2 */
    memset(m, 0, sizeof(*m));
    p->VopCodingType = 1;
    SunxiVeHwMpeg4StartPacket(&io, 0, &d);
    EXPECT_EQ(m->ctrlAtTrigger, 0x180u | 0x38u | (1u << 12) | (1u << 14) | (1u << 20) | (1u << 22) | (1u << 24) | (1u << 31));
    EXPECT_EQ(R(0x124), 0u);

    /* S-VOP, 2 points, accuracy 1/8: small deltas as they are */
    memset(m, 0, sizeof(*m));
    p->VopCodingType = 3; p->WarpingPoints = 2; p->WarpingAccuracy = 2; p->QuarterSample = 0;
    p->SpriteLumaX0 = -5; p->SpriteLumaY0 = 7; p->SpriteChromaX0 = -70000; p->SpriteChromaY0 = 3;
    p->SpriteLuma[0] = 1000; p->SpriteLuma[1] = -2; p->SpriteLuma[2] = 2; p->SpriteLuma[3] = 1000;
    p->SpriteChroma[0] = 500; p->SpriteChroma[1] = -1; p->SpriteChroma[2] = 1; p->SpriteChroma[3] = 500;
    p->SpriteLumaShift = 7; p->SpriteChromaShift = 8;
    p->GmcLumaMv[0] = -3; p->GmcLumaMv[1] = 4; p->GmcChromaMv[0] = 1; p->GmcChromaMv[1] = -1;
    EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(&d), SunxiVeSliceOk);
    SunxiVeHwMpeg4StartPacket(&io, 0, &d);
    EXPECT_EQ((R(0x104) >> 18) & 3u, 3u);
    EXPECT_EQ((R(0x104) >> 20) & 3u, 2u);
    EXPECT_EQ((R(0x104) >> 25) & 3u, 2u);
    EXPECT_EQ(R(0x168), (0xFFFBu << 16) | 7u);
    EXPECT_EQ(R(0x16C), (1000u << 16) | 0xFFFEu);
    EXPECT_EQ(R(0x170), (2u << 16) | 1000u);
    EXPECT_EQ(R(0x174), 7u | (8u << 8));
    EXPECT_EQ(R(0x160), (uint32_t)-70000);
    EXPECT_EQ(R(0x164), 3u);
    EXPECT_EQ(R(0x178), (500u << 16) | 0xFFFFu);
    EXPECT_EQ(R(0x17C), (1u << 16) | 500u);
    EXPECT_EQ(R(0x1A8), (0x7FFDu << 16) | 4u);
    EXPECT_EQ(R(0x1AC), (1u << 16) | 0x7FFFu);
    EXPECT_EQ(m->ctrlAtTrigger & (1u << 12), 0u);

    /* a delta past 16 bits: all eight halved, low bits in [23:16], bit 31 */
    memset(m, 0, sizeof(*m));
    p->SpriteLuma[0] = 40001; p->SpriteChroma[3] = -3;
    SunxiVeHwMpeg4StartPacket(&io, 0, &d);
    EXPECT_EQ(R(0x16C), (20000u << 16) | 0xFFFFu);                 /* 40001 >> 1, -2 >> 1 */
    EXPECT_EQ(R(0x170), (1u << 16) | 500u);                        /* 2 >> 1, 1000 >> 1 */
    EXPECT_EQ(R(0x17C), (0u << 16) | 0xFFFEu);                     /* 1 >> 1, -3 >> 1 */
    /* low bits: luma XX 1, XY 0, YX 0, YY 0; chroma XX 0, XY 1, YX 1, YY 1 */
    EXPECT_EQ(R(0x174), 7u | (8u << 8) | ((1u | (0xEu << 4)) << 16) | (1u << 31));
    free(m);
}

static void TestShortHeader(void)
{
    SUNXI_VE_MPEG4_DESC d; SUNXI_VE_MPEG4_EXTENTS e;
    Make(&d, &e);
    SUNXI_VE_MPEG4_PARAMS *p = &d.Mpeg4;
    /* H.263 CIF I picture, GOB 3 (MB 66, 22 MBs), Annex I + T */
    p->WidthInMbs = 22; p->HeightInMbs = 18; p->BoundaryWidth = 352; p->BoundaryHeight = 288;
    p->VopCodingType = 0; p->FcodeForward = 0; p->FcodeBackward = 0;
    p->Interlaced = 0; p->TopFieldFirst = 0; p->AlternateVerticalScan = 0; p->QuarterSample = 0; p->QuantType = 0;
    p->ShortVideoHeader = 1; p->H263Escape = 1; p->H263Umv = 1; p->H263Pmv = 1; p->H263AdvancedIntra = 1;
    p->H263ModifiedQuant = 1; p->IntraDcVlcThr = 0; p->RoundingType = 0; p->ResyncMarkerDisable = 0;
    d.Pitch = 352; d.FirstMb = 66; d.MbCount = 22; d.Quantizer = 31;
    EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(&d), SunxiVeSliceOk);
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    SunxiVeHwMpeg4StartPacket(&io, 0, &d);
    EXPECT_EQ(m->iqCount, 0);
    EXPECT_EQ(R(0x104), (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15) | (1u << 16) | (1u << 31));
    EXPECT_EQ(R(0x108), 18u | (22u << 8) | (22u << 16));
    EXPECT_EQ(R(0x110), 3u);
    EXPECT_EQ(R(0x184), 31u);
    EXPECT_EQ(m->ctrlAtTrigger, 0x180u | 0x38u | (1u << 14) | (1u << 31));
    EXPECT_EQ(m->triggers[1], 0xDu | (22u << 8) | (4u << 24) | (1u << 31));
    free(m);
}

static void TestAux(void)
{
    SUNXI_VE_MPEG4_AUX_SIZES s = SunxiVeHwMpeg4AuxBytes(45, 36);
    EXPECT_EQ(s.MbInfo, 2048u * 36u);
    EXPECT_EQ(s.DcAc, 64u * 46u);
    EXPECT_EQ(s.NotCoded, 16u * 36u);
    s = SunxiVeHwMpeg4AuxBytes(129, 67);        /* 2064 pixels wide: doubled rows */
    EXPECT_EQ(s.MbInfo, 4096u * 68u);
    EXPECT_EQ(s.DcAc, 64u * 130u);
    EXPECT_EQ(s.NotCoded, 32u * 68u);
}

static void TestRefusals(void)
{
    SUNXI_VE_MPEG4_DESC d; SUNXI_VE_MPEG4_EXTENTS e;
#define REFUSE(stmt, want) do { Make(&d, &e); stmt; EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(&d), want); } while (0)
    EXPECT_EQ(SunxiVeHwMpeg4CheckPacket(NULL), SunxiVeSliceBadArgument);
    REFUSE(d.Mpeg4.WidthInMbs = 0, SunxiVeSliceUnsupported);
    REFUSE(d.Mpeg4.WidthInMbs = 255, SunxiVeSliceUnsupported);
    REFUSE((d.Mpeg4.WidthInMbs = 254, d.Pitch = 4064), SunxiVeSliceOk);
    REFUSE(d.Mpeg4.HeightInMbs = 256, SunxiVeSliceUnsupported);
    REFUSE(d.Mpeg4.BoundaryWidth = 721, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.BoundaryHeight = 0, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.BoundaryWidth = 714, SunxiVeSliceOk);
    REFUSE(d.Mpeg4.VopCodingType = 4, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.FcodeForward = 0, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.FcodeForward = 8, SunxiVeSliceBadValue);
    REFUSE((d.Mpeg4.VopCodingType = 0, d.Mpeg4.FcodeForward = 0), SunxiVeSliceOk);
    REFUSE((d.Mpeg4.VopCodingType = 2, d.Mpeg4.FcodeBackward = 0, d.Mpeg4.Frames[2] = d.Mpeg4.Frames[1]), SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.VopCodingType = 2, SunxiVeSliceBadFrame);
    REFUSE(d.Mpeg4.Frames[1].LumaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Mpeg4.Frames[0].LumaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Mpeg4.Frames[1].ChromaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Mpeg4.Frames[1].LumaPhys += 16, SunxiVeSliceBadAlignment);
    REFUSE(d.Mpeg4.Frames[1].LumaPhys = 0x100000000ull, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Mpeg4.IntraDcVlcThr = 8, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.WarpingPoints = 1, SunxiVeSliceBadValue);           /* not an S-VOP */
    REFUSE((d.Mpeg4.VopCodingType = 3, d.Mpeg4.WarpingPoints = 4), SunxiVeSliceBadValue);
    REFUSE((d.Mpeg4.VopCodingType = 3, d.Mpeg4.SpriteLuma[2] = 65536), SunxiVeSliceBadValue);
    REFUSE((d.Mpeg4.VopCodingType = 3, d.Mpeg4.SpriteChroma[0] = -65536), SunxiVeSliceOk);
    REFUSE(d.Mpeg4.WarpingAccuracy = 4, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.QpelRounding = 3, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.SpriteLumaShift = 32, SunxiVeSliceBadValue);
    REFUSE(d.Mpeg4.ShortVideoHeader = 1, SunxiVeSliceBadValue);       /* with interlace, qpel, matrices */
    REFUSE(d.Mpeg4.IntraMatrix[5] = 0, SunxiVeSliceBadValue);
    REFUSE((d.Mpeg4.IntraMatrix[5] = 0, d.Mpeg4.QuantType = 0), SunxiVeSliceOk);
    REFUSE(d.MbCount = 0, SunxiVeSliceBadValue);
    REFUSE(d.FirstMb = 1620, SunxiVeSliceBadValue);
    REFUSE(d.MbCount = 1216, SunxiVeSliceBadValue);                    /* 405 + 1216 > 1620 */
    REFUSE(d.MbCount = 1215, SunxiVeSliceOk);
    REFUSE(d.Quantizer = 0, SunxiVeSliceBadValue);
    REFUSE(d.Quantizer = 32, SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamBytes = 0, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamBytes = 16u * 1024u * 1024u + 1u, SunxiVeSliceBadArgument);
    REFUSE(d.StartBit = 48000, SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys += 8, SunxiVeSliceBadAlignment);
    REFUSE(d.BitstreamPhys = 0xFFFFF000u, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Pitch = 712, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 728, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 736, SunxiVeSliceOk);
    REFUSE(d.Mpeg4.MbInfoPhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.Mpeg4.DcAcPhys += 512, SunxiVeSliceBadAlignment);
    REFUSE(d.Mpeg4.NotCodedPhys = 0x80000000u, SunxiVeSliceAddressAbove4G);
#undef REFUSE

    /* fits: each extent one byte short; an aux buffer across 2 GiB */
    Make(&d, &e);
    e.Bitstream -= 1; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 0);
    Make(&d, &e); e.Frames[1].Chroma -= 1; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 0);
    Make(&d, &e); e.Frames[2].Luma = 0; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 1);   /* not named */
    Make(&d, &e); e.MbInfo -= 1; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 0);
    Make(&d, &e); e.DcAc -= 1; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 0);
    Make(&d, &e); e.NotCoded -= 1; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 0);
    Make(&d, &e); d.Mpeg4.NotCodedPhys = 0x7FFFFC00u; e.NotCoded = 1025; EXPECT_EQ(SunxiVeHwMpeg4PacketFits(&d, &e), 0);
}

int main(void)
{
    TestPacket();
    TestBAndSprite();
    TestShortHeader();
    TestAux();
    TestRefusals();
    if (failures) { printf("%u failure(s)\n", failures); return 1; }
    printf("test_ve_hw_mpeg4: all passed\n");
    return 0;
}

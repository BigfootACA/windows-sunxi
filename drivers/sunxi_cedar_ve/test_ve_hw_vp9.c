/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the VP9 register layer (ve_hw_vp9.c) against a model of the
 * register file: every value compared with out/ref/ve-notes/vp9-a733-programming.md
 * §2 written out as literal offsets and bits, the SRAM stream, the order
 * (bitstream DMA idle before the bitstream registers, init then decode
 * last), a stuck DMA, the helpers against libvpx's formulas by hand, and
 * every refusal.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw_vp9.c test_ve_hw_vp9.c -o t && ./t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw_vp9.h"

typedef struct {
    uint32_t regs[0x400];
    uint32_t sram[0x200];
    uint32_t sramPos;
    uint32_t triggers[4];
    unsigned triggerCount;
    uint32_t ctrlAtTrigger;
    unsigned writesAfterStart;
    unsigned statusReads;
    int dmaBusyReads;            /* status reads that still say busy; -1: always */
    int bitsBeforeIdle;          /* a bitstream register written while the DMA was busy */
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK *m = ctx;
    if (off == 0x538u) {
        m->statusReads++;
        if (m->dmaBusyReads < 0) return m->regs[off / 4u] | (1u << 19);
        if (m->dmaBusyReads > 0) { m->dmaBusyReads--; return m->regs[off / 4u] | (1u << 19); }
    }
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (m->triggerCount >= 2) m->writesAfterStart++;
    if (off >= 0x540u && off <= 0x54Cu && m->dmaBusyReads != 0) m->bitsBeforeIdle = 1;
    if (off == 0x5E0u) { m->sramPos = v / 4u; return; }
    if (off == 0x5E4u) { if (m->sramPos < 0x200) m->sram[m->sramPos++] = v; return; }
    if (off == 0x538u) { m->regs[off / 4u] &= ~v; return; }
    if (off == 0x534u) {
        if (m->triggerCount < 4) m->triggers[m->triggerCount++] = v;
        m->ctrlAtTrigger = m->regs[0x530u / 4u];
        return;
    }
    m->regs[off / 4u] = v;
}

static unsigned failures;
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)
#define R(off) (m->regs[(off) / 4u])

/* 1280 x 720 inter frame, 2 tile columns, refs: LAST 1280x720, GOLDEN 640x360 (2x up), ALTREF 1920x1080 (1.5x down). */
static void Make(SUNXI_VE_VP9_DESC *d, SUNXI_VE_VP9_EXTENTS *e)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_VP9_PARAMS *p = &d->Vp9;
    p->Width = 1280; p->Height = 720;
    p->RefWidth[0] = 1280; p->RefHeight[0] = 720;
    p->RefWidth[1] = 640; p->RefHeight[1] = 360;
    p->RefWidth[2] = 1920; p->RefHeight[2] = 1080;
    p->SignBias[2] = 1; p->AllowHighPrecisionMv = 1; p->InterpFilter = 4; p->LoopFilter = 1; p->Sharpness = 5;
    p->SegEnabled = 1; p->SegUpdateMap = 1; p->SegTemporalUpdate = 1; p->TxMode = 4; p->ReferenceMode = 2;
    p->UsePrevFrameMvs = 1; p->Counts = 1; p->Log2TileCols = 1;
    p->SegRefEnabled = 0x81; p->SegSkipEnabled = 0x40; p->SegRefData[0] = 1; p->SegRefData[7] = 3; p->SegRefData[3] = 2;
    for (unsigned s = 0; s < 8; ++s) {
        p->Dequant[0][s][0] = (uint16_t)(8 + s); p->Dequant[0][s][1] = (uint16_t)(100 + s);
        p->Dequant[1][s][0] = (uint16_t)(20 + s); p->Dequant[1][s][1] = (uint16_t)(300 + s);
        for (unsigned r = 0; r < 4; ++r) { p->LoopFilterLevel[s][r][0] = (uint8_t)(s * 4 + r); p->LoopFilterLevel[s][r][1] = (uint8_t)(32 + s * 4 + r); }
    }
    for (unsigned k = 0; k < 4; ++k) {
        p->Frames[k].LumaPhys = 0x50000000ull + 0x400000ull * k;
        p->Frames[k].ChromaPhys = p->Frames[k].LumaPhys + 1280u * 768u;
        e->Frames[k].Luma = 1280u * 768u * 3u / 2u;
        e->Frames[k].Chroma = 1280u * 768u / 2u;
    }
    e->Frames[3].Luma = 1920u * 1088u * 2u;   /* ALTREF bigger, pitch 1280 still bounds it at 1088 rows */
    e->Frames[3].Chroma = 1280u * 1088u / 2u;
    d->BitstreamPhys = 0x40001000u; d->BitstreamBytes = 50000; d->HeaderBytes = 123; d->Pitch = 1280;
    d->TablePhys = 0x48000000u; d->NeighbourPhys = 0x48100000u; d->ColMvPhys = 0x48400000u;
    e->Bitstream = 50064;
    e->Table = SunxiVeHwVp9TableBytes(1280, 720);
    e->Neighbour = 0x1F4000;
    e->ColMv = SunxiVeHwVp9ColMvBytes(1280, 720);
}

static void TestHelpers(void)
{
    /* col-MV: ((160 + 15) / 8 = 21) x ((90 + 15) / 8 = 13) x 640, 1 KiB, + 16 KiB */
    EXPECT_EQ(SunxiVeHwVp9ColMvBytes(1280, 720), ((21u * 13u * 640u + 1023u) & ~1023u) + 16384u);
    EXPECT_EQ(SunxiVeHwVp9TableBytes(1280, 720), 0x8000u + 20u * 12u * 32u);
    EXPECT_EQ(SunxiVeHwVp9Rows(720), 768u);
    EXPECT_EQ(SunxiVeHwVp9Rows(1088), 1088u);
    /* get_tile_offset: 160 MI columns = 20 SBs, log2 2: tile 1 starts at (20 >> 2) << 3 = 40 */
    EXPECT_EQ(SunxiVeHwVp9TileOffset(1, 160, 2), 40u);
    EXPECT_EQ(SunxiVeHwVp9TileOffset(3, 160, 2), 120u);
    EXPECT_EQ(SunxiVeHwVp9TileOffset(4, 160, 2), 160u);
    EXPECT_EQ(SunxiVeHwVp9TileOffset(1, 23, 1), 8u);         /* 3 SBs: (3 >> 1) << 3 */
    uint32_t lo, hi;
    SunxiVeHwVp9TileColsRange(1280, &lo, &hi);               /* 20 SB columns: min 0, max 2 */
    EXPECT_EQ(lo, 0u); EXPECT_EQ(hi, 2u);
    SunxiVeHwVp9TileColsRange(8192, &lo, &hi);               /* 128 SB columns: min 1, max 5 */
    EXPECT_EQ(lo, 1u); EXPECT_EQ(hi, 5u);
    SunxiVeHwVp9TileColsRange(200, &lo, &hi);                /* 4 SB columns: 0, 0 */
    EXPECT_EQ(lo, 0u); EXPECT_EQ(hi, 0u);
}

static void TestInter(void)
{
    SUNXI_VE_VP9_DESC d; SUNXI_VE_VP9_EXTENTS e;
    Make(&d, &e);
    EXPECT_EQ(SunxiVeHwVp9CheckFrame(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 1);
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    m->dmaBusyReads = 5;
    m->regs[0x050u / 4u] = 0xF3u;
    EXPECT_EQ(SunxiVeHwVp9StartFrame(&io, SUNXI_VE_QUIRKS_DEFAULT, &d), 1);
    EXPECT_EQ(m->bitsBeforeIdle, 0);
    EXPECT_EQ(R(0x000), 4u | (3u << 16) | (1u << 20));
    EXPECT_EQ(R(0x050), 0xF0u);
    EXPECT_EQ(R(0x0C4), 1280u * 768u / 4u);
    EXPECT_EQ(R(0x0C8), 1280u | (640u << 16));
    EXPECT_EQ(R(0x0EC), 0x40u);
    EXPECT_EQ(R(0x584), 0u);
    EXPECT_EQ(R(0x58C), 0u);
    /* HDR_SYN: tiles 0, inter 1, depth 8 -> 0, bias ALTREF 7, hp 8, filter 4 << 9, lf 12, sharp 5 << 13,
       seg 17/18/19, tx 4 << 20, ref mode 2 << 23, col mv 25, prev seg 26, counts 27, enable 31 */
    EXPECT_EQ(R(0x504), (1u << 0) | (1u << 1) | (1u << 7) | (1u << 8) | (4u << 9) | (1u << 12) | (5u << 13) |
                            (1u << 17) | (1u << 18) | (1u << 19) | (4u << 20) | (2u << 23) | (1u << 25) | (1u << 26) |
                            (1u << 27) | (1u << 31));
    EXPECT_EQ(R(0x508), 1280u | (720u << 16));
    EXPECT_EQ(R(0x50C), 1280u | (720u << 16));
    EXPECT_EQ(R(0x510), 640u | (360u << 16));
    EXPECT_EQ(R(0x514), 1920u | (1080u << 16));
    /* LAST 1.0: scale 0x4000, step 16; GOLDEN 0.5: 0x2000, step 8 (y scale at [31:16]); ALTREF 1.5: 0x6000, step 24 */
    EXPECT_EQ(R(0x518), 15u | (0x4000u << 5));
    EXPECT_EQ(R(0x51C), 15u | (0x4000u << 5) | (1u << 28));
    EXPECT_EQ(R(0x520), 7u | (0x2000u << 5));
    EXPECT_EQ(R(0x524), 7u | (0x2000u << 16));
    EXPECT_EQ(R(0x528), 23u | (0x6000u << 5));
    EXPECT_EQ(R(0x52C), 23u | (0x6000u << 5));
    /* segments: ref enabled 0x81, skip 0x40 << 8, ref data 1, 2 at s 3, 3 at s 7 */
    EXPECT_EQ(R(0x55C), 0x81u | (0x40u << 8) | (1u << 16) | (2u << 22) | (3u << 30));
    EXPECT_EQ(R(0x560), 0x48100000u >> 8);
    EXPECT_EQ(R(0x564), 0x48000000u >> 8);
    EXPECT_EQ(R(0x578), 0x48400000u >> 8);
    /* tile 0 of 2 columns: MI columns 0..79 -> SB 0..9, rows 0..89 -> SB 0..11 */
    EXPECT_EQ(R(0x568), 0u);
    EXPECT_EQ(R(0x56C), 9u | (11u << 16));
    EXPECT_EQ(R(0x590), 0x50000000u >> 8);
    EXPECT_EQ(R(0x594), (0x50000000u + 1280u * 768u) >> 8);
    EXPECT_EQ(R(0x598), 0x50400000u >> 8);
    EXPECT_EQ(R(0x5A0), 0x50800000u >> 8);
    EXPECT_EQ(R(0x5A4), (0x50800000u + 1280u * 768u) >> 8);
    EXPECT_EQ(R(0x5A8), 0x50C00000u >> 8);
    EXPECT_EQ(R(0x57C), (0x50C00000u + 1280u * 768u) >> 8);
    /* SRAM: dequant luma 0..7, chroma 8..15; LF at 0x100 / 4 = 64 */
    EXPECT_EQ(m->sram[0], 8u | (100u << 16));
    EXPECT_EQ(m->sram[7], 15u | (107u << 16));
    EXPECT_EQ(m->sram[8], 20u | (300u << 16));
    EXPECT_EQ(m->sram[15], 27u | (307u << 16));
    /* segment 1: lvl[1][r][m] = 4 + r, 32 + 4 + r */
    EXPECT_EQ(m->sram[64 + 2], 4u | (5u << 16) | (37u << 24));
    EXPECT_EQ(m->sram[64 + 3], 6u | (38u << 8) | (7u << 16) | (39u << 24));
    /* bitstream: after 123 header bytes */
    EXPECT_EQ(R(0x544), 123u * 8u);
    EXPECT_EQ(R(0x548), (50000u - 123u) * 8u);
    EXPECT_EQ(R(0x540), (0x40001000u >> 8) | 0x70000000u);
    EXPECT_EQ(R(0x54C), (0x40001000u + 50000u + 63u) >> 8);
    EXPECT_EQ(m->triggerCount, 2);
    EXPECT_EQ(m->triggers[0], 7u);
    EXPECT_EQ(m->triggers[1], 8u);
    EXPECT_EQ(m->ctrlAtTrigger, 7u);
    EXPECT_EQ(m->writesAfterStart, 0);

    /* the size window of FUNC_CTRL bit 31: 176 x 144 */
    memset(m, 0, sizeof(*m));
    d.Vp9.Width = 176; d.Vp9.Height = 144; d.Pitch = 176; d.Vp9.Log2TileCols = 0;
    d.Vp9.RefWidth[0] = d.Vp9.RefWidth[1] = d.Vp9.RefWidth[2] = 176;
    d.Vp9.RefHeight[0] = d.Vp9.RefHeight[1] = d.Vp9.RefHeight[2] = 144;
    EXPECT_EQ(SunxiVeHwVp9CheckFrame(&d), SunxiVeSliceOk);
    SunxiVeHwVp9StartFrame(&io, 0, &d);
    EXPECT_EQ(m->ctrlAtTrigger, 7u | (1u << 31));
    EXPECT_EQ(R(0x56C), 2u | (2u << 16));       /* 22 MI columns, 18 rows */
    EXPECT_EQ(R(0x504) & 1u, 0u);

    /* a bitstream DMA that never goes idle: nothing started */
    memset(m, 0, sizeof(*m));
    m->dmaBusyReads = -1;
    EXPECT_EQ(SunxiVeHwVp9StartFrame(&io, 0, &d), 0);
    EXPECT_EQ(m->triggerCount, 0);
    EXPECT_EQ(m->statusReads, 10001u);
    free(m);
}

static void TestIntra(void)
{
    SUNXI_VE_VP9_DESC d; SUNXI_VE_VP9_EXTENTS e;
    Make(&d, &e);
    SUNXI_VE_VP9_PARAMS *p = &d.Vp9;
    p->Intra = 1; p->ReferenceMode = 0; p->UsePrevFrameMvs = 0; p->SegEnabled = 0; p->Lossless = 1; p->TxMode = 0;
    p->Log2TileCols = 2; p->Log2TileRows = 1;
    memset(&p->Frames[1], 0, 3 * sizeof(p->Frames[1]));
    memset(p->RefWidth, 0, sizeof(p->RefWidth));
    EXPECT_EQ(SunxiVeHwVp9CheckFrame(&d), SunxiVeSliceOk);
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    for (unsigned i = 0x50C; i <= 0x5A8; i += 4) m->regs[i / 4] = 0xDEAD0000u;
    SunxiVeHwVp9StartFrame(&io, 0, &d);
    EXPECT_EQ(R(0x504) & 3u, 1u);              /* tiles, intra */
    EXPECT_EQ(R(0x504) & (1u << 16), 1u << 16);
    EXPECT_EQ(R(0x504) & (7u << 17), 0u);
    EXPECT_EQ(R(0x50C), 0xDEAD0000u);           /* reference sizes / pictures not written */
    EXPECT_EQ(R(0x598), 0xDEAD0000u);
    EXPECT_EQ(R(0x518), 0u);
    EXPECT_EQ(R(0x51C), 1u << 28);              /* the stride code only */
    EXPECT_EQ(R(0x524), 0u);
    /* segment features off: only the ref data */
    EXPECT_EQ(R(0x55C), (1u << 16) | (2u << 22) | (3u << 30));
    /* tile 0 of 4 x 2: columns 0..39 -> SB 0..4; rows: 90 MI = 12 SB, (12 >> 1) << 3 = 48 -> SB 0..5 */
    EXPECT_EQ(R(0x56C), 4u | (5u << 16));
    free(m);
}

static void TestRefusals(void)
{
    SUNXI_VE_VP9_DESC d; SUNXI_VE_VP9_EXTENTS e;
#define REFUSE(stmt, want) do { Make(&d, &e); stmt; EXPECT_EQ(SunxiVeHwVp9CheckFrame(&d), want); } while (0)
    EXPECT_EQ(SunxiVeHwVp9CheckFrame(NULL), SunxiVeSliceBadArgument);
    REFUSE(d.Vp9.Width = 4, SunxiVeSliceUnsupported);
    REFUSE(d.Vp9.Height = 4353, SunxiVeSliceUnsupported);
    REFUSE(d.Vp9.InterpFilter = 5, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.Sharpness = 8, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.TxMode = 5, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.ReferenceMode = 3, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.Lossless = 1, SunxiVeSliceBadValue);           /* with tx_mode 4 */
    REFUSE(d.Vp9.Log2TileCols = 3, SunxiVeSliceBadValue);       /* 1280: max 2 */
    REFUSE(d.Vp9.Log2TileRows = 3, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.SegRefData[2] = 4, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.LoopFilterLevel[5][3][1] = 64, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.Dequant[1][6][0] = 0, SunxiVeSliceBadValue);
    REFUSE(d.Vp9.RefWidth[1] = 0, SunxiVeSliceBadValue);
    REFUSE((d.Vp9.Intra = 1, d.Vp9.ReferenceMode = 0, d.Vp9.UsePrevFrameMvs = 0), SunxiVeSliceOk);
    REFUSE((d.Vp9.Intra = 1, d.Vp9.UsePrevFrameMvs = 0), SunxiVeSliceBadValue);   /* intra with compound prediction */
    REFUSE((d.Vp9.Intra = 1, d.Vp9.ReferenceMode = 0, d.Vp9.UsePrevFrameMvs = 1), SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.HeaderBytes = 50000, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamPhys += 128, SunxiVeSliceBadAlignment);
    REFUSE(d.BitstreamPhys = 0xFFFFFF00u, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Pitch = 1272, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 1264, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 1296, SunxiVeSliceBadValue);      /* no stride-align code gives 1296 rows for 1280 */
    EXPECT_EQ(SunxiVeHwVp9StrideAlignCode(352u, 384u), 3u);   /* CIF in a 64-aligned texture */
    EXPECT_EQ(SunxiVeHwVp9StrideAlignCode(352u, 352u), 1u);
    EXPECT_EQ(SunxiVeHwVp9StrideAlignCode(360u, 368u), 1u);
    EXPECT_EQ(SunxiVeHwVp9StrideAlignCode(360u, 384u), 2u);
    EXPECT_EQ(SunxiVeHwVp9StrideAlignCode(352u, 448u), 0xFFu);
    REFUSE(d.TablePhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.NeighbourPhys += 512, SunxiVeSliceBadAlignment);
    REFUSE(d.ColMvPhys = 0x100000000ull, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Vp9.Frames[2].ChromaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Vp9.Frames[0].LumaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Vp9.Frames[1].ChromaPhys += 256, SunxiVeSliceBadAlignment);
    REFUSE(d.Vp9.Frames[3].LumaPhys = 0x100000000ull, SunxiVeSliceAddressAbove4G);
#undef REFUSE
    Make(&d, &e); e.Bitstream -= 1; EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 0);
    Make(&d, &e); e.Table -= 1; EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 0);
    Make(&d, &e); e.Neighbour -= 1; EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 0);
    Make(&d, &e); e.ColMv -= 1; EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 0);
    Make(&d, &e); e.Frames[0].Chroma = 1280u * 768u / 2u - 1u; EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 0);
    Make(&d, &e); e.Frames[3].Luma = 1280u * 1088u - 1u; EXPECT_EQ(SunxiVeHwVp9FrameFits(&d, &e), 0);  /* ALTREF's own 1080 rows */
}

int main(void)
{
    TestHelpers();
    TestInter();
    TestIntra();
    TestRefusals();
    if (failures) { printf("%u failure(s)\n", failures); return 1; }
    printf("test_ve_hw_vp9: all passed\n");
    return 0;
}

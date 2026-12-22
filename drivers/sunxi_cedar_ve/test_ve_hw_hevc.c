/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the HEVC register layer (ve_hw_hevc.c) against a model of
 * the engine's register file: plain registers, the H.265 block's table
 * memory behind SRAM_OFFSET / SRAM_DATA, and a log of trigger commands.
 * Each register value is compared with the field layout of Cedrus'
 * cedrus_regs.h as restated in ve_hw.h; the checks and the fit test are
 * driven to every refusal. It cannot tell whether the engine decodes.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw.c ve_hw_hevc.c test_ve_hw_hevc.c -o test_ve_hw_hevc && ./test_ve_hw_hevc
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];
    uint8_t  sram[0x1000];
    uint32_t sramPtr;
    uint32_t triggers[64];
    uint32_t triggerCount;
    uint32_t busyReads;
    uint32_t modeAtDecode;
    uint32_t ctrlAtDecode;
    bool     decoded;
} MOCK_VE;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_VE *m = (MOCK_VE *)ctx;
    assert((off & 3u) == 0u && off < 0x1000u);
    if (off == SUNXI_VE_HEVC_STATUS && m->busyReads != 0u) {
        m->busyReads--;
        return m->regs[off / 4u] | SUNXI_VE_HEVC_STAT_VLD_BUSY;
    }
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_VE *m = (MOCK_VE *)ctx;
    assert((off & 3u) == 0u && off < 0x1000u);
    switch (off) {
    case SUNXI_VE_HEVC_SRAM_OFFSET:
        assert(val < sizeof(m->sram) && (val & 3u) == 0u);
        m->sramPtr = val;
        return;
    case SUNXI_VE_HEVC_SRAM_DATA:
        assert(m->sramPtr + 4u <= sizeof(m->sram));
        memcpy(&m->sram[m->sramPtr], &val, 4u);
        m->sramPtr += 4u;
        return;
    case SUNXI_VE_HEVC_STATUS:
        m->regs[off / 4u] &= ~val;
        return;
    case SUNXI_VE_HEVC_TRIGGER:
        assert(m->triggerCount < 64u);
        m->triggers[m->triggerCount++] = val;
        /* SHOW_BITS 8: the last byte before slice data, "xxxxx100" = 3 alignment bits (one, two zeros) */
        if ((val & 0xFu) == SUNXI_VE_HEVC_TRIG_SHOW_BITS) m->regs[SUNXI_VE_HEVC_BITS_READ / 4u] = 0x2Cu;
        if (val == SUNXI_VE_HEVC_TRIG_DEC_SLICE) {
            m->decoded = true;
            m->modeAtDecode = m->regs[SUNXI_VE_MODE / 4u];
            m->ctrlAtDecode = m->regs[SUNXI_VE_HEVC_CTRL / 4u];
        }
        return;
    default:
        m->regs[off / 4u] = val;
        return;
    }
}

static uint32_t Reg(const MOCK_VE *m, uint32_t off) { return m->regs[off / 4u]; }

static uint32_t Sram(const MOCK_VE *m, uint32_t byteOffset)
{
    uint32_t v;
    memcpy(&v, &m->sram[byteOffset], 4u);
    return v;
}

static unsigned failures;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)

/* A P slice of a 1920x1080 stream, CTB 64, two references, every tool switched on somewhere. */
static void MakeSlice(SUNXI_VE_HEVC_SLICE_DESC *d, SUNXI_VE_HEVC_SLICE_EXTENTS *e)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_HEVC_PARAMS *p = &d->Hevc;
    p->PicWidth = 1920; p->PicHeight = 1080;
    p->ChromaFormatIdc = 1;
    p->Log2MinCbSizeMinus3 = 0; p->Log2DiffMaxMinCbSize = 3;      /* CTB 64 */
    p->Log2MinTbSizeMinus2 = 0; p->Log2DiffMaxMinTbSize = 3;      /* 4..32 */
    p->MaxTransformHierarchyDepthInter = 2; p->MaxTransformHierarchyDepthIntra = 1;
    p->AmpEnabled = 1; p->SaoEnabled = 1; p->StrongIntraSmoothing = 1; p->SpsTemporalMvp = 1;
    p->PcmEnabled = 1; p->PcmBitDepthLumaMinus1 = 7; p->PcmBitDepthChromaMinus1 = 6;
    p->Log2MinPcmCbSizeMinus3 = 0; p->Log2DiffMaxMinPcmCbSize = 2; p->PcmLoopFilterDisabled = 1;
    p->SignDataHiding = 1; p->CuQpDeltaEnabled = 1; p->DiffCuQpDeltaDepth = 2; p->TransformSkip = 1;
    p->InitQpMinus26 = -3; p->PpsCbQpOffset = -2; p->PpsCrQpOffset = 5;
    p->WeightedPred = 1; p->EntropyCodingSync = 1; p->PpsLoopFilterAcrossSlices = 1;
    p->Log2ParallelMergeLevelMinus2 = 2;
    p->NalUnitType = 1; p->NuhTemporalIdPlus1 = 1;
    p->FirstSliceSegmentInPic = 0;
    p->SliceType = SUNXI_VE_HEVC_SLICE_P;
    p->SliceSaoLuma = 1; p->SliceSaoChroma = 0; p->SliceTemporalMvp = 1;
    p->NumRefIdxL0Active = 2; p->CollocatedFromL0 = 1; p->CollocatedRefIdx = 1;
    p->FiveMinusMaxNumMergeCand = 2; p->SliceQpDelta = -7; p->SliceCbQpOffset = 3; p->SliceCrQpOffset = -4;
    p->SliceBetaOffsetDiv2 = -2; p->SliceTcOffsetDiv2 = 3; p->SliceLoopFilterAcrossSlices = 1;
    p->LumaLog2WeightDenom = 6; p->ChromaLog2WeightDenom = 5;
    p->SliceSegmentAddress = 30 * 3 + 4;                          /* x 4, y 3 */
    p->TileStartX = 0; p->TileStartY = 0; p->TileEndX = 29; p->TileEndY = 16;
    p->NumEntryPoints = 5;
    p->LumaWeight[0][0].DeltaWeight = -3; p->LumaWeight[0][0].Offset = 9;
    p->LumaWeight[0][1].DeltaWeight = 4;  p->LumaWeight[0][1].Offset = -128;
    p->ChromaWeight[0][1][0].DeltaWeight = 1; p->ChromaWeight[0][1][0].Offset = 2;
    p->ChromaWeight[0][1][1].DeltaWeight = -1; p->ChromaWeight[0][1][1].Offset = 127;
    p->RefPicList[0][0] = 3; p->RefPicList[0][1] = 0;
    for (unsigned i = 0; i < 16; ++i) p->Scaling4x4[0][i] = 16;
    d->BitstreamPhys = 0x40000000u; d->BitstreamBytes = 1000; d->SliceDataBitOffset = 120;
    d->NeighborPhys = 0x40100000u; d->EntryPointsPhys = 0x40300000u; d->Pitch = 1920;
    const uint32_t frame[3] = { 0, 3, SUNXI_VE_HEVC_CUR_FRAME };
    for (unsigned k = 0; k < 3; ++k) {
        SUNXI_VE_HEVC_FRAME *f = &p->Frames[frame[k]];
        f->LumaPhys = 0x50000000ull + 0x400000ull * k;
        f->ChromaPhys = f->LumaPhys + 1920u * 1088u;
        f->MvColPhys = 0x60000000ull + 0x20000ull * k;
        f->PicOrderCnt = (int32_t)(8 * k) - 4;                   /* -4, 4, 12 (current) */
        e->Frames[frame[k]].Luma = 1920u * 1088u * 3u / 2u;
        e->Frames[frame[k]].Chroma = 1920u * 1088u / 2u;
        e->Frames[frame[k]].MvCol = 0x20000u;
    }
    p->Frames[3].LongTerm = 1;
    e->Bitstream = 4096; e->Neighbor = 4u << 20; e->EntryPoints = 4096;
}

static void TestBufferSizes(void)
{
    SUNXI_VE_HEVC_BUFFER_SIZES s;
    SunxiVeHwHevcBufferSizes(1920, 1080, 6, &s);
    EXPECT_EQ(s.CtbSize, 64);
    /* one CTB row of motion data more than the picture has (the engine reads past the last CTB) */
    EXPECT_EQ(s.MvColBytes, (30u * 18u * 160u + 1023u) & ~1023u);
    EXPECT_EQ(s.LumaRows, 1088);
    EXPECT_EQ(s.NeighborBytes, 2u * 794u * 1024u);
    SunxiVeHwHevcBufferSizes(352, 288, 4, &s);
    EXPECT_EQ(s.MvColBytes, (22u * 19u * 160u + 1023u) & ~1023u);
    SunxiVeHwHevcBufferSizes(344, 200, 6, &s);      /* the board case: 24 CTBs read past 3840 bytes */
    EXPECT_EQ(s.MvColBytes, 5120u);
    SunxiVeHwHevcBufferSizes(8192, 4352, 6, &s);
    EXPECT_EQ(s.NeighborBytes, (4u * 794u * 1024u + 4095u) & ~4095u);
}

static void TestProgramming(void)
{
    SUNXI_VE_HEVC_SLICE_DESC d;
    SUNXI_VE_HEVC_SLICE_EXTENTS e;
    MakeSlice(&d, &e);
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceOk);
    EXPECT(SunxiVeHwHevcSliceFits(&d, &e));

    MOCK_VE *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    m->regs[SUNXI_VE_BUF_CTRL / 4u] = 0x5u;            /* left mixed by an H.264 4K stream */
    m->regs[SUNXI_VE_PRIMARY_OUT_FMT / 4u] = 0x00030000u;
    m->busyReads = 3;
    EXPECT(SunxiVeHwHevcStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d));
    EXPECT(m->decoded);

    EXPECT_EQ(m->modeAtDecode, 0x4u | (3u << 16) | (1u << 20));
    EXPECT_EQ(Reg(m, SUNXI_VE_BUF_CTRL) & 0xFu, 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_PRIMARY_OUT_FMT), 0x00030040u);
    EXPECT_EQ(Reg(m, SUNXI_VE_PRIMARY_STRIDE), 1920u | (960u << 16));
    EXPECT_EQ(Reg(m, SUNXI_VE_PRIMARY_CHROMA_LEN), 1920u * 1088u / 4u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_BITS_OFFSET), 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_BITS_LEN), 8000u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_BITS_ADDR), (0x40000000u >> 8) | (7u << 28));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_BITS_END_ADDR), (0x40000000u + 1000u + 64u - 1u) >> 8);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_CTB_ADDR), (3u << 16) | 4u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_TILE_START_CTB), 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_TILE_END_CTB), (16u << 16) | 29u);
    /* INIT_SWDEC, 120 - 8 bits in 32-bit steps, a look at the last byte (3 alignment bits), its 5 header bits, decode */
    EXPECT_EQ(m->triggerCount, 8u);
    EXPECT_EQ(m->triggers[0], 7u);
    EXPECT_EQ(m->triggers[1], 3u | (32u << 8));
    EXPECT_EQ(m->triggers[3], 3u | (32u << 8));
    EXPECT_EQ(m->triggers[4], 3u | (16u << 8));
    EXPECT_EQ(m->triggers[5], 1u | (8u << 8));
    EXPECT_EQ(m->triggers[6], 3u | (5u << 8));
    EXPECT_EQ(m->triggers[7], 8u);

    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_NAL_HDR), (1u << 6) | 1u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SPS),
              (1u << 26) | (1u << 25) | (1u << 24) | (1u << 23) | (1u << 20) | (2u << 17) | (3u << 15) | (0u << 13) |
                  (3u << 11) | (0u << 9) | 1u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_PIC_SIZE), 1920u | (1080u << 16));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_PCM_CTRL), (1u << 15) | (1u << 14) | (2u << 10) | (0u << 8) | (6u << 4) | 7u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_PPS_CTRL0),
              (5u << 24) | (0x3Eu << 16) | (0x7Du << 8) | (2u << 4) | (1u << 3) | (1u << 2) | 1u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_PPS_CTRL1), (2u << 8) | (1u << 6) | (1u << 4) | 1u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SLICE_HDR0),
              (2u << 24) | (0u << 20) | (1u << 16) | (1u << 12) | (1u << 2) | (1u << 11) | (1u << 7) | (1u << 6));
    /* references -4 and 4 precede the current 12: NoBackwardPredFlag */
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SLICE_HDR1),
              (3u << 28) | (0xEu << 24) | (1u << 22) | (1u << 21) | (0x1Cu << 16) | (3u << 8) | 0x79u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SLICE_HDR2), (5u << 8) | (5u << 4) | 6u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_ENTRY_POINT_ADDR), 0x40300000u >> 8);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_NEIGHBOR_ADDR), 0x40100000u >> 8);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SCALING_LIST_CTRL0), SUNXI_VE_HEVC_SCALING_FLAT);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_OUTPUT_FRAME_IDX), 16u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_10BIT_CONFIGURE), 0u);
    EXPECT_EQ(m->ctrlAtDecode, 7u);

    /* frame slots: POC twice, MV twice, luma, chroma; all >> 8 */
    const uint32_t f3 = SUNXI_VE_HEVC_SRAM_FRAMES + 3u * 0x20u, f16 = SUNXI_VE_HEVC_SRAM_FRAMES + 16u * 0x20u;
    EXPECT_EQ(Sram(m, f3 + 0), 4u);
    EXPECT_EQ(Sram(m, f3 + 4), 4u);
    EXPECT_EQ(Sram(m, f3 + 8), (0x60020000u) >> 8);
    EXPECT_EQ(Sram(m, f3 + 12), (0x60020000u) >> 8);
    EXPECT_EQ(Sram(m, f3 + 16), 0x50400000u >> 8);
    EXPECT_EQ(Sram(m, f3 + 20), (0x50400000u + 1920u * 1088u) >> 8);
    EXPECT_EQ(Sram(m, f16 + 0), 12u);
    EXPECT_EQ(Sram(m, f16 + 16), 0x50800000u >> 8);
    EXPECT_EQ(Sram(m, SUNXI_VE_HEVC_SRAM_FRAMES + 0), (uint32_t)-4);
    /* list 0: slot 3 (long-term) then slot 0 */
    EXPECT_EQ(Sram(m, SUNXI_VE_HEVC_SRAM_REF_LIST0), 0x83u | (0u << 8));
    /* weights: luma pairs, chroma one reference a word */
    EXPECT_EQ(Sram(m, SUNXI_VE_HEVC_SRAM_WEIGHT_LUMA_L0), 0xFDu | (9u << 8) | (4u << 16) | (0x80u << 24));
    EXPECT_EQ(Sram(m, SUNXI_VE_HEVC_SRAM_WEIGHT_CHROMA_L0 + 4), 1u | (2u << 8) | (0xFFu << 16) | (127u << 24));
    free(m);
}

static void TestScalingAndB(void)
{
    SUNXI_VE_HEVC_SLICE_DESC d;
    SUNXI_VE_HEVC_SLICE_EXTENTS e;
    MakeSlice(&d, &e);
    SUNXI_VE_HEVC_PARAMS *p = &d.Hevc;
    p->ScalingListEnabled = 1;
    for (unsigned i = 0; i < 6; ++i) {
        for (unsigned k = 0; k < 16; ++k) p->Scaling4x4[i][k] = (uint8_t)(1 + i * 16 + k);
        for (unsigned k = 0; k < 64; ++k) {
            p->Scaling8x8[i][k] = (uint8_t)(1 + k);
            p->Scaling16x16[i][k] = (uint8_t)(100 + k);
        }
        p->ScalingDc16x16[i] = (uint8_t)(10 + i);
    }
    for (unsigned k = 0; k < 64; ++k) p->Scaling32x32[0][k] = p->Scaling32x32[1][k] = (uint8_t)(200 - k);
    p->ScalingDc32x32[0] = 30; p->ScalingDc32x32[1] = 31;
    p->SliceType = SUNXI_VE_HEVC_SLICE_B;
    p->WeightedPred = 0; p->WeightedBipred = 0;
    p->NumRefIdxL1Active = 1; p->RefPicList[1][0] = 3;
    p->Frames[3].PicOrderCnt = 20;                     /* after the current picture */
    p->TilesEnabled = 0; p->EntropyCodingSync = 0; p->NumEntryPoints = 0; d.EntryPointsPhys = 0;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceOk);

    MOCK_VE *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    EXPECT(SunxiVeHwHevcStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SCALING_LIST_CTRL0), SUNXI_VE_HEVC_SCALING_FROM_SRAM);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SCALING_DC0), 10u | (11u << 8) | (30u << 16) | (31u << 24));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SCALING_DC1), 12u | (13u << 8) | (14u << 16) | (15u << 24));
    /* 8x8: column 0, rows 0-3 = raster 0, 8, 16, 24 -> values 1, 9, 17, 25 */
    EXPECT_EQ(Sram(m, 0x800), 1u | (9u << 8) | (17u << 16) | (25u << 24));
    EXPECT_EQ(Sram(m, 0x804), 33u | (41u << 8) | (49u << 16) | (57u << 24));
    EXPECT_EQ(Sram(m, 0x808), 2u | (10u << 8) | (18u << 16) | (26u << 24));
    /* 32x32 after six 8x8 lists of 64 bytes */
    EXPECT_EQ(Sram(m, 0x800 + 6 * 64), 200u | (192u << 8) | (184u << 16) | (176u << 24));
    /* 16x16 after two 32x32 */
    EXPECT_EQ(Sram(m, 0x800 + 8 * 64), 100u | (108u << 8) | (116u << 16) | (124u << 24));
    /* 4x4 after six 16x16: list 0 column 0 = raster 0, 4, 8, 12 */
    EXPECT_EQ(Sram(m, 0x800 + 14 * 64), 1u | (5u << 8) | (9u << 16) | (13u << 24));
    EXPECT_EQ(Sram(m, 0x800 + 14 * 64 + 16 * 5 + 12), (uint32_t)(81 + 3) | (85u + 3u) << 8 | (89u + 3u) << 16 | (93u + 3u) << 24);
    EXPECT_EQ(Sram(m, 0x800 + 14 * 64 + 6 * 16), 0u);  /* nothing beyond */
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SLICE_HDR0) & (3u << 2), 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SLICE_HDR1) & SUNXI_VE_HEVC_SLICE1_NO_BACKWARD_PRED, 0u);
    EXPECT_EQ(Sram(m, SUNXI_VE_HEVC_SRAM_REF_LIST1), 0x83u);
    EXPECT_EQ(Sram(m, SUNXI_VE_HEVC_SRAM_WEIGHT_LUMA_L0), 0u);  /* no weighted prediction: none written */
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_TILE_START_CTB), 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_TILE_END_CTB), 0u);
    free(m);
}

typedef void (*MUTATE)(SUNXI_VE_HEVC_SLICE_DESC *d, SUNXI_VE_HEVC_SLICE_EXTENTS *e);

#define CASE(name, body) static void name(SUNXI_VE_HEVC_SLICE_DESC *d, SUNXI_VE_HEVC_SLICE_EXTENTS *e) \
    { (void)d; (void)e; body; }
CASE(m10bit, d->Hevc.BitDepthLumaMinus8 = 2)
CASE(m422, d->Hevc.ChromaFormatIdc = 2)
CASE(mWide, d->Hevc.PicWidth = 8200)
CASE(mOddWidth, d->Hevc.PicWidth = 1924)
CASE(mCtb8, d->Hevc.Log2DiffMaxMinCbSize = 0)
CASE(mTbTooBig, d->Hevc.Log2MinTbSizeMinus2 = 2; d->Hevc.Log2DiffMaxMinTbSize = 2)
CASE(mDepth, d->Hevc.MaxTransformHierarchyDepthInter = 5)
CASE(mPcmBig, d->Hevc.Log2DiffMaxMinPcmCbSize = 3)
CASE(mQpInit, d->Hevc.InitQpMinus26 = 26)
CASE(mCbOff, d->Hevc.PpsCbQpOffset = 13)
CASE(mMerge, d->Hevc.Log2ParallelMergeLevelMinus2 = 5)
CASE(mTilesWpp, d->Hevc.TilesEnabled = 1)
CASE(mNal, d->Hevc.NalUnitType = 12)
CASE(mTid, d->Hevc.NuhTemporalIdPlus1 = 0)
CASE(mType, d->Hevc.SliceType = 3)
CASE(mAddr, d->Hevc.SliceSegmentAddress = 30 * 17)
CASE(mFirstAddr, d->Hevc.FirstSliceSegmentInPic = 1)
CASE(mRefs0, d->Hevc.NumRefIdxL0Active = 0)
CASE(mRefs17, d->Hevc.NumRefIdxL0Active = 17)
CASE(mCol, d->Hevc.CollocatedRefIdx = 2)
CASE(mTmvp, d->Hevc.SpsTemporalMvp = 0)
CASE(mMergeCand, d->Hevc.FiveMinusMaxNumMergeCand = 5)
CASE(mSliceQp, d->Hevc.SliceQpDelta = 60)
CASE(mSliceCb, d->Hevc.SliceCbQpOffset = -11)
CASE(mBeta, d->Hevc.SliceBetaOffsetDiv2 = 7)
CASE(mDenom, d->Hevc.ChromaLog2WeightDenom = 8)
CASE(mTile, d->Hevc.TileEndX = 30)
CASE(mTileOutside, d->Hevc.TileStartY = 4)
CASE(mEntries, d->Hevc.NumEntryPoints = SUNXI_VE_HEVC_MAX_ENTRY_POINTS + 1)
CASE(mEntryAddr, d->EntryPointsPhys = 0)
CASE(mEntryAlign, d->EntryPointsPhys += 4)
CASE(mEntriesNoTools, d->Hevc.EntropyCodingSync = 0)
CASE(mBsAlign, d->BitstreamPhys += 16)
CASE(mBsHigh, d->BitstreamPhys = 0xFFFFFF00ull)
CASE(mBsZero, d->BitstreamBytes = 0)
CASE(mOffset, d->SliceDataBitOffset = 121)
CASE(mOffsetEnd, d->SliceDataBitOffset = 8000)
CASE(mNeighbor, d->NeighborPhys = 0x40100080u)
CASE(mPitch, d->Pitch = 1904)
CASE(mPitchOdd, d->Pitch = 1928)
CASE(mPitchWide, d->Pitch = 1984)
CASE(mFrameAlign, d->Hevc.Frames[3].ChromaPhys += 64)
CASE(mFrameHigh, d->Hevc.Frames[0].MvColPhys = 0x100000000ull)
CASE(mNoCur, d->Hevc.Frames[16].LumaPhys = 0)
CASE(mRefEmpty, d->Hevc.RefPicList[0][1] = 5)
CASE(mRefCur, d->Hevc.RefPicList[0][1] = 16)
CASE(mNoChroma, d->Hevc.Frames[0].ChromaPhys = 0)
CASE(mScaling0, d->Hevc.ScalingListEnabled = 1)

static void TestChecks(void)
{
    static const struct { MUTATE m; SUNXI_VE_SLICE_CHECK want; const char *name; } cases[] = {
        { m10bit, SunxiVeSliceUnsupported, "10-bit" },
        { m422, SunxiVeSliceUnsupported, "4:2:2" },
        { mWide, SunxiVeSliceUnsupported, "too wide" },
        { mOddWidth, SunxiVeSliceBadValue, "width not a multiple of MinCb" },
        { mCtb8, SunxiVeSliceUnsupported, "CTB 8" },
        { mTbTooBig, SunxiVeSliceBadValue, "TB of 64" },
        { mDepth, SunxiVeSliceBadValue, "hierarchy depth" },
        { mPcmBig, SunxiVeSliceBadValue, "PCM size" },
        { mQpInit, SunxiVeSliceBadValue, "init_qp" },
        { mCbOff, SunxiVeSliceBadValue, "pps_cb_qp_offset" },
        { mMerge, SunxiVeSliceBadValue, "parallel merge level" },
        { mTilesWpp, SunxiVeSliceUnsupported, "tiles and WPP" },
        { mNal, SunxiVeSliceBadValue, "NAL type" },
        { mTid, SunxiVeSliceBadValue, "temporal id" },
        { mType, SunxiVeSliceBadValue, "slice type" },
        { mAddr, SunxiVeSliceBadValue, "slice address" },
        { mFirstAddr, SunxiVeSliceBadValue, "first slice not at 0" },
        { mRefs0, SunxiVeSliceBadValue, "no references" },
        { mRefs17, SunxiVeSliceBadValue, "17 references" },
        { mCol, SunxiVeSliceBadValue, "collocated_ref_idx" },
        { mTmvp, SunxiVeSliceBadValue, "TMVP without the SPS flag" },
        { mMergeCand, SunxiVeSliceBadValue, "merge candidates" },
        { mSliceQp, SunxiVeSliceBadValue, "slice QP" },
        { mSliceCb, SunxiVeSliceBadValue, "pps + slice Cb offset" },
        { mBeta, SunxiVeSliceBadValue, "beta offset" },
        { mDenom, SunxiVeSliceBadValue, "chroma denominator" },
        { mTile, SunxiVeSliceBadValue, "tile beyond the picture" },
        { mTileOutside, SunxiVeSliceBadValue, "slice outside its tile" },
        { mEntries, SunxiVeSliceUnsupported, "entry points" },
        { mEntryAddr, SunxiVeSliceBadArgument, "entry points without memory" },
        { mEntryAlign, SunxiVeSliceBadAlignment, "entry point table alignment" },
        { mEntriesNoTools, SunxiVeSliceBadValue, "entry points without tiles / WPP" },
        { mBsAlign, SunxiVeSliceBadAlignment, "bitstream alignment" },
        { mBsHigh, SunxiVeSliceAddressAbove4G, "bitstream at 4 GiB" },
        { mBsZero, SunxiVeSliceBadArgument, "empty bitstream" },
        { mOffset, SunxiVeSliceBadValue, "unaligned slice data" },
        { mOffsetEnd, SunxiVeSliceBadValue, "slice data past the end" },
        { mNeighbor, SunxiVeSliceBadAlignment, "neighbour alignment" },
        { mPitch, SunxiVeSliceBadValue, "pitch too small" },
        { mPitchOdd, SunxiVeSliceBadValue, "pitch 1928 (not a multiple of 16)" },
        { mPitchWide, SunxiVeSliceOk, "pitch 1984 (wider, a multiple of 16)" },
        { mFrameAlign, SunxiVeSliceBadAlignment, "chroma alignment" },
        { mFrameHigh, SunxiVeSliceAddressAbove4G, "motion data above 4 GiB" },
        { mNoCur, SunxiVeSliceBadFrame, "no current picture" },
        { mRefEmpty, SunxiVeSliceBadFrame, "reference slot empty" },
        { mRefCur, SunxiVeSliceBadFrame, "reference names slot 16" },
        { mNoChroma, SunxiVeSliceBadFrame, "slot without chroma" },
        { mScaling0, SunxiVeSliceBadValue, "scaling factor 0" },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        SUNXI_VE_HEVC_SLICE_DESC d;
        SUNXI_VE_HEVC_SLICE_EXTENTS e;
        MakeSlice(&d, &e);
        cases[i].m(&d, &e);
        const SUNXI_VE_SLICE_CHECK got = SunxiVeHwHevcCheckSlice(&d);
        if (got != cases[i].want) {
            printf("FAIL check '%s': %d, want %d\n", cases[i].name, (int)got, (int)cases[i].want);
            failures++;
        }
    }
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(NULL), SunxiVeSliceBadArgument);
}

static void TestFits(void)
{
    SUNXI_VE_HEVC_SLICE_DESC d;
    SUNXI_VE_HEVC_SLICE_EXTENTS e;
    MakeSlice(&d, &e);
    EXPECT(SunxiVeHwHevcSliceFits(&d, &e));
    /* bitstream: 1000 + 64 bytes run into the fifth 256-byte block */
    e.Bitstream = 1280; EXPECT(SunxiVeHwHevcSliceFits(&d, &e));
    e.Bitstream = 1279; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeSlice(&d, &e);
    e.Neighbor = 2u * 794u * 1024u - 1u; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeSlice(&d, &e);
    e.EntryPoints = 5u * 4u; EXPECT(SunxiVeHwHevcSliceFits(&d, &e));
    e.EntryPoints = 5u * 4u - 1u; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    d.Hevc.EntropyCodingSync = 0; d.Hevc.TilesEnabled = 1;
    e.EntryPoints = 5u * 16u - 1u; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeSlice(&d, &e);
    e.Frames[3].Luma = 1920u * 1088u - 1u; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeSlice(&d, &e);
    e.Frames[16].Chroma = 1920u * 1088u / 2u - 1u; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeSlice(&d, &e);
    e.Frames[0].MvCol = 30u * 17u * 160u; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeSlice(&d, &e);
    d.Pitch = 2048; EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));     /* rows of 2048 bytes no longer fit */
    /* an empty slot is not looked at */
    MakeSlice(&d, &e);
    d.Hevc.Frames[7].LumaPhys = 0; e.Frames[7].Luma = 0; EXPECT(SunxiVeHwHevcSliceFits(&d, &e));
}

static void TestIrq(void)
{
    MOCK_VE *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    EXPECT_EQ(SunxiVeHwHevcAckIrq(&io), 0u);
    m->regs[SUNXI_VE_HEVC_CTRL / 4u] = 0x80000007u;
    m->regs[SUNXI_VE_HEVC_STATUS / 4u] = (1u << 8) | 1u;
    EXPECT_EQ(SunxiVeHwHevcAckIrq(&io), 1u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_CTRL), 0x80000000u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_STATUS) & 7u, 0u);
    m->regs[SUNXI_VE_HEVC_CTB_NUM / 4u] = 510u;
    EXPECT_EQ(SunxiVeHwHevcDecodedCtbs(&io), 510u);
    m->regs[SUNXI_VE_MODE / 4u] = 0x00030001u;
    m->regs[SUNXI_VE_HEVC_CTRL / 4u] = 7u;
    m->regs[SUNXI_VE_HEVC_STATUS / 4u] = 6u;
    SunxiVeHwHevcQuiesce(&io);
    EXPECT_EQ(Reg(m, SUNXI_VE_MODE), 0x00030004u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_CTRL), 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_STATUS), 0u);
    /* a bit reader that never comes back */
    SUNXI_VE_HEVC_SLICE_DESC d;
    SUNXI_VE_HEVC_SLICE_EXTENTS e;
    MakeSlice(&d, &e);
    memset(m, 0, sizeof(*m));
    m->busyReads = 1000000u;
    EXPECT(!SunxiVeHwHevcStartSlice(&io, 0u, &d));
    EXPECT(!m->decoded);
    free(m);
}

/* Main 10: the 2-bit plane behind every frame, P010 through the secondary output. */
static void MakeMain10(SUNXI_VE_HEVC_SLICE_DESC *d, SUNXI_VE_HEVC_SLICE_EXTENTS *e)
{
    MakeSlice(d, e);
    d->Hevc.BitDepthLumaMinus8 = 2;
    d->Hevc.BitDepthChromaMinus8 = 2;
    d->TwoBitStride = SUNXI_VE_HEVC_TWOBIT_STRIDE(1920u);           /* 480 */
    d->TwoBitOffset = 1920u * 1088u * 3u / 2u;
    const uint64_t frame = (uint64_t)d->TwoBitOffset + 480u * 1088u * 3u / 2u;
    for (unsigned i = 0; i < SUNXI_VE_HEVC_MAX_FRAMES; ++i)
        if (d->Hevc.Frames[i].LumaPhys) e->Frames[i].Luma = frame;
    d->SecondaryFormat = SUNXI_VE_HEVC_SECONDARY_P010;
    d->SecondaryPitch = 3840;
    d->SecondaryLumaPhys = 0x70000000u;
    d->SecondaryChromaPhys = 0x70000000u + 3840u * 1088u;
    e->SecondaryLuma = 3840u * 1088u * 3u / 2u;
    e->SecondaryChroma = 3840u * 1088u / 2u;
}

static void TestMain10(void)
{
    SUNXI_VE_HEVC_SLICE_DESC d;
    SUNXI_VE_HEVC_SLICE_EXTENTS e;
    EXPECT_EQ(SUNXI_VE_HEVC_TWOBIT_STRIDE(352u), 96u);
    MakeMain10(&d, &e);
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceOk);
    EXPECT(SunxiVeHwHevcSliceFits(&d, &e));

    MOCK_VE *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    m->regs[SUNXI_VE_PRIMARY_OUT_FMT / 4u] = 0x00030000u;
    EXPECT(SunxiVeHwHevcStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d));
    EXPECT(m->decoded);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_OFFSET_FIRST_OUT), 1920u * 1088u * 3u / 2u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_10BIT_CONFIGURE), 480u | (1u << 23));
    EXPECT_EQ(Reg(m, SUNXI_VE_PRIMARY_OUT_FMT), 0x00030044u);
    EXPECT_EQ(Reg(m, SUNXI_VE_SECONDARY_OUT), (1u << 30) | (3840u * 1088u / 4u));
    EXPECT_EQ(Reg(m, SUNXI_VE_SECONDARY_STRIDE), 3840u | (1920u << 16));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SDRT_CTRL), 0u);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SDRT_LUMA), 0x70000000u >> 8);
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SDRT_CHROMA), (0x70000000u + 3840u * 1088u) >> 8);
    EXPECT_EQ(m->ctrlAtDecode, 7u | (1u << 9));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_SPS) & (0x3Fu << 3), (2u << 6) | (2u << 3));

    /* 10-bit without the secondary output: the 2-bit plane only, CTRL as for 8-bit */
    d.SecondaryFormat = SUNXI_VE_HEVC_SECONDARY_NONE;
    d.SecondaryPitch = 0; d.SecondaryLumaPhys = 0; d.SecondaryChromaPhys = 0;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceOk);
    memset(m, 0, sizeof(*m));
    EXPECT(SunxiVeHwHevcStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d));
    EXPECT_EQ(Reg(m, SUNXI_VE_HEVC_10BIT_CONFIGURE), 480u);
    EXPECT_EQ(m->ctrlAtDecode, 7u);
    free(m);

    /* refusals */
    MakeMain10(&d, &e); d.Hevc.BitDepthChromaMinus8 = 0;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceUnsupported);
    MakeMain10(&d, &e); d.Hevc.BitDepthLumaMinus8 = d.Hevc.BitDepthChromaMinus8 = 1;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceUnsupported);
    MakeMain10(&d, &e); d.TwoBitStride = 448;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadValue);
    MakeMain10(&d, &e); d.TwoBitOffset -= 256u;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadValue);
    MakeMain10(&d, &e); d.TwoBitOffset += 16u;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadValue);
    MakeMain10(&d, &e); d.SecondaryPitch = 3824;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadValue);
    MakeMain10(&d, &e); d.SecondaryChromaPhys += 16u;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadAlignment);
    MakeMain10(&d, &e); d.SecondaryLumaPhys = 0;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadArgument);
    MakeMain10(&d, &e); d.SecondaryFormat = 2;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadValue);
    /* 8-bit: no 2-bit plane, no P010 */
    MakeSlice(&d, &e); d.TwoBitStride = 480;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceBadValue);
    MakeMain10(&d, &e); d.Hevc.BitDepthLumaMinus8 = d.Hevc.BitDepthChromaMinus8 = 0; d.TwoBitOffset = d.TwoBitStride = 0;
    EXPECT_EQ(SunxiVeHwHevcCheckSlice(&d), SunxiVeSliceUnsupported);
    /* sizes */
    MakeMain10(&d, &e); e.Frames[3].Luma -= 1u;
    EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
    MakeMain10(&d, &e); e.SecondaryChroma -= 1u;
    EXPECT(!SunxiVeHwHevcSliceFits(&d, &e));
}

int main(void)
{
    TestBufferSizes();
    TestMain10();
    TestProgramming();
    TestScalingAndB();
    TestChecks();
    TestFits();
    TestIrq();
    if (failures) {
        printf("%u failure(s)\n", failures);
        return 1;
    }
    printf("test_ve_hw_hevc: all passed\n");
    return 0;
}

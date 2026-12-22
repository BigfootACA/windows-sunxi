/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the VP8 register layer (ve_hw_vp8.c): register values, the
 * header walk against a scripted boolean decoder (the bits the "engine"
 * returns decide what the walk reads next, as on the chip), and the checks.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw.c ve_hw_vp8.c test_ve_hw_vp8.c -o t && ./t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];
    const uint32_t *script;     /* values GET_BITS returns, in order */
    unsigned scriptLen, scriptAt;
    unsigned gets, updateCoef, decode;
    uint32_t getArgs[512];
    int coefBeforeGets;         /* GET_BITS issued before UPDATE_COEF */
    uint32_t ctrlAtDecode;
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off) { return ((MOCK *)ctx)->regs[off / 4u]; }

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (off == SUNXI_VE_H264_TRIGGER) {
        const uint32_t t = v & 0xFu;
        if (t == SUNXI_VE_H264_TRIG_VP8_GET_BITS) {
            if (m->gets < 512) m->getArgs[m->gets] = v;
            m->gets++;
            m->regs[SUNXI_VE_H264_BASIC_BITS / 4u] = m->scriptAt < m->scriptLen ? m->script[m->scriptAt++] : 0u;
        } else if (t == SUNXI_VE_H264_TRIG_VP8_UPDATE_COEF) {
            m->updateCoef++;
            m->coefBeforeGets = (int)m->gets;
        } else if (t == SUNXI_VE_H264_TRIG_VP8_DECODE) {
            m->decode++;
            m->ctrlAtDecode = m->regs[SUNXI_VE_H264_CTRL / 4u];
        }
        return;
    }
    if (off == SUNXI_VE_H264_STATUS) { m->regs[off / 4u] &= ~v; return; }
    m->regs[off / 4u] = v;
}

static unsigned failures;
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)

static void Make(SUNXI_VE_VP8_DESC *d, SUNXI_VE_VP8_EXTENTS *e, int key)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_VP8_PARAMS *p = &d->Vp8;
    p->Width = 352; p->Height = 288; p->KeyFrame = (uint8_t)key; p->Version = 0;
    p->SegmentationEnabled = 1; p->UpdateMbSegmentationMap = 1; p->SegmentAbsDelta = 0;
    p->SegmentQuant[0] = -5; p->SegmentQuant[3] = 20; p->SegmentLf[1] = -3;
    p->FilterLevel = 40; p->Sharpness = 3; p->LfDeltaEnabled = 1; p->LfDeltaUpdate = 1;
    p->RefLfDelta[0] = 2; p->RefLfDelta[1] = -2; p->ModeLfDelta[3] = -63;
    p->Log2Partitions = 2; p->BaseQIndex = 60; p->Y1DcDelta = -15; p->UvAcDelta = 15;
    p->SignBiasAltref = 1; p->MbNoCoeffSkip = 1; p->LastFrameP = 1; p->LastSharpness = 5;
    p->FirstPartSize = 1000;
    for (unsigned k = 0; k < 4; ++k) {
        p->Frames[k].LumaPhys = 0x50000000ull + 0x100000ull * k;
        p->Frames[k].ChromaPhys = p->Frames[k].LumaPhys + 352u * 288u;
        e->Frames[k].Luma = 352u * 288u * 3u / 2u;
        e->Frames[k].Chroma = 352u * 288u / 2u;
    }
    d->BitstreamPhys = 0x40000000u; d->BitstreamBytes = 5000; d->Pitch = 352; d->EntropyPhys = 0x40100000u;
    e->Bitstream = 5064; e->Entropy = SUNXI_VE_VP8_ENTROPY_BYTES;
}

static void TestKeyFrame(void)
{
    SUNXI_VE_VP8_DESC d; SUNXI_VE_VP8_EXTENTS e;
    Make(&d, &e, 1);
    EXPECT_EQ(SunxiVeHwVp8CheckFrame(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwVp8FrameFits(&d, &e), 1);
    e.Entropy -= 1; EXPECT_EQ(SunxiVeHwVp8FrameFits(&d, &e), 0);
    /*
     * A key frame header as the boolean decoder returns it: color space, clamping,
     * segmentation on (map update 1, data update 0, 3 tree probs: present, absent, present),
     * filter type, level, sharpness, lf adj on with no delta update, partitions, y_ac_qi,
     * five absent deltas, refresh_entropy; then skip flag 1 + prob.
     */
    static const uint32_t script[] = {
        0, 0,                       /* color space, clamping */
        1, 1, 0, 1, 200, 0, 1, 77,  /* segmentation */
        0, 40, 3,                   /* filter */
        1, 0,                       /* lf adj, no update */
        2, 60,                      /* partitions, y_ac_qi */
        0, 0, 0, 0, 0,              /* deltas */
        1,                          /* refresh_entropy_probs */
        1, 250,                     /* mb_no_coeff_skip, prob_skip_false */
    };
    MOCK *m = calloc(1, sizeof(*m));
    m->script = script; m->scriptLen = sizeof(script) / sizeof(script[0]);
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    EXPECT_EQ(SunxiVeHwVp8StartFrame(&io, SUNXI_VE_QUIRKS_DEFAULT, &d), 1);
    EXPECT_EQ(m->gets, m->scriptLen);
    EXPECT_EQ(m->updateCoef, 1);
    EXPECT_EQ(m->coefBeforeGets, m->scriptLen - 2);
    EXPECT_EQ(m->decode, 1);
    /* the 8-bit reads say so: bin length 7 at [18:16], probability 128 at [31:24] */
    EXPECT_EQ(m->getArgs[6], 0x8007000Fu);          /* tree prob 1: 8 bits */
    EXPECT_EQ(m->getArgs[5], 0x8000000Fu);          /* its flag */
    EXPECT_EQ(m->getArgs[0], 0x8000000Fu);
    EXPECT_EQ(m->regs[SUNXI_VE_MODE / 4u], 1u | (3u << 16) | (1u << 20));
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_FIRST_PART_LEN / 4u], 8000u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_PART_SIZE_OFFSET / 4u], 1010u);
    EXPECT_EQ(m->regs[SUNXI_VE_H264_VLD_OFFSET / 4u], 80u);
    EXPECT_EQ(m->regs[SUNXI_VE_H264_VLD_LEN / 4u], 40000u);
    EXPECT_EQ(m->regs[SUNXI_VE_H264_VLD_END / 4u], 0x40000000u + 5000u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_ENTROPY_ADDR / 4u], 0x40100000u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_PPS / 4u],
              (5u << 28) | (1u << 27) | (1u << 26) | (1u << 24) | (1u << 22) | (2u << 20) | (1u << 19) | (1u << 18) |
                  (40u << 12) | (3u << 8) | (1u << 6) | (1u << 4));
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_QP_DELTA / 4u], (15u << 27) | (0x11u << 7) | 60u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_FSIZE / 4u], (22u << 8) | 18u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_PICSIZE / 4u], (352u << 16) | 288u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_SEGMENT_QUANT / 4u], 0xFBu | (20u << 24));
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_SEGMENT_LF / 4u], 0xFDu << 8);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_REF_LF_DELTA / 4u], 2u | (0x7Eu << 8));
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_MODE_LF_DELTA / 4u], 0x41u << 24);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_ALT_LUMA / 4u], 0x50300000u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_BWD_CHROMA / 4u], 0x50200000u + 352u * 288u);
    EXPECT_EQ(m->ctrlAtDecode, SUNXI_VE_H264_CTRL_VP8 | SUNXI_VE_H264_CTRL_BIT10 | 3u);   /* bit 10 kept (default quirks) */
    free(m);
}

static void TestInterFrame(void)
{
    SUNXI_VE_VP8_DESC d; SUNXI_VE_VP8_EXTENTS e;
    Make(&d, &e, 0);
    d.Vp8.Version = 3;
    d.Vp8.Frames[3].LumaPhys = d.Vp8.Frames[3].ChromaPhys = 0;       /* no alt ref: the current frame */
    /* inter: segmentation off, filter, lf adj on + update (8 deltas: one present), partitions,
     * q, one delta present, refs (golden refreshed, alt not: copy 2 bits), sign biases,
     * refresh entropy, refresh last; skip off; intra/last/gf probs; 16x16 update on; chroma off;
     * 38 mv update flags: two present. */
    uint32_t script[128];
    unsigned n = 0;
    script[n++] = 0;                                 /* segmentation */
    script[n++] = 0; script[n++] = 20; script[n++] = 0;
    script[n++] = 1; script[n++] = 1;                /* adj, update */
    script[n++] = 1; script[n++] = 9; script[n++] = 1;
    for (int i = 0; i < 7; ++i) script[n++] = 0;
    script[n++] = 0; script[n++] = 50;
    script[n++] = 1; script[n++] = 3; script[n++] = 0;
    for (int i = 0; i < 4; ++i) script[n++] = 0;
    script[n++] = 1; script[n++] = 0; script[n++] = 2;   /* refresh golden, not alt, copy */
    script[n++] = 0; script[n++] = 1;                    /* sign biases */
    script[n++] = 0; script[n++] = 1;                    /* refresh entropy, refresh last */
    const unsigned beforeCoef = n;
    script[n++] = 0;                                     /* skip off */
    script[n++] = 10; script[n++] = 20; script[n++] = 30;
    script[n++] = 1; for (int i = 0; i < 4; ++i) script[n++] = 100;
    script[n++] = 0;
    for (int i = 0; i < 38; ++i) {
        script[n++] = (i == 5 || i == 30) ? 1 : 0;
        if (i == 5 || i == 30) script[n++] = 64;
    }
    MOCK *m = calloc(1, sizeof(*m));
    m->script = script; m->scriptLen = n;
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    EXPECT_EQ(SunxiVeHwVp8CheckFrame(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwVp8StartFrame(&io, 0, &d), 1);
    EXPECT_EQ(m->gets, n);
    EXPECT_EQ(m->coefBeforeGets, beforeCoef);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_PART_SIZE_OFFSET / 4u], 1003u);
    EXPECT_EQ(m->regs[SUNXI_VE_H264_VLD_OFFSET / 4u], 24u);
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_PPS / 4u] & 0x8000000Fu, 0x80000009u);   /* P frame, LPF off, full pixel */
    EXPECT_EQ(m->regs[SUNXI_VE_VP8_ALT_LUMA / 4u], 0x50000000u);
    /* the first MV update flag reads at mv_entropy_update_probs[0][0] = 237 */
    unsigned firstMv = n - (38 + 2);
    EXPECT_EQ(m->getArgs[firstMv] >> 24, 237u);
    EXPECT_EQ(m->getArgs[n - 1] >> 24, 254u);        /* the last flag: mv_entropy_update_probs[1][18] */
    EXPECT_EQ(m->getArgs[n - 1 - 7] & 0x00FF0000u, 0x00060000u);   /* the 7-bit value after flag 30 */
    free(m);
}

static void TestStall(void)
{
    SUNXI_VE_VP8_DESC d; SUNXI_VE_VP8_EXTENTS e;
    Make(&d, &e, 1);
    MOCK *m = calloc(1, sizeof(*m));
    m->regs[SUNXI_VE_H264_STATUS / 4u] = SUNXI_VE_H264_STAT_VLD_BUSY;     /* never goes idle */
    SUNXI_VE_HW_IO io = { m, MockRead, MockWrite };
    EXPECT_EQ(SunxiVeHwVp8StartFrame(&io, 0, &d), 0);
    EXPECT_EQ(m->decode, 0);
    EXPECT_EQ(m->gets, 1);                                               /* gave up at the first */
    free(m);
}

static void TestChecks(void)
{
    for (int c = 1; c <= 14; ++c) {
        SUNXI_VE_VP8_DESC d; SUNXI_VE_VP8_EXTENTS e;
        Make(&d, &e, 1);
        SUNXI_VE_VP8_PARAMS *p = &d.Vp8;
        SUNXI_VE_SLICE_CHECK want = SunxiVeSliceBadValue;
        switch (c) {
        case 1: p->Width = 4096; want = SunxiVeSliceUnsupported; break;
        case 2: p->Version = 4; break;
        case 3: p->FilterLevel = 64; break;
        case 4: p->BaseQIndex = 128; break;
        case 5: p->UvDcDelta = 16; break;
        case 6: p->SegmentAbsDelta = 1; p->SegmentQuant[0] = -1; break;
        case 7: p->RefLfDelta[2] = -64; break;
        case 8: p->FirstPartSize = 4991; break;          /* 10 + 4991 > 5000 */
        case 9: d.EntropyPhys = 0; want = SunxiVeSliceBadArgument; break;
        case 10: d.EntropyPhys += 16; want = SunxiVeSliceBadAlignment; break;
        case 11: d.Pitch = 344; break;
        case 12: p->Frames[0].LumaPhys = 0; want = SunxiVeSliceBadFrame; break;
        case 13: p->Frames[2].ChromaPhys += 4; want = SunxiVeSliceBadAlignment; break;
        case 14: d.BitstreamPhys += 8; want = SunxiVeSliceBadAlignment; break;
        }
        const SUNXI_VE_SLICE_CHECK got = SunxiVeHwVp8CheckFrame(&d);
        if (got != want) { printf("FAIL check case %d: %d, want %d\n", c, (int)got, (int)want); failures++; }
    }
}

int main(void)
{
    TestKeyFrame();
    TestInterFrame();
    TestStall();
    TestChecks();
    if (failures) { printf("%u failure(s)\n", failures); return 1; }
    printf("test_ve_hw_vp8: all passed\n");
    return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of g2d_hw.c against a register-array model of the G2D block. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "g2d_hw.h"
#include "blit_validate.h"

#define REG_WORDS (0x30000u / 4u)

typedef struct {
    uint32_t r[REG_WORDS];
    uint32_t writes;
} MOCK_G2D;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_G2D *m = (MOCK_G2D *)ctx;
    assert((off & 3u) == 0u && off < 0x30000u);
    if (off == SUNXI_G2D_VERSION) return 0x01300000u;
    return m->r[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_G2D *m = (MOCK_G2D *)ctx;
    assert((off & 3u) == 0u && off < 0x30000u);
    m->r[off / 4u] = val;
    m->writes++;
}

#define REG(m, off) ((m)->r[(off) / 4u])

static void CheckCommonMixerStart(const MOCK_G2D *m)
{
    assert(REG(m, SUNXI_G2D_AHB_RST) == (SUNXI_G2D_RST_MIXER_RELEASE | SUNXI_G2D_RST_ROT_RELEASE));
    assert(REG(m, SUNXI_G2D_MCLK_GATE) == SUNXI_G2D_MCLK_GATE_EN);
    assert(REG(m, SUNXI_G2D_MIXER_INT) == (SUNXI_G2D_MIXER_INT_FINISH | SUNXI_G2D_MIXER_INT_FINISH_EN));
    assert(REG(m, SUNXI_G2D_MIXER_CTL) == SUNXI_G2D_MIXER_CTL_START);
    assert(REG(m, SUNXI_G2D_BLD_ROP_CTRL) == 0xF0u);
    assert(REG(m, SUNXI_G2D_BLD_ROP_CH3_INDEX0) == 0x41000u);
}

static int32_t Sext(uint32_t v, unsigned bits)
{
    const uint32_t s = 1u << (bits - 1u);
    v &= (1u << bits) - 1u;
    return (int32_t)(v ^ s) - (int32_t)s;
}

/* Recompute limited-range YCbCr -> full RGB in floating point. */
static void CheckCsc(bool bt709)
{
    const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1.0 - kr - kb;
    const double ys = 255.0 / 219.0, cs = 255.0 / 224.0;
    const double want[3][3] = {
        { ys, 0.0, cs * 2.0 * (1.0 - kr) },
        { ys, -cs * 2.0 * (1.0 - kb) * kb / kg, -cs * 2.0 * (1.0 - kr) * kr / kg },
        { ys, cs * 2.0 * (1.0 - kb), 0.0 },
    };
    uint32_t m[12];
    SunxiG2dHwCscYuvToRgb(bt709, m);
    for (int row = 0; row < 3; ++row) {
        int32_t c[3];
        for (int col = 0; col < 3; ++col) {
            c[col] = Sext(m[row * 4 + col], 13);
            assert(c[col] == (int32_t)lround(want[row][col] * 1024.0));
        }
        const int32_t k = Sext(m[row * 4 + 3], 20);
        assert(k == -(16 * c[0] + 128 * c[1] + 128 * c[2]));
        /* Black, white and mid grey convert to 0, 255, 128 within 1. */
        const int yv[3] = { 16, 235, 126 };
        const int out[3] = { 0, 255, 128 };
        for (int t = 0; t < 3; ++t) {
            const double px = (c[0] * yv[t] + c[1] * 128 + c[2] * 128 + k) / 1024.0;
            assert(fabs(px - out[t]) <= 1.0);
        }
    }
}

/* Every video-path CSC table against the formulas, within 1 of 1024. */
static void CheckVideoCscTables(void)
{
    static const double kK[3][2] = { { 0.299, 0.114 }, { 0.2126, 0.0722 }, { 0.2627, 0.0593 } };
    for (int cs = 0; cs < 3; ++cs) {
        const double kr = kK[cs][0], kb = kK[cs][1], kg = 1.0 - kr - kb;
        for (int full = 0; full < 2; ++full) {
            uint32_t t[12];
            const double ys = full ? 1.0 : 255.0 / 219.0, csc = full ? 1.0 : 255.0 / 224.0;
            const double y2r[3][3] = {
                { ys, 0.0, csc * 2.0 * (1.0 - kr) },
                { ys, -csc * 2.0 * (1.0 - kb) * kb / kg, -csc * 2.0 * (1.0 - kr) * kr / kg },
                { ys, csc * 2.0 * (1.0 - kb), 0.0 },
            };
            SunxiG2dHwCscTable(true, (SUNXI_G2D_COLOR_SPACE)cs, full != 0, t);
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) assert(fabs((int32_t)t[r * 4 + c] - y2r[r][c] * 1024.0) <= 1.0);
                const double k = -((full ? 0.0 : 16.0) * (int32_t)t[r * 4] + 128.0 * (int32_t)t[r * 4 + 1] +
                                   128.0 * (int32_t)t[r * 4 + 2]);
                assert((double)(int32_t)t[r * 4 + 3] == k);
            }
            const double ys2 = full ? 1.0 : 219.0 / 255.0, cs2 = full ? 1.0 : 224.0 / 255.0;
            const double r2y[3][4] = {
                { kr * ys2, kg * ys2, kb * ys2, full ? 0.0 : 16.0 },
                { -kr / (2.0 * (1.0 - kb)) * cs2, -kg / (2.0 * (1.0 - kb)) * cs2, 0.5 * cs2, 128.0 },
                { 0.5 * cs2, -kg / (2.0 * (1.0 - kr)) * cs2, -kb / (2.0 * (1.0 - kr)) * cs2, 128.0 },
            };
            SunxiG2dHwCscTable(false, (SUNXI_G2D_COLOR_SPACE)cs, full != 0, t);
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) assert(fabs((int32_t)t[r * 4 + c] - r2y[r][c] * 1024.0) <= 1.0);
                assert((int32_t)t[r * 4 + 3] == (int32_t)(r2y[r][3] * 1024.0));
            }
        }
    }
    /* The limited-range BT.601/709 rows are the ones the old path uses. */
    uint32_t a[12], b[12];
    SunxiG2dHwCscTable(true, SunxiG2dColorBt601, false, a); SunxiG2dHwCscYuvToRgb(false, b);
    assert(memcmp(a, b, sizeof(a)) == 0);
    SunxiG2dHwCscTable(true, SunxiG2dColorBt709, false, a); SunxiG2dHwCscYuvToRgb(true, b);
    assert(memcmp(a, b, sizeof(a)) == 0);
}

static void TestVideo(MOCK_G2D *m, const SUNXI_G2D_HW_IO *io)
{
    CheckVideoCscTables();

    /* I420 1920x1080 (pitches 2048 / 1024 / 1024), rectangle (2,4) 640x360 -> BGRA 640x360. */
    SUNXI_G2D_VIDEO_DESC v;
    memset(&v, 0, sizeof(v));
    v.Src = (SUNXI_G2D_VIDEO_SURFACE){ { 0x40000000ULL, 0x40300000ULL, 0x140400000ULL }, { 2048u, 1024u, 1024u },
                                       SUNXI_G2D_FMT_I420, 1920u, 1080u, 2u, 4u, 640u, 360u };
    v.Dst = (SUNXI_G2D_VIDEO_SURFACE){ { 0x50000000ULL, 0, 0 }, { 2560u, 0, 0 },
                                       SUNXI_G2D_FMT_BGRA8, 640u, 360u, 0u, 0u, 640u, 360u };
    v.ColorSpace = SunxiG2dColorBt601;
    assert(SunxiG2dHwStartVideo(io, &v));
    CheckCommonMixerStart(m);
    assert(REG(m, SUNXI_G2D_V0_ATTR) == (SUNXI_G2D_LAY_ATTR_EN | (0x2Au << 8) | (0xFFu << 24)));
    assert(REG(m, SUNXI_G2D_V0_LADDR0) == 0x40000000u + 4u * 2048u + 2u);
    assert(REG(m, SUNXI_G2D_V0_LADDR1) == 0x40300000u + 2u * 1024u + 1u);
    assert(REG(m, SUNXI_G2D_V0_LADDR2) == 0x40400000u + 2u * 1024u + 1u);
    assert(REG(m, SUNXI_G2D_V0_HADDR) == (1u << 16));
    assert(REG(m, SUNXI_G2D_V0_PITCH1) == 1024u && REG(m, SUNXI_G2D_V0_PITCH2) == 1024u);
    assert(REG(m, SUNXI_G2D_V0_MEM) == ((359u << 16) | 639u));
    assert((REG(m, SUNXI_G2D_VSU_CTRL) & (SUNXI_G2D_VSU_EN | SUNXI_G2D_VSU_FILTER_YUV | SUNXI_G2D_VSU_COEF_ACCESS)) ==
           (SUNXI_G2D_VSU_EN | SUNXI_G2D_VSU_FILTER_YUV));
    assert(REG(m, SUNXI_G2D_VSU_C_SIZE) == ((179u << 16) | 319u));
    assert(REG(m, SUNXI_G2D_VSU_C_VPHASE) == 0xFFFC0000u && REG(m, SUNXI_G2D_VSU_C_HPHASE) == 0u);
    assert(REG(m, SUNXI_G2D_BLD_CS_CTRL) == (1u << 2));
    assert(REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_YUV);
    assert(REG(m, SUNXI_G2D_BLD_CSC(2, 0)) == 1192u && REG(m, SUNXI_G2D_BLD_CSC(2, 2)) == 1634u);
    assert(REG(m, SUNXI_G2D_V0_HDS0) == 0u && REG(m, SUNXI_G2D_V0_VDS0) == 0u);
    assert(REG(m, SUNXI_G2D_WB_ATTR) == SUNXI_G2D_HWFMT_ARGB8888 && REG(m, SUNXI_G2D_WB_LADDR0) == 0x50000000u);
    assert(REG(m, SUNXI_G2D_WB_LADDR1) == 0u && REG(m, SUNXI_G2D_WB_SIZE) == ((359u << 16) | 639u));

    /* YV12: plane 1 is V, so the hardware's U slot gets plane 2. */
    v.Src.Format = SUNXI_G2D_FMT_YV12;
    assert(SunxiG2dHwStartVideo(io, &v));
    assert(REG(m, SUNXI_G2D_V0_LADDR1) == 0x40400000u + 2u * 1024u + 1u);
    assert(REG(m, SUNXI_G2D_V0_LADDR2) == 0x40300000u + 2u * 1024u + 1u);
    assert(REG(m, SUNXI_G2D_V0_HADDR) == (1u << 8));

    /* Odd x for 4:2:0, a rectangle outside the surface, a missing plane: refused. */
    v.Src.X = 3u; assert(!SunxiG2dHwStartVideo(io, &v)); v.Src.X = 2u;
    v.Src.W = 1920u; assert(!SunxiG2dHwStartVideo(io, &v)); v.Src.W = 640u;
    v.Src.Phys[2] = 0u; assert(!SunxiG2dHwStartVideo(io, &v)); v.Src.Phys[2] = 0x140400000ULL;
    v.ColorSpace = (SUNXI_G2D_COLOR_SPACE)3u; assert(!SunxiG2dHwStartVideo(io, &v));

    /* BGRA 640x360 -> NV12 (BT.709, limited) rectangle (16,8) of a 1280x720 surface: RGB -> YUV in CSC2. */
    memset(&v, 0, sizeof(v));
    v.Src = (SUNXI_G2D_VIDEO_SURFACE){ { 0x50000000ULL, 0, 0 }, { 2560u, 0, 0 },
                                       SUNXI_G2D_FMT_BGRA8, 640u, 360u, 0u, 0u, 640u, 360u };
    v.Dst = (SUNXI_G2D_VIDEO_SURFACE){ { 0x60000000ULL, 0x600E1000ULL, 0 }, { 1280u, 1280u, 0 },
                                       SUNXI_G2D_FMT_NV12, 1280u, 720u, 16u, 8u, 640u, 360u };
    v.ColorSpace = SunxiG2dColorBt709;
    assert(SunxiG2dHwStartVideo(io, &v));
    assert(REG(m, SUNXI_G2D_VSU_CTRL) == 0u);                      /* no scaling, RGB source */
    assert(REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_PREMUL);
    assert(REG(m, SUNXI_G2D_BLD_CS_CTRL) == (1u << 2));
    assert(REG(m, SUNXI_G2D_BLD_CSC(2, 0)) == 187u && REG(m, SUNXI_G2D_BLD_CSC(2, 3)) == 16384u);
    assert(REG(m, SUNXI_G2D_WB_ATTR) == SUNXI_G2D_HWFMT_NV12);
    assert(REG(m, SUNXI_G2D_WB_LADDR0) == 0x60000000u + 8u * 1280u + 16u);
    assert(REG(m, SUNXI_G2D_WB_LADDR1) == 0x600E1000u + 4u * 1280u + 8u * 2u);
    assert(REG(m, SUNXI_G2D_WB_PITCH1) == 1280u && REG(m, SUNXI_G2D_WB_LADDR2) == 0u);

    /* NV12 3840x2160 -> NV12 1920x1080: YUV -> YUV, no CSC; the 3840 input is decimated to 2048 first. */
    memset(&v, 0, sizeof(v));
    v.Src = (SUNXI_G2D_VIDEO_SURFACE){ { 0x40000000ULL, 0x407E9000ULL, 0 }, { 3840u, 3840u, 0 },
                                       SUNXI_G2D_FMT_NV12, 3840u, 2160u, 0u, 0u, 3840u, 2160u };
    v.Dst = (SUNXI_G2D_VIDEO_SURFACE){ { 0x50000000ULL, 0x501FA400ULL, 0 }, { 1920u, 1920u, 0 },
                                       SUNXI_G2D_FMT_NV12, 1920u, 1080u, 0u, 0u, 1920u, 1080u };
    assert(SunxiG2dHwStartVideo(io, &v));
    assert(REG(m, SUNXI_G2D_V0_HDS0) == ((2048u << 16) | 3840u));
    assert(REG(m, SUNXI_G2D_V0_HDS1) == ((2048u << 15) | 1920u));
    assert(REG(m, SUNXI_G2D_V0_VDS0) == 0u);                       /* 2160 -> 1080 is under 4x */
    assert(REG(m, SUNXI_G2D_VSU_Y_SIZE) == ((2159u << 16) | 2047u));
    assert(REG(m, SUNXI_G2D_BLD_CS_CTRL) == 0u && REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_YUV);
    assert(REG(m, SUNXI_G2D_WB_ATTR) == SUNXI_G2D_HWFMT_NV12 && REG(m, SUNXI_G2D_WB_LADDR1) == 0x501FA400u);

    /* A scaled output wider than the scaler writes is refused. */
    v.Dst.Width = 2560u; v.Dst.W = 2560u; v.Dst.Pitch[0] = v.Dst.Pitch[1] = 2560u;
    assert(!SunxiG2dHwStartVideo(io, &v));
}

int main(void)
{
    MOCK_G2D *m = (MOCK_G2D *)calloc(1, sizeof(MOCK_G2D));
    assert(m);
    SUNXI_G2D_HW_IO io = { m, MockRead, MockWrite };

    assert(SunxiG2dHwReadVersion(&io) == 0x01300000u);
    SunxiG2dHwResetAll(&io);
    assert(REG(m, SUNXI_G2D_SCLK_GATE) == 3u && REG(m, SUNXI_G2D_HCLK_GATE) == 3u);
    assert(REG(m, SUNXI_G2D_AHB_RST) == 3u && REG(m, SUNXI_G2D_MCLK_GATE) == 1u);

    /* Fill 64x32 at (4,2) of a 256-byte pitch BGRA image. */
    SUNXI_G2D_FILL_DESC f = { 0x160000000ULL, 64u, 32u, 256u, BLIT_BGRA8, 0x80112233u, 4u, 2u };
    assert(SunxiG2dHwStartFill(&io, &f));
    CheckCommonMixerStart(m);
    {
        const uint64_t dst = 0x160000000ULL + 2u * 256u + 4u * 4u;
        assert(REG(m, SUNXI_G2D_V0_ATTR) == (SUNXI_G2D_LAY_ATTR_EN | SUNXI_G2D_LAY_FILL_EN | (0xFFu << 24)));
        assert(REG(m, SUNXI_G2D_V0_MEM) == ((31u << 16) | 63u));
        assert(REG(m, SUNXI_G2D_V0_WINSIZE) == ((31u << 16) | 63u));
        assert(REG(m, SUNXI_G2D_V0_FILLC) == 0x80112233u);
        assert(REG(m, SUNXI_G2D_BLD_EN_CTRL) == (SUNXI_G2D_BLD_P0_EN | SUNXI_G2D_BLD_P0_FCEN));
        assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x03010301u);
        assert(REG(m, SUNXI_G2D_BLD_OUT_SIZE) == ((31u << 16) | 63u));
        assert(REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_PREMUL);
        assert(REG(m, SUNXI_G2D_BLD_PREMUL) == 1u);
        assert(REG(m, SUNXI_G2D_WB_ATTR) == SUNXI_G2D_HWFMT_ARGB8888);
        assert(REG(m, SUNXI_G2D_WB_PITCH0) == 256u);
        assert(REG(m, SUNXI_G2D_WB_LADDR0) == (uint32_t)dst);
        assert(REG(m, SUNXI_G2D_WB_HADDR0) == 1u);
        assert(REG(m, SUNXI_G2D_UI2_BASE + SUNXI_G2D_UI_ATTR) == 0u);
        assert(REG(m, SUNXI_G2D_VSU_CTRL) == 0u);
    }

    /* Copy a 32x32 RGB565 sub-rectangle. */
    SUNXI_G2D_BLIT_DESC b = { 0x61000000ULL, 0x62000000ULL, 32u, 32u, 256u, 512u, BLIT_RGB565, 8u, 1u, 2u, 3u };
    assert(SunxiG2dHwStartBlit(&io, &b));
    CheckCommonMixerStart(m);
    assert(REG(m, SUNXI_G2D_V0_ATTR) == (SUNXI_G2D_LAY_ATTR_EN | (SUNXI_G2D_HWFMT_RGB565 << 8) | (0xFFu << 24)));
    assert(REG(m, SUNXI_G2D_V0_LADDR0) == 0x61000000u + 1u * 256u + 8u * 2u);
    assert(REG(m, SUNXI_G2D_V0_PITCH0) == 256u);
    assert(REG(m, SUNXI_G2D_V0_HADDR) == 0u);
    assert(REG(m, SUNXI_G2D_WB_ATTR) == SUNXI_G2D_HWFMT_RGB565);
    assert(REG(m, SUNXI_G2D_WB_LADDR0) == 0x62000000u + 3u * 512u + 2u * 2u);
    assert((REG(m, SUNXI_G2D_V0_ATTR) & SUNXI_G2D_LAY_FILL_EN) == 0u);

    /* SRC_OVER blend: background in V0, foreground in UI2. */
    SUNXI_G2D_BLEND_DESC bl = {
        0x61000000ULL, 0x61800000ULL, 0x62000000ULL,
        128u, 64u, 512u, 1024u, 2048u, SUNXI_G2D_FMT_BGRA8,
        SunxiG2dBlendSrcOver, 192u, 2u, 0u
    };
    assert(SunxiG2dHwStartBlend(&io, &bl));
    CheckCommonMixerStart(m);
    assert(REG(m, SUNXI_G2D_V0_LADDR0) == 0x61800000u && REG(m, SUNXI_G2D_V0_PITCH0) == 1024u);
    assert(REG(m, SUNXI_G2D_UI2_BASE + SUNXI_G2D_UI_LADDR) == 0x61000000u);
    assert(REG(m, SUNXI_G2D_UI2_BASE + SUNXI_G2D_UI_PITCH) == 512u);
    assert(REG(m, SUNXI_G2D_UI2_BASE + SUNXI_G2D_UI_ATTR) ==
           (SUNXI_G2D_LAY_ATTR_EN | SUNXI_G2D_LAY_ALPHA_MIXED | (192u << 24)));
    assert(REG(m, SUNXI_G2D_BLD_PREMUL) == 3u);
    assert(REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_PREMUL);
    assert(REG(m, SUNXI_G2D_BLD_EN_CTRL) == (SUNXI_G2D_BLD_P0_EN | SUNXI_G2D_BLD_P0_FCEN | SUNXI_G2D_BLD_P1_EN));
    assert(REG(m, SUNXI_G2D_BLD_MEM_SIZE(1)) == ((63u << 16) | 127u));
    assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x03010301u);
    assert(REG(m, SUNXI_G2D_WB_PITCH0) == 2048u);
    bl.Mode = SunxiG2dBlendDstOver; assert(SunxiG2dHwStartBlend(&io, &bl)); assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x01030103u);
    bl.Mode = SunxiG2dBlendSrcIn;   assert(SunxiG2dHwStartBlend(&io, &bl)); assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x00020002u);
    bl.Mode = SunxiG2dBlendDstIn;   assert(SunxiG2dHwStartBlend(&io, &bl)); assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x02000200u);
    bl.Mode = SunxiG2dBlendSrc;     assert(SunxiG2dHwStartBlend(&io, &bl)); assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x00010001u);
    bl.Mode = SunxiG2dBlendAdd;     assert(SunxiG2dHwStartBlend(&io, &bl)); assert(REG(m, SUNXI_G2D_BLD_CTRL) == 0x01010101u);
    /* The blend left UI2 on; the next copy must switch it off again. */
    assert(SunxiG2dHwStartBlit(&io, &b));
    assert(REG(m, SUNXI_G2D_UI2_BASE + SUNXI_G2D_UI_ATTR) == 0u);
    assert((REG(m, SUNXI_G2D_BLD_EN_CTRL) & SUNXI_G2D_BLD_P1_EN) == 0u);

    /* NV12 1920x1080 -> BGRA 960x540 (scale + BT.709 CSC). */
    SUNXI_G2D_SCALE_CSC_DESC sc = {
        0x163000000ULL, 0x163200000ULL, 0x64000000ULL, 0ULL,
        1920u, 1080u, 960u, 540u,
        1920u, 1920u, 3840u, 0u,
        SUNXI_G2D_FMT_NV12, SUNXI_G2D_FMT_BGRA8, true
    };
    assert(SunxiG2dHwStartScaleCsc(&io, &sc));
    CheckCommonMixerStart(m);
    assert(REG(m, SUNXI_G2D_V0_ATTR) == (SUNXI_G2D_LAY_ATTR_EN | (0x28u << 8) | (0xFFu << 24)));
    assert(REG(m, SUNXI_G2D_V0_PITCH1) == 1920u);
    assert(REG(m, SUNXI_G2D_V0_LADDR1) == 0x63200000u);
    assert(REG(m, SUNXI_G2D_V0_HADDR) == (1u | (1u << 8)));
    assert(REG(m, SUNXI_G2D_VSU_CTRL) == (SUNXI_G2D_VSU_EN | SUNXI_G2D_VSU_FILTER_YUV)); /* COEF_ACCESS cleared after the tables */
    assert(REG(m, SUNXI_G2D_VSU_Y_HSTEP) == ((2u << 19) << 1));
    assert(REG(m, SUNXI_G2D_VSU_Y_VSTEP) == ((2u << 19) << 1));
    assert(REG(m, SUNXI_G2D_VSU_C_HSTEP) == (2u << 19));
    assert(REG(m, SUNXI_G2D_VSU_C_SIZE) == ((539u << 16) | 959u));
    assert(REG(m, SUNXI_G2D_VSU_C_HPHASE) == 0u);          /* co-sited horizontally */
    assert(REG(m, SUNXI_G2D_VSU_C_VPHASE) == 0xFFFC0000u); /* between rows */
    assert(REG(m, SUNXI_G2D_VSU_OUT_SIZE) == ((539u << 16) | 959u));
    for (uint32_t p = 0u; p < 32u; ++p) {
        const uint32_t t = REG(m, SUNXI_G2D_VSU_Y_HCOEF(p));
        const int sum = (int8_t)(t & 0xFF) + (int8_t)((t >> 8) & 0xFF) + (int8_t)((t >> 16) & 0xFF) + (int8_t)(t >> 24);
        assert(sum == 64);
        assert(REG(m, SUNXI_G2D_VSU_Y_VCOEF(p)) == t && REG(m, SUNXI_G2D_VSU_C_HCOEF(p)) == t);
    }
    assert(REG(m, SUNXI_G2D_VSU_Y_HCOEF(0)) == 0x00004000u);
    assert(REG(m, SUNXI_G2D_VSU_Y_HCOEF(31)) == 0x003E0200u);
    assert(REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_YUV);
    assert(REG(m, SUNXI_G2D_BLD_PREMUL) == 0u);
    assert((REG(m, SUNXI_G2D_V0_ATTR) & SUNXI_G2D_LAY_PREMUL) == 0u);
    assert(REG(m, SUNXI_G2D_BLD_FILLC(0)) == SUNXI_G2D_BLD_YUV_BLACK);
    assert(REG(m, SUNXI_G2D_BLD_CS_CTRL) == (1u << 2));
    {
        uint32_t mm[12];
        SunxiG2dHwCscYuvToRgb(true, mm);
        for (uint32_t i = 0u; i < 12u; ++i) assert(REG(m, SUNXI_G2D_BLD_CSC(2u, i)) == mm[i]);
        assert(SUNXI_G2D_BLD_CSC(2u, 0u) == 0x570u && SUNXI_G2D_BLD_CSC(2u, 11u) == 0x59Cu);
    }
    assert(REG(m, SUNXI_G2D_WB_ATTR) == SUNXI_G2D_HWFMT_ARGB8888 && REG(m, SUNXI_G2D_WB_PITCH0) == 3840u);

    /* RGB same-size through ScaleCsc: no VSU, no CSC. */
    SUNXI_G2D_SCALE_CSC_DESC rc = sc;
    rc.SrcFormat = SUNXI_G2D_FMT_BGRA8; rc.SrcWidth = 960u; rc.SrcHeight = 540u; rc.SrcPitch0 = 3840u; rc.SrcPhys1 = 0u;
    assert(SunxiG2dHwStartScaleCsc(&io, &rc));
    assert(REG(m, SUNXI_G2D_VSU_CTRL) == 0u && REG(m, SUNXI_G2D_BLD_CS_CTRL) == 0u);
    assert(REG(m, SUNXI_G2D_BLD_OUT_COLOR) == SUNXI_G2D_BLD_OUT_PREMUL);

    /* Rejected: YUV output, NV12 without a chroma plane, too wide for the VSU, too much reduction. */
    SUNXI_G2D_SCALE_CSC_DESC bad = sc; bad.DstFormat = SUNXI_G2D_FMT_NV12; assert(!SunxiG2dHwStartScaleCsc(&io, &bad));
    bad = sc; bad.SrcPhys1 = 0u; assert(!SunxiG2dHwStartScaleCsc(&io, &bad));
    bad = sc; bad.SrcWidth = 3840u; bad.SrcPitch0 = 3840u; assert(!SunxiG2dHwStartScaleCsc(&io, &bad));
    bad = sc; bad.DstHeight = 200u; assert(!SunxiG2dHwStartScaleCsc(&io, &bad));
    SUNXI_G2D_FILL_DESC fy = f; fy.Format = SUNXI_G2D_FMT_NV12; assert(!SunxiG2dHwStartFill(&io, &fy));
    SUNXI_G2D_FILL_DESC fz = f; fz.Width = 0u; assert(!SunxiG2dHwStartFill(&io, &fz));

    CheckCsc(false);
    CheckCsc(true);

    /* Rotate 90 and the flips. */
    SUNXI_G2D_ROT_DESC r = { 0x61000000ULL, 0x162000000ULL, 64u, 32u, 256u, 128u, BLIT_BGRA8, SunxiG2dRot90 };
    assert(SunxiG2dHwStartRotate(&io, &r));
    assert(REG(m, SUNXI_G2D_ROT_CTL) == (1u | (1u << 4) | SUNXI_G2D_ROT_CTL_START));
    assert(REG(m, SUNXI_G2D_ROT_INT) == SUNXI_G2D_ROT_INT_FINISH_EN);
    assert(REG(m, SUNXI_G2D_ROT_ISIZE) == ((31u << 16) | 63u));
    assert(REG(m, SUNXI_G2D_ROT_OSIZE) == ((63u << 16) | 31u));
    assert(REG(m, SUNXI_G2D_ROT_OHADDR0) == 1u);
    r.Mode = SunxiG2dFlipH; assert(SunxiG2dHwStartRotate(&io, &r));
    assert(REG(m, SUNXI_G2D_ROT_CTL) == (1u | (1u << 7) | SUNXI_G2D_ROT_CTL_START));
    r.Mode = SunxiG2dFlipV; assert(SunxiG2dHwStartRotate(&io, &r));
    assert(REG(m, SUNXI_G2D_ROT_CTL) == (1u | (1u << 6) | SUNXI_G2D_ROT_CTL_START));

    /* Interrupts: both finish flags set -> both acknowledged, enables kept. */
    REG(m, SUNXI_G2D_MIXER_INT) = SUNXI_G2D_MIXER_INT_FINISH | SUNXI_G2D_MIXER_INT_FINISH_EN;
    REG(m, SUNXI_G2D_ROT_INT) = SUNXI_G2D_ROT_INT_FINISH | SUNXI_G2D_ROT_INT_FINISH_EN;
    assert(SunxiG2dHwAckIrq(&io) == 3u);
    REG(m, SUNXI_G2D_MIXER_INT) = SUNXI_G2D_MIXER_INT_FINISH_EN;
    REG(m, SUNXI_G2D_ROT_INT) = 0u;
    assert(SunxiG2dHwAckIrq(&io) == 0u);

    TestVideo(m, &io);

    SunxiG2dHwQuiesce(&io);
    assert(REG(m, SUNXI_G2D_AHB_RST) == 0u && REG(m, SUNXI_G2D_SCLK_GATE) == 0u && REG(m, SUNXI_G2D_MCLK_GATE) == 0u);

    printf("test_g2d_hw PASS (%u register writes)\n", m->writes);
    free(m);
    return 0;
}

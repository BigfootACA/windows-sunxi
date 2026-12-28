/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of vin_hw.c against the A733 TRM V0.91 register map (vin_hw.h names the
 * pages). Offsets and values are literals taken from the TRM, not the header's macros,
 * so a wrong macro fails here. Build:
 *   gcc -std=c11 -Wall -Wextra -I. -fsanitize=address,undefined test_vin_hw.c vin_hw.c
 * VIN_HW_OLD_API compiles only the checks the pre-TRM vin_hw.c can link against (to show
 * that its map fails them).
 */
#include <stdio.h>
#include <string.h>
#include "vin_hw.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define WINDOW 0x1000u
typedef struct {
    uint32_t regs[WINDOW / 4u];
    uint32_t writes;
    uint32_t lastOff;
    uint32_t log[64][2];
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK *m = (MOCK *)ctx;
    if ((off & 3u) != 0u || off >= WINDOW) { ++failures; printf("FAIL bad read 0x%x\n", off); return 0u; }
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK *m = (MOCK *)ctx;
    if ((off & 3u) != 0u || off >= WINDOW) { ++failures; printf("FAIL bad write 0x%x\n", off); return; }
    if (m->writes < 64u) { m->log[m->writes][0] = off; m->log[m->writes][1] = val; }
    m->writes++;
    m->lastOff = off;
    /* W1C status registers: CH0_INT_STA 0x254 (p.1052), TOP_INT_STA 0x104 (p.1041). */
    if (off == 0x254u || off == 0x104u) m->regs[off / 4u] &= ~val;
    else m->regs[off / 4u] = val;
}

static uint32_t R(const MOCK *m, uint32_t off) { return m->regs[off / 4u]; }

static int WroteTo(const MOCK *m, uint32_t off, uint32_t *val)
{
    for (uint32_t i = 0u; i < m->writes && i < 64u; ++i) {
        if (m->log[i][0] == off) { if (val) *val = m->log[i][1]; return 1; }
    }
    return 0;
}

/* TRM literals */
enum {
    T_DMA_TOP = 0x000, T_MUL_CH = 0x004,
    T_CH0_EN = 0x200, T_CH0_CFG = 0x204, T_HSIZE = 0x210, T_VSIZE = 0x214,
    T_F0 = 0x220, T_F0_RESULT = 0x224, T_F1 = 0x228, T_F2 = 0x230,
    T_BUF_LEN = 0x238, T_FLIP = 0x23C, T_CAP_STA = 0x24C, T_INT_EN = 0x250, T_INT_STA = 0x254
};
#define T_TOP_CFG     0x20000020u   /* BUF_LENGTH_CFG_MODE (29) software + FS_FRM_CNT_EN (5) */
#define T_BK_TOP_EN   0x1u
#define T_INT_VS_FD   0x00000082u   /* VS_PD 7, FD_PD 1 */
#define T_INT_ERRORS  0x00FE8044u   /* FIFO_OF 2, LI_OF 6, FRM_LOST 15, BUF_ADDR_UNDER/OVER 17/18, PIXEL/LINE miss/redundant 19-22, LACK_HBLANK 23 */

static void TestNv12Stream(void)
{
    MOCK m;
    memset(&m, 0, sizeof(m));
    SUNXI_VIN_HW_IO io = { &m, MockRead, MockWrite };
    SUNXI_VIN_CFG cfg = { 1280u, 720u, 0u, 0u, 1280u, 1280u, SunxiVinFmtNv12, true, false };

    m.regs[T_CH0_EN / 4u] = 1u;
    m.regs[T_INT_EN / 4u] = 0xFFFFFFFFu;
    CHECK(SunxiVinHwConfigure(&io, &cfg));
    CHECK(R(&m, T_CH0_EN) == 0u);                               /* CAP_EN off */
    CHECK(R(&m, T_INT_EN) == 0u);
    CHECK(R(&m, T_DMA_TOP) == (T_TOP_CFG | T_BK_TOP_EN));       /* before first BUFA */
    CHECK(R(&m, T_CH0_CFG) == ((0x5u << 16) | (2u << 10) | (1u << 12)));   /* field YUV420 UV combined, either field, HFLIP */
    CHECK(R(&m, T_HSIZE) == (1280u << 16));                     /* HOR_LEN [29:16], HOR_START 0 */
    CHECK(R(&m, T_VSIZE) == (720u << 16));
    CHECK(R(&m, T_BUF_LEN) == ((1280u << 16) | 1280u));         /* BUF_LEN_C [31:16], BUF_LEN [15:0] */
    CHECK(R(&m, T_FLIP) == ((720u << 16) | 2560u));             /* VER_LEN, VALID_LEN components */

    memset(m.log, 0, sizeof(m.log)); m.writes = 0u;
#ifndef VIN_HW_OLD_API
    CHECK(SunxiVinHwSetBuffer(&io, 0x60000000ull, 0x600E1000ull));
#else
    SunxiVinHwSetBuffer(&io, 0x60000000ull, 0x600E1000ull);
#endif
    CHECK(R(&m, T_F0) == 0x60000000u >> 2);                     /* word address (BSP >> 2) */
    CHECK(R(&m, T_F1) == 0x600E1000u >> 2);                     /* chroma in FIFO1 buffer A */
    CHECK(!WroteTo(&m, T_F0_RESULT, NULL));                     /* read-only result register */

    memset(m.log, 0, sizeof(m.log)); m.writes = 0u;
    SunxiVinHwStart(&io, true);
    CHECK(R(&m, T_DMA_TOP) == (T_TOP_CFG | T_BK_TOP_EN));
    CHECK(R(&m, T_INT_EN) == (T_INT_VS_FD | T_INT_ERRORS));
    CHECK(R(&m, T_CH0_EN) == 1u);                               /* CAP_EN, register mode */
    CHECK(!WroteTo(&m, T_DMA_TOP, NULL));                       /* no reset after BUFA */
    CHECK(m.lastOff == T_CH0_EN);                               /* capture enabled last */

    m.regs[T_INT_STA / 4u] = T_INT_VS_FD | 0x8u | 0x01000000u;  /* plus reserved bits 3, 24 */
    CHECK(SunxiVinHwAckIrq(&io) == T_INT_VS_FD);
    CHECK(R(&m, T_INT_STA) == (0x8u | 0x01000000u));            /* only defined bits cleared */

    SunxiVinHwStart(&io, false);
    CHECK(R(&m, T_INT_EN) == (T_INT_VS_FD | T_INT_ERRORS | 0x1u));   /* + CD for one frame */

    SunxiVinHwStop(&io);
    CHECK(R(&m, T_CH0_EN) == 0u);
    CHECK(R(&m, T_INT_EN) == 0u);
    CHECK(R(&m, T_DMA_TOP) == T_TOP_CFG);
}

static uint32_t CfgOf(SUNXI_VIN_FORMAT f, uint32_t w, uint32_t sy, uint32_t sc, MOCK *m, int *ok)
{
    SUNXI_VIN_HW_IO io = { m, MockRead, MockWrite };
    SUNXI_VIN_CFG cfg = { w, 16u, 0u, 0u, sy, sc, f, false, false };
    memset(m, 0, sizeof(*m));
    *ok = SunxiVinHwConfigure(&io, &cfg) ? 1 : 0;
    return R(m, T_CH0_CFG);
}

static void TestFormats(void)
{
    MOCK m;
    int ok = 0;
    CHECK(((CfgOf(SunxiVinFmtNv21, 640u, 640u, 640u, &m, &ok) >> 16) & 0xFu) == 0x9u && ok);   /* VU combined */
    CHECK(((CfgOf(SunxiVinFmtRaw10, 640u, 1280u, 0u, &m, &ok) >> 16) & 0xFu) == 0x1u && ok);  /* raw-10 */
    CHECK(R(&m, T_HSIZE) == (640u << 16));
    CHECK(R(&m, T_FLIP) == ((16u << 16) | 640u));               /* raw: one component per pixel */
    CHECK(R(&m, T_BUF_LEN) == ((1280u << 16) | 1280u));         /* single plane: C = Y (BSP) */
    CHECK(((CfgOf(SunxiVinFmtRgb565, 640u, 1280u, 0u, &m, &ok) >> 16) & 0xFu) == 0x8u && ok); /* rgb565 */
    CHECK(((CfgOf(SunxiVinFmtYuyv, 640u, 1280u, 0u, &m, &ok) >> 16) & 0xFu) == 0x0u && ok);   /* raw-8 bytes */
    CHECK(R(&m, T_HSIZE) == (1280u << 16));                     /* 2 components per YUYV pixel */
    (void)CfgOf(SunxiVinFmtRaw10, 640u, 1279u, 0u, &m, &ok);
    CHECK(!ok);                                                 /* RAW10 needs 2 bytes per pixel */
    (void)CfgOf(SunxiVinFmtNv12, 640u, 640u, 639u, &m, &ok);
    CHECK(!ok);                                                 /* CbCr line short */
    (void)CfgOf(SunxiVinFmtNv12, 640u, 0x10000u, 640u, &m, &ok);
    CHECK(!ok);                                                 /* BUF_LEN is 16 bits */
    (void)CfgOf(SunxiVinFmtNv12, 8192u, 8192u, 8192u, &m, &ok);
    CHECK(!ok);
    (void)CfgOf((SUNXI_VIN_FORMAT)5, 640u, 1280u, 0u, &m, &ok);
    CHECK(!ok && m.writes == 0u);                               /* unknown format: nothing written */
    {
        SUNXI_VIN_HW_IO io = { &m, MockRead, MockWrite };
        SUNXI_VIN_CFG c = { 64u, 16u, 8192u, 0u, 128u, 0u, SunxiVinFmtYuyv, false, false };
        memset(&m, 0, sizeof(m));
        CHECK(!SunxiVinHwConfigure(&io, &c) && m.writes == 0u);  /* HOR_START 16384 > 14 bits */
        c.RoiX = 4u; c.RoiY = 2u;
        CHECK(SunxiVinHwConfigure(&io, &c));
        CHECK(R(&m, T_HSIZE) == ((128u << 16) | 8u) && R(&m, T_VSIZE) == ((16u << 16) | 2u));
        c.VFlip = true;
        CHECK(SunxiVinHwConfigure(&io, &c) && (R(&m, T_CH0_CFG) & (1u << 13)) != 0u);
    }
}

#ifndef VIN_HW_OLD_API
static void TestNewApi(void)
{
    MOCK m, top;
    memset(&m, 0, sizeof(m));
    memset(&top, 0, sizeof(top));
    SUNXI_VIN_HW_IO io = { &m, MockRead, MockWrite };
    SUNXI_VIN_HW_IO tio = { &top, MockRead, MockWrite };
    bool ok = true;

    CHECK(SunxiVinEncodeFormatCfg((SUNXI_VIN_FORMAT)9, false, false, &ok) == 0u && !ok);
    CHECK(!SunxiVinHwSetBuffer(&io, 0x60000002ull, 0u) && m.writes == 0u);     /* unaligned */
    CHECK(!SunxiVinHwSetBuffer(&io, 0x60000000ull, 0x400000000ull) && m.writes == 0u);   /* >= 2^34 */
    SUNXI_VIN_CFG cfg = { 640u, 480u, 0u, 0u, 1280u, 0u, SunxiVinFmtRaw10, false, false };
    CHECK(SunxiVinHwConfigure(&io, &cfg));
    CHECK(SunxiVinHwSetBuffer(&io, 0x3FFFFFFFCull, 0u) && R(&m, T_F0) == 0xFFFFFFFFu && R(&m, T_F1) == 0u);

    SunxiVinHwStart(&io, true);
    SunxiVinHwStopCapture(&io);
    CHECK(R(&m, T_CH0_EN) == 0u && R(&m, T_DMA_TOP) == (T_TOP_CFG | T_BK_TOP_EN));   /* module stays on */
    m.regs[T_CAP_STA / 4u] = 1u;
    CHECK(SunxiVinHwCaptureBusy(&io));
    m.regs[T_CAP_STA / 4u] = 4u;                                /* FIELD_STA only */
    CHECK(!SunxiVinHwCaptureBusy(&io));

    /* CSIC_TOP: parser1 CH0 -> ISP1 (pass-through) CH0 -> DMA0 (p.900 0x40, p.915 0xA0). */
    CHECK(SunxiVinTopRoute(&tio, 0u, 1u, 0u, 1u, 0u));
    CHECK(R(&top, 0x040u) == 0x4u && R(&top, 0x0A0u) == 0x4u && top.writes == 2u);
    CHECK(SunxiVinTopRoute(&tio, 5u, 2u, 3u, 2u, 1u));
    CHECK(R(&top, 0x05Cu) == 0x9u && R(&top, 0x0B4u) == 0xBu);  /* ISP2 INPUT3 = parser2 CH1; DMA5 = ISP2 CH3 */
    top.writes = 0u;
    CHECK(!SunxiVinTopRoute(&tio, 0u, 0u, 0u, 1u, 0u));         /* never the real ISP0 */
    CHECK(!SunxiVinTopRoute(&tio, 6u, 1u, 0u, 1u, 0u));
    CHECK(!SunxiVinTopRoute(&tio, 0u, 1u, 4u, 1u, 0u));
    CHECK(top.writes == 0u);

    uint32_t dma = 99u;
    CHECK(SunxiVinDmaIndexFromPhys(0x05830000ull, &dma) && dma == 0u);
    CHECK(SunxiVinDmaIndexFromPhys(0x05835000ull, &dma) && dma == 5u);
    CHECK(!SunxiVinDmaIndexFromPhys(0x05836000ull, &dma));
    CHECK(!SunxiVinDmaIndexFromPhys(0x05830800ull, &dma));
    CHECK(!SunxiVinDmaIndexFromPhys(0x05800800ull, &dma));

    SUNXI_VIN_FORMAT_INFO fi;
    CHECK(SunxiVinFormatInfo(SunxiVinFmtNv12, &fi) && fi.TwoPlanes && fi.OutputFmt == 5u);
    CHECK(SunxiVinFormatInfo(SunxiVinFmtRaw10, &fi) && !fi.TwoPlanes && fi.BytesPerPixelY == 2u);
    CHECK(!SunxiVinFormatInfo((SUNXI_VIN_FORMAT)5, &fi));

    /* The header's macros agree with the TRM literals used above. */
    CHECK(CSIC_DMA_CH0_EN_REG == 0x200u && CSIC_DMA_CH0_F1_BUFA_REG == 0x228u &&
          CSIC_DMA_CH0_F0_BUFA_RESULT_REG == 0x224u && CSIC_DMA_CH0_BUF_LEN_REG == 0x238u &&
          CSIC_DMA_CH0_FLIP_SIZE_REG == 0x23Cu && CSIC_DMA_CH0_CAP_STA_REG == 0x24Cu &&
          CSIC_DMA_CH0_INT_EN_REG == 0x250u && CSIC_DMA_CH0_INT_STA_REG == 0x254u &&
          CSIC_DMA_CH0_LINE_CNT_REG == 0x258u && CSIC_DMA_TOP_INT_STA_REG == 0x104u &&
          CSIC_TOP_DMA0_INPUT_SEL_REG == 0x0A0u && CSIC_DMA0_PHYS == 0x05830000u && CSIC_TOP_PHYS == 0x05800800u);
}
#endif

#ifndef VIN_HW_OLD_API
static void TestIsp600(void)
{
    SUNXI_VIN_ISP600_ADDRS a;
    CHECK(VIN_ISP600_WORKSPACE_BYTES == 0x20300u);
    CHECK(SunxiVinIsp600Addresses(0x40000000u, 0x20300, &a));
    CHECK(a.SaveWords == 0x10000000u && a.SharedWords == 0x10001a80u);
    CHECK(a.LoadWords[0] == 0x10004540u && a.LoadWords[1] == 0x10006300u);
    CHECK(SunxiVinIsp600Addresses(0xfffdfd00u, 0x20300u, &a));
    CHECK(a.LoadWords[1] == (0xffff8900u >> 2));
    const SUNXI_VIN_ISP600_ADDRS before = a;
    CHECK(!SunxiVinIsp600Addresses(0xfffdfd04u, 0x20300u, &a));
    CHECK(!SunxiVinIsp600Addresses(0xfffffffffffffffcull, 0x20300u, &a));
    CHECK(!SunxiVinIsp600Addresses(0x1000, 0x202ff, &a));
    CHECK(!SunxiVinIsp600Addresses(0x1002, 0x20300, &a));
    CHECK(!SunxiVinIsp600Addresses(0, 0x20300, &a));
    CHECK(!SunxiVinIsp600Addresses(0x1000, 0x20300, NULL));
    CHECK(memcmp(&before, &a, sizeof(a)) == 0);

    static uint32_t image[0x7700u / 4], expected[0x7700u / 4];
    memset(image, 0xff, sizeof(image));
    memcpy(expected, image, sizeof(image));
    expected[0x120/4] = 0xc000c000u | (2464u << 16) | 3280u;
    expected[0x124/4] = 0xc000c000u | (1080u << 16) | 1920u;
    expected[0x128/4] = 0xe000e000u | (692u << 16) | 680u;
    CHECK(SunxiVinIsp600Crop(image, sizeof(image), 3280, 2464, 680, 692, 1920, 1080));
    CHECK(memcmp(image, expected, sizeof(image)) == 0);
    CHECK(!SunxiVinIsp600Crop(NULL, 0x7700, 8, 8, 0, 0, 8, 8));
    CHECK(!SunxiVinIsp600Crop(image, 0x76ff, 8, 8, 0, 0, 8, 8));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 8, 8, 1, 0, 4, 4));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 8, 8, 0, 0, 4, 3));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 8, 8, 0, 2, 4, 8));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 8, 8, 0, 0, 0, 8));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 8, 8, 2, 0, 0xfffffffeu, 8));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 16384, 8, 0, 0, 8, 8));
    CHECK(!SunxiVinIsp600Crop(image, 0x7700, 16382, 8, 8192, 0, 8, 8));
    CHECK(memcmp(image, expected, sizeof(image)) == 0);
    CHECK(SunxiVinIsp600Crop(image, 0x7700, 16382, 8, 8190, 0, 8192, 8));
}
#endif

int main(void)
{
    TestNv12Stream();
    TestFormats();
#ifndef VIN_HW_OLD_API
    TestNewApi();
    TestIsp600();
#endif
    if (failures) {
        printf("test_vin_hw FAIL (%d)\n", failures);
        return 1;
    }
    printf("test_vin_hw PASS\n");
    return 0;
}

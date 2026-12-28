/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host unit test for ISP600 (isp_hw.c), VIPP200 (vipp_hw.c), CSIC_TOP ISP0
 * routing (vin_hw.c), and CSIC F2S0/S2F0 bridge enable (mipi_csi_hw.c).
 */
#include <stdio.h>
#include <string.h>
#include "isp_hw.h"
#include "vipp_hw.h"
#include "mipi_csi_hw.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define MOCK_WINDOW 0x400u
typedef struct {
    uint32_t regs[MOCK_WINDOW / 4u];
    uint32_t writes;
    uint32_t log[64][2];
    uint32_t verOnRead;
    uint32_t verOffRead;
    uint32_t w1cMaskOff;
} MOCK_DEV;

static uint32_t MockRd(void *ctx, uint32_t off)
{
    MOCK_DEV *m = (MOCK_DEV *)ctx;
    if ((off & 3u) != 0u || off >= MOCK_WINDOW) {
        ++failures;
        printf("FAIL bad read 0x%x\n", off);
        return 0u;
    }
    return m->regs[off / 4u];
}

static void MockWr(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_DEV *m = (MOCK_DEV *)ctx;
    if ((off & 3u) != 0u || off >= MOCK_WINDOW) {
        ++failures;
        printf("FAIL bad write 0x%x\n", off);
        return;
    }
    if (m->writes < 64u) {
        m->log[m->writes][0] = off;
        m->log[m->writes][1] = val;
    }
    m->writes++;
    if (m->w1cMaskOff != 0u && off == m->w1cMaskOff) {
        m->regs[off / 4u] &= ~val;
    } else {
        m->regs[off / 4u] = val;
    }
}

static uint32_t R(const MOCK_DEV *m, uint32_t off) { return m->regs[off / 4u]; }

static void TestIsp600LoadBuf(void)
{
    static uint32_t loadBuf[VIN_ISP600_IMAGE_BYTES / 4u];
    static uint32_t saveLoadBuf[VIN_ISP600_SHARED_BYTES / 4u];

    CHECK(SunxiIspDefaultTableCount() == 1024u);
    CHECK(SunxiIspDefaultTableWord(0x100u / 4u) == 0x000c00c7u);
    CHECK(SunxiIspDefaultTableWord(0x120u / 4u) == 0x04380780u);
    CHECK(SunxiIspDefaultTableWord(0x134u / 4u) == 0x00000080u);
    CHECK(SunxiIspDefaultTableWord(0x160u / 4u) == 0x1e0c1e1eu); /* sun60iw2 signature */
    CHECK(SunxiIspDefaultTableWord(0x198u / 4u) == 0x000c00c0u);

    /* Fill with non-zero sentinel to verify LUT area zeroing. */
    memset(loadBuf, 0xA5, sizeof(loadBuf));
    SUNXI_ISP_CFG cfg;
    SunxiIspDefaultCfg(&cfg, 1920u, 1080u);
    CHECK(SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));

    /* Verify key register fields in the load image. */
    CHECK((loadBuf[0x100u / 4u] & 0x7u) == 4u);          /* ISP_BGGR */
    CHECK((loadBuf[0x100u / 4u] & ~0x7u) == 0x000c00c0u);/* upper bits preserved */
    CHECK(loadBuf[0x104u / 4u] == 0x00000053u);          /* last_blank=5, speed=3 */
    CHECK(loadBuf[0x120u / 4u] == ((1080u << 16) | 1920u));
    CHECK(loadBuf[0x124u / 4u] == ((1080u << 16) | 1920u));
    CHECK(loadBuf[0x128u / 4u] == 0u);
    CHECK(loadBuf[0x130u / 4u] == 0u);
    CHECK(loadBuf[0x134u / 4u] == 0x00000080u);          /* ONLY WB_EN enabled */
    CHECK(loadBuf[0x198u / 4u] == 0x000c00a1u);          /* blc_en=1, input_bit=10, output_bit=12 */
    CHECK((loadBuf[0x320u / 4u] & 1u) == 0u);            /* d3d_rec_en cleared */

    cfg.ExpandBlcEn = false;
    CHECK(SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    CHECK(loadBuf[0x198u / 4u] == 0x000c00a0u);          /* blc_en=0 */

    /* Verify DRAM LUTs 0x1000..0x76FF are completely zeroed. */
    int nonZeroLut = 0;
    for (uint32_t i = 0x1000u / 4u; i < VIN_ISP600_IMAGE_BYTES / 4u; ++i) {
        if (loadBuf[i] != 0u) ++nonZeroLut;
    }
    CHECK(nonZeroLut == 0);

    /* On ISP602 a start at 0x5000 crushes the first four RAW codes. */
    cfg.ExpandBlcEn = true;
    cfg.ModuleBypass1 |= ISP600_MOD1_GAMMA_EN;
    CHECK(SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    CHECK(ISP600_LOAD_GAMMA_OFFSET == 0x4ff0u);
    const uint32_t *gamma = loadBuf + ISP600_LOAD_GAMMA_OFFSET / 4u;
    CHECK(gamma[-1] == 0u && gamma[0] == 0u && gamma[1] > 0u && gamma[1028] == 0u);
    CHECK(gamma[959] == 0x3fffffffu && gamma[1027] == 0x3fffffffu);
    for (uint32_t i = 1u; i < 1028u; ++i) {
        const uint32_t v = gamma[i] & 1023u;
        CHECK(gamma[i] == (v | (v << 10u) | (v << 20u)));
        CHECK(gamma[i] >= gamma[i - 1u]);
    }
    CHECK((loadBuf[0x134u / 4u] & ISP600_MOD1_GAMMA_EN) != 0u);
    cfg.ModuleBypass1 |= ISP600_MOD1_DRC_EN;
    CHECK(!SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));

    /* Verify 4K geometry + RGGB + WB gain update. */
    SunxiIspDefaultCfg(&cfg, 3840u, 2160u);
    cfg.BayerFmt = SunxiIspFmtRggb;
    CHECK(SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    CHECK((loadBuf[0x100u / 4u] & 0x7u) == 5u);
    CHECK(loadBuf[0x120u / 4u] == ((2160u << 16) | 3840u));
    CHECK(SunxiIspSetWbGains(loadBuf, sizeof(loadBuf), 360u, 256u, 256u, 410u));
    CHECK(loadBuf[0x3A0u / 4u] == ((256u << 16) | 360u));
    CHECK(loadBuf[0x3A4u / 4u] == ((410u << 16) | 256u));

    /* Verify save_load buffer (+0x030 RANDOM_SEED.input_fmt[30:28]). */
    memset(saveLoadBuf, 0x5A, sizeof(saveLoadBuf));
    CHECK(SunxiIspBuildSaveLoadBuf(saveLoadBuf, sizeof(saveLoadBuf), SunxiIspFmtBggr));
    CHECK(saveLoadBuf[0x030u / 4u] == (4u << 28));
    CHECK(saveLoadBuf[0] == 0u && saveLoadBuf[(VIN_ISP600_SHARED_BYTES / 4u) - 1u] == 0u);

    /* Reject bad parameters without mutating valid buffer. */
    const uint32_t savedSize = loadBuf[0x120u / 4u];
    cfg.InputWidth = 100u; /* below min 192 */
    CHECK(!SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    cfg.InputWidth = 1920u; cfg.InputBits = 11u;
    CHECK(!SunxiIspBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    CHECK(loadBuf[0x120u / 4u] == savedSize);
    CHECK(!SunxiIspBuildSaveLoadBuf(saveLoadBuf, 0x100u, SunxiIspFmtBggr));
    CHECK(!SunxiIspBuildSaveLoadBuf(saveLoadBuf, sizeof(saveLoadBuf), (SUNXI_ISP_BAYER_FMT)3u));
}

static void TestWhiteBalanceLoad(void)
{
    static uint32_t workspace[VIN_ISP600_WORKSPACE_BYTES / 4u];
    SUNXI_ISP_WB_STATE state = {0};
    uint32_t *p0 = workspace + (VIN_ISP600_LOAD0_OFFSET + ISP600_LOAD_WB_GAIN0) / 4u;
    uint32_t *p1 = workspace + (VIN_ISP600_LOAD1_OFFSET + ISP600_LOAD_WB_GAIN0) / 4u;
    memset(workspace, 0xaa, sizeof(workspace));
    CHECK(!SunxiIspStageWb(&state, workspace, sizeof(workspace) - 1u, 360u, 256u, 410u));
    CHECK(!state.Pending && !state.LoadIndex);
    CHECK(SunxiIspStageWb(&state, workspace, sizeof(workspace), 360u, 256u, 410u) == p1);
    CHECK(state.Pending && !state.LoadIndex);
    CHECK(p1[0] == 0x01000168u && p1[1] == 0x019a0100u);
    CHECK(p0[0] == 0xaaaaaaaau && p0[1] == 0xaaaaaaaau);
    CHECK(!SunxiIspStageWb(&state, workspace, sizeof(workspace), 360u, 256u, 410u));
    CHECK(SunxiIspStageWb(&state, workspace, sizeof(workspace), 240u, 256u, 640u) == p1);
    CHECK(p1[0] == 0x010000f0u && p1[1] == 0x02800100u);
    CHECK(SunxiIspAdvanceLoad(&state) == 1u && !state.Pending && state.SettleLoads == 2u);
    CHECK(SunxiIspAdvanceLoad(&state) == 1u && state.SettleLoads == 1u);
    CHECK(SunxiIspAdvanceLoad(&state) == 1u && state.SettleLoads == 0u);
    CHECK(SunxiIspStageWb(&state, workspace, sizeof(workspace), 420u, 256u, 330u) == p0);
    CHECK(p1[0] == 0x010000f0u && p1[1] == 0x02800100u);
    CHECK(SunxiIspAdvanceLoad(&state) == 0u && state.SettleLoads == 2u);
    CHECK(p0[0] == 0x010001a4u && p0[1] == 0x014a0100u);
    CHECK(p0[-1] == 0xaaaaaaaau && p0[2] == 0xaaaaaaaau);
    CHECK(p1[-1] == 0xaaaaaaaau && p1[2] == 0xaaaaaaaau);
}

static void TestIsp600Mmio(void)
{
    MOCK_DEV m;
    memset(&m, 0, sizeof(m));
    m.w1cMaskOff = ISP600_AHB0_INT_STATUS_REG;
    SUNXI_VIN_HW_IO io = { &m, MockRd, MockWr };

    m.regs[ISP600_VER_CFG_REG / 4u] = (0x600u << 12) | 0x002u;
    m.regs[ISP600_MAX_WIDTH_REG / 4u] = 0x42243328u;
    m.regs[ISP600_MODULE_FET_REG / 4u] = 0x00000115u;

    SUNXI_ISP_VERSION ver;
    CHECK(SunxiIspReadVersion(&io, &ver));
    CHECK(ver.BigVer == 0x600u && ver.SmallVer == 2u);
    CHECK(ver.MaxWidth == 3328u && ver.MaxHeight == 4224u && ver.Features == 0x115u);
    CHECK(SunxiIspFitsOnline(&ver, 1920u, 1080u));
    CHECK(SunxiIspFitsOnline(&ver, 3328u, 4224u));
    CHECK(!SunxiIspFitsOnline(&ver, 3330u, 2160u));
    CHECK(!SunxiIspFitsOnline(&ver, 3840u, 2160u));
    CHECK(!SunxiIspFitsOnline(&ver, 1920u, 4226u));
    CHECK(!SunxiIspFitsOnline(&ver, 1920u, 1079u));
    CHECK((R(&m, ISP600_TOP_CFG0_REG) & ISP600_TOP_VER_RD_EN) == 0u); /* cleared back to 0 */
    CHECK(m.writes == 2u && (m.log[0][1] & ISP600_TOP_VER_RD_EN) != 0u);

    m.regs[ISP600_MAX_WIDTH_REG / 4u] = 0x42244224u;
    CHECK(SunxiIspReadVersion(&io, &ver) && SunxiIspFitsOnline(&ver, 3840u, 2160u));
    m.regs[ISP600_MAX_WIDTH_REG / 4u] = 0x42243a28u;
    CHECK(SunxiIspReadVersion(&io, &ver) && !SunxiIspFitsOnline(&ver, 1920u, 1080u));
    m.regs[ISP600_MAX_WIDTH_REG / 4u] = 0u;
    CHECK(SunxiIspReadVersion(&io, &ver) && !SunxiIspFitsOnline(&ver, 1920u, 1080u));

    SUNXI_VIN_ISP600_ADDRS addrs;
    CHECK(SunxiVinIsp600Addresses(0x50000000ull, VIN_ISP600_WORKSPACE_BYTES, &addrs));
    m.writes = 0u;
    CHECK(SunxiIspStart(&io, &addrs, 0u));
    CHECK(R(&m, ISP600_AHB0_SAVE_ADDR_REG) == addrs.SaveWords);
    CHECK(R(&m, ISP600_AHB0_SAVE_LOAD_ADDR_REG) == addrs.SharedWords);
    CHECK(R(&m, ISP600_AHB0_LOAD_ADDR_REG) == addrs.LoadWords[0]);
    CHECK(R(&m, ISP600_TOP_CFG0_REG) == (ISP600_TOP_ISP_ENABLE | ISP600_TOP_CAP_EN)); /* ONLINE */
    CHECK(R(&m, ISP600_AHB0_INT_BYPASS_REG) == ISP600_INT_ENABLE_DEFAULT);
    CHECK(R(&m, ISP600_AHB0_CFG0_REG) == (ISP600_AHB_PARA_READY | ISP600_AHB_CAP_EN));

    /* Acknowledge IRQ & re-arm ping-pong load buffer 1. */
    m.regs[ISP600_AHB0_INT_STATUS_REG / 4u] = ISP600_INT_PARA_LOAD | ISP600_INT_CFG_ERROR;
    m.regs[ISP600_AHB0_INTER_STATUS0_REG / 4u] = (1u << 30); /* WIDTH_ERROR */
    uint32_t i0 = 0u, i1 = 0u, i2 = 0u;
    const uint32_t sta = SunxiIspAckIrq(&io, &i0, &i1, &i2);
    CHECK(sta == (ISP600_INT_PARA_LOAD | ISP600_INT_CFG_ERROR));
    CHECK(i0 == (1u << 30));
    CHECK(R(&m, ISP600_AHB0_INT_STATUS_REG) == 0u);

    SunxiIspRearmParaLoad(&io, addrs.LoadWords[1], 0u);
    CHECK(R(&m, ISP600_AHB0_LOAD_ADDR_REG) == addrs.LoadWords[1]);
    CHECK((R(&m, ISP600_AHB0_CFG0_REG) & (ISP600_AHB_PARA_READY | ISP600_AHB_CAP_EN)) ==
          (ISP600_AHB_PARA_READY | ISP600_AHB_CAP_EN));

    SunxiIspStop(&io);
    CHECK(R(&m, ISP600_AHB0_CFG0_REG) == 0u);
    CHECK(R(&m, ISP600_AHB0_INT_BYPASS_REG) == 0u);
    CHECK(R(&m, ISP600_TOP_CFG0_REG) == 0u);
}

static void TestVipp200(void)
{
    uint32_t loadBuf[VIPP200_LOAD_BUF_BYTES / 4u];
    SUNXI_VIPP_CFG cfg;

    /* 1:1 1080p YUV422 -> YUV420 (NV12) */
    SunxiVippDefaultCfg(&cfg, 1920u, 1080u, 1920u, 1080u);
    memset(loadBuf, 0xCC, sizeof(loadBuf));
    CHECK(SunxiVippBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    CHECK(loadBuf[0] == 0u);
    CHECK(loadBuf[0x200u / 4u] == VIPP200_MOD_SC_EN);
    const uint32_t wShift11 = SunxiVippCalcWeightShift(256u, 256u);
    CHECK(wShift11 == 1u);
    CHECK(loadBuf[0x204u / 4u] == (256u | (256u << 14) | (wShift11 << 27)));
    CHECK(loadBuf[0x208u / 4u] == ((1080u << 16) | 1920u));
    CHECK(loadBuf[0x220u / 4u] == 0x00000040u); /* in=YUV422(bit6), out=YUV420, sc_out=YUV420 */
    CHECK(loadBuf[0x230u / 4u] == 0u);
    CHECK(loadBuf[0x234u / 4u] == ((1080u << 16) | 1920u));

    /* Hardware 1080p -> 720p downscale */
    SunxiVippDefaultCfg(&cfg, 1920u, 1080u, 1280u, 720u);
    CHECK(SunxiVippBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    CHECK((loadBuf[0x204u / 4u] & 0x1FFFu) == 384u);
    CHECK(((loadBuf[0x204u / 4u] >> 14) & 0x1FFFu) == 384u);
    CHECK(loadBuf[0x208u / 4u] == ((720u << 16) | 1280u));

    /* Reject upscaling or odd sizes */
    SunxiVippDefaultCfg(&cfg, 1920u, 1080u, 3840u, 2160u);
    CHECK(!SunxiVippBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));
    SunxiVippDefaultCfg(&cfg, 1920u, 1080u, 1919u, 1080u);
    CHECK(!SunxiVippBuildLoadBuf(loadBuf, sizeof(loadBuf), &cfg));

    /* VIPP0 MMIO sequence */
    MOCK_DEV m;
    memset(&m, 0, sizeof(m));
    m.w1cMaskOff = VIPP200_INT_STATUS_REG;
    SUNXI_VIN_HW_IO io = { &m, MockRd, MockWr };

    m.regs[VIPP200_VER_REG / 4u] = (0x200u << 12) | 0x001u;
    m.regs[VIPP200_FEATURE_REG / 4u] = 0x6u;
    uint32_t big = 0u, small = 0u, feat = 0u;
    CHECK(SunxiVippReadVersion(&io, &big, &small, &feat));
    CHECK(big == 0x200u && small == 1u && feat == 0x6u);
    CHECK((R(&m, VIPP200_TOP_EN_REG) & VIPP200_TOP_VER_EN) == 0u);

    CHECK(!SunxiVippStart(&io, 0u));
    CHECK(!SunxiVippStart(&io, 0x1002ull));
    CHECK(SunxiVippStart(&io, 0x60001000ull));
    CHECK(R(&m, VIPP200_CH0_REG_LOAD_ADDR_REG) == (0x60001000u >> 2));
    CHECK(R(&m, VIPP200_TOP_EN_REG) == (VIPP200_TOP_CLK_GATING_EN | VIPP200_TOP_CAP_EN));
    CHECK(R(&m, VIPP200_CH0_CTRL_REG) == (VIPP200_CH_PARA_READY | VIPP200_CH_CAP_EN));

    SunxiVippStop(&io);
    CHECK(R(&m, VIPP200_CH0_CTRL_REG) == 0u);
    CHECK(R(&m, VIPP200_TOP_EN_REG) == 0u);
    CHECK(R(&m, VIPP200_INT_BYPASS_REG) == 0u);
}

static void TestCsicIsp0RouteAndBridge(void)
{
    MOCK_DEV top, ccu;
    memset(&top, 0, sizeof(top));
    memset(&ccu, 0, sizeof(ccu));
    SUNXI_VIN_HW_IO topIo = { &top, MockRd, MockWr };
    SUNXI_VIN_HW_IO ccuIo = { &ccu, MockRd, MockWr };

    /* Route CSI1 CH0 -> ISP0 CH0 -> VIPP0/DMA0 */
    CHECK(SunxiVinTopRouteIsp0(&topIo, 0u, 0u, 1u, 0u));
    CHECK(R(&top, 0x030u) == 4u); /* ISP0_INPUT0_SEL = 4*1 + 0 */
    CHECK(R(&top, 0x0A0u) == 0u); /* VIPP0/DMA0_INPUT_SEL = 0 (ISP0 CH0) */

    /* F2S0/S2F0 bridge enable & disable */
    SunxiVinCsicIspBridgeEnable(&ccuIo, &topIo, true);
    CHECK((R(&ccu, 0x008u) & ((1u << 12) | (1u << 16))) == ((1u << 12) | (1u << 16)));
    CHECK((R(&top, 0x000u) & ((1u << 12) | (1u << 16))) == ((1u << 12) | (1u << 16)));
    SunxiVinCsicIspBridgeEnable(&ccuIo, &topIo, false);
    CHECK((R(&ccu, 0x008u) & ((1u << 12) | (1u << 16))) == 0u);
    CHECK((R(&top, 0x000u) & ((1u << 12) | (1u << 16))) == 0u);
}

int main(void)
{
    TestIsp600LoadBuf();
    TestIsp600Mmio();
    TestWhiteBalanceLoad();
    TestVipp200();
    TestCsicIsp0RouteAndBridge();
    if (failures) {
        printf("test_isp_hw FAIL (%d)\n", failures);
        return 1;
    }
    printf("test_isp_hw PASS\n");
    return 0;
}

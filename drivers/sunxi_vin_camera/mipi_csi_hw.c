/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "mipi_csi_hw.h"

/* ---- CSIC CCU registers (0x05800000) ---- */
#define CSIC_CCU_MODE_REG               0x000u
#define CSIC_CCU_PARSER_CLK_EN_REG      0x004u
#define CSIC_CCU_ISP_CLK_EN_REG         0x008u
#define CSIC_CCU_POST0_CLK_EN_REG       0x00Cu
#define CSIC_CCU_POST1_CLK_EN_REG       0x010u

/* ---- CSIC TOP extra registers (0x05800800) ---- */
#define CSIC_TOP_MBUS_REQ_MAX_REG       0x0F0u

/* ---- MIPI Combo PHY TOP (0x05810000) ---- */
#define CMB_PHY_TOP_REG                 0x000u
#define CMB_TRESCAL_REG                 0x004u

/* ---- MIPI Combo PHY A/B/C (0x05810100 + 0x100 * sel) ---- */
#define CMB_PHY_CTL_REG                 0x000u
#define CMB_PHY_OFSCAL0_REG             0x008u
#define CMB_PHY_OFSCAL1_REG             0x00Cu
#define CMB_PHY_DESKEW1_REG             0x018u
#define CMB_PHY_TERM_CTL_REG            0x020u
#define CMB_PHY_HS_CTL_REG              0x024u
#define CMB_PHY_S2P_CTL_REG             0x028u
#define CMB_PHY_MIPIRX_CTL_REG          0x02Cu
#define CMB_PHY_FREQ_CNT_REG            0x034u
#define CMB_PHY_DBG_REG0                0x0F0u

/* ---- MIPI Combo PORT (0x05811000 + 0x400 * sel) ---- */
#define CMB_PORT_CTL_REG                0x000u
#define CMB_PORT_LANE_MAP_REG0          0x004u
#define CMB_PORT_LANE_MAP_REG1          0x008u
#define CMB_PORT_WDR_MODE_REG           0x00Cu
#define CMB_PORT_MIPI_CFG_REG           0x100u
#define CMB_PORT_MIPI_DI_REG            0x108u
#define CMB_PORT_MIPI_DI_TRIG_REG       0x110u
#define CMB_PORT_MIPI_CH0_INT_PD_REG    0x118u
#define CMB_PORT_MIPI_CH0_PH_REG        0x11Cu

/* ---- CSI Parser (0x05820000 + 0x1000 * sel) ---- */
#define PRS_EN_REG                      0x000u
#define PRS_MCSIC_IF_CFG_REG            0x008u
#define PRS_CAP_REG                     0x00Cu
#define PRS_SIGNAL_STA_REG              0x010u
#define PRS_CH0_INFMT_REG               0x024u
#define PRS_CH0_OUTPUT_HSIZE_REG        0x028u
#define PRS_CH0_OUTPUT_VSIZE_REG        0x02Cu
#define PRS_CH0_INPUT_PARA1_REG         0x034u
#define PRS_CH0_INPUT_PARA3_REG         0x03Cu

static uint32_t Rd(const SUNXI_VIN_HW_IO *io, uint32_t off)
{
    if (!io || !io->Read32) return 0u;
    return io->Read32(io->Context, off);
}

static void Wr(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t val)
{
    if (!io || !io->Write32) return;
    io->Write32(io->Context, off, val);
}

static void ClrSet(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t mask, uint32_t val)
{
    uint32_t cur = Rd(io, off);
    Wr(io, off, (cur & ~mask) | (val & mask));
}

void SunxiVinCsicEnable(
    const SUNXI_VIN_HW_IO *ccu,
    const SUNXI_VIN_HW_IO *top,
    uint32_t mipiId,
    uint32_t csiId,
    uint32_t dmaIndex)
{
    if (ccu && ccu->Write32) {
        /* Disable internal auto-gating; enable MCSI + POST clock mode (BSP vin_ccu_clk_gating_en). */
        ClrSet(ccu, CSIC_CCU_MODE_REG, (1u << 31) | 0x3u, (1u << 31) | 0x3u);
        /* Combo0 clock (bit 8 for mipi0/1, bit 9 for mipi2), parserN (bit N), mipiN (bit 16+N). */
        uint32_t comboBit = 1u << (8u + (mipiId / 2u));
        uint32_t prsBit = (csiId < CSI_PARSER_MAX) ? (1u << csiId) : 0u;
        uint32_t mipiBit = (mipiId < MIPI_COMBO_MAX) ? (1u << (16u + mipiId)) : 0u;
        ClrSet(ccu, CSIC_CCU_PARSER_CLK_EN_REG, comboBit | prsBit | mipiBit, comboBit | prsBit | mipiBit);
        /* ISP bridge clk gating enable (bit 20 = 0), ISP0 + bridge clock enable (bits 0, 4). */
        ClrSet(ccu, CSIC_CCU_ISP_CLK_EN_REG, (1u << 20) | (1u << 4) | 1u, (1u << 4) | 1u);
        /* POST0/1 + BK + VIPP clocks. */
        uint32_t bkBit = (dmaIndex < 4u) ? (1u << dmaIndex) : 0u;
        uint32_t vippBit = (dmaIndex < 4u) ? (1u << (8u + dmaIndex)) : 0u;
        ClrSet(ccu, CSIC_CCU_POST0_CLK_EN_REG, (1u << 16) | bkBit | vippBit, (1u << 16) | bkBit | vippBit);
        ClrSet(ccu, CSIC_CCU_POST1_CLK_EN_REG, 1u << 16, 1u << 16);
    }

    if (top && top->Write32) {
        /* CSIC_TOP_EN (bit 0), ISP_BRIDGE_EN (bit 3), clear ISP_BRIDGE_CH_EN_DISABLE (bit 20). */
        ClrSet(top, CSIC_TOP_EN_REG, (1u << 20) | (1u << 3) | 1u, (1u << 3) | 1u);
        /* csic_mbus_req_mex_set(0, 0xf) */
        ClrSet(top, CSIC_TOP_MBUS_REQ_MAX_REG, 0x001F1F1Fu, 0x000F0F0Fu);
    }
}

void SunxiVinCsicIspBridgeEnable(
    const SUNXI_VIN_HW_IO *ccu,
    const SUNXI_VIN_HW_IO *top,
    bool enable)
{
    /* BSP vin.c vin_bridge_ch_en + top_reg.c: channel 0 F2S0 (bit 12) & S2F0/S0F2 (bit 16). */
    const uint32_t bridgeBits = (1u << 12) | (1u << 16);
    if (enable) {
        if (ccu && ccu->Write32) {
            ClrSet(ccu, CSIC_CCU_ISP_CLK_EN_REG, bridgeBits, bridgeBits);
        }
        if (top && top->Write32) {
            ClrSet(top, CSIC_TOP_EN_REG, bridgeBits, bridgeBits);
        }
    } else {
        if (top && top->Write32) {
            ClrSet(top, CSIC_TOP_EN_REG, bridgeBits, 0u);
        }
        if (ccu && ccu->Write32) {
            ClrSet(ccu, CSIC_CCU_ISP_CLK_EN_REG, bridgeBits, 0u);
        }
    }
}

void SunxiMipiComboStart(
    const SUNXI_VIN_HW_IO *mipiTop,
    const SUNXI_VIN_HW_IO *mipiPhy,
    const SUNXI_VIN_HW_IO *mipiPort,
    uint32_t mipiId,
    uint32_t lanes,
    uint32_t mipiDt,
    uint32_t settleTime)
{
    if (lanes == 0u || lanes > 4u) lanes = 4u;
    if (settleTime == 0u) settleTime = 0x28u;
    const uint32_t dtMask = (1u << lanes) - 1u;   /* 1->0x1, 2->0x3, 3->0x7, 4->0xF */

    /* 1. MIPI Combo PHY Top (BSP cmb_phy_top_enable for SUN60IW2) */
    if (mipiTop && mipiTop->Write32) {
        ClrSet(mipiTop, CMB_PHY_TOP_REG, (0x3u << 10) | (0x3u << 8), (0x2u << 10) | (0x3u << 8));
        /* TRESCAL: auto=1, soft=1, set=0xa, result=0xa (matches BSP non-sun50iw10) */
        ClrSet(mipiTop, CMB_TRESCAL_REG,
               (1u << 0) | (1u << 1) | (0x1Fu << 4) | (0x1Fu << 16),
               (1u << 0) | (1u << 1) | (0x0Au << 4) | (0x0Au << 16));
        /* pwdnz=1 (bit 0), rstn=1 (bit 1), vref_en=1 (bit 2), lvldo_en=1 (bit 3) */
        ClrSet(mipiTop, CMB_PHY_TOP_REG, 0xFu, 0xFu);
        /* Pulse TRESCAL resetn (bit 2): 0 -> 1 */
        ClrSet(mipiTop, CMB_TRESCAL_REG, 1u << 2, 0u);
        ClrSet(mipiTop, CMB_TRESCAL_REG, 1u << 2, 1u << 2);
    }

    /* 2. MIPI Combo PHY (BSP cmb_phy_init) */
    if (mipiPhy && mipiPhy->Write32) {
        /* Disable PHY before reconfiguring */
        ClrSet(mipiPhy, CMB_PHY_CTL_REG, 1u << 0, 0u);
        /* Lane enables (data + clock), ibias_en=1, lp_pefi=1, hs_pefi=0x4, work_mode=0 (MIPI) */
        ClrSet(mipiPhy, CMB_PHY_CTL_REG,
               (0xFu << 4) | (0x3u << 8) | (1u << 12) | (0x7u << 16) | (1u << 26) | (0x3u << 28),
               (dtMask << 4) | (0x1u << 8) | (1u << 12) | (0x4u << 16) | (1u << 26) | (0u << 28));
        /* Offset calibration: auto=0, soft=1, set=0x13 */
        ClrSet(mipiPhy, CMB_PHY_OFSCAL0_REG, (1u << 4) | (1u << 12), 1u << 12);
        ClrSet(mipiPhy, CMB_PHY_OFSCAL1_REG, 0x1Fu << 20, 0x13u << 20);
        /* Termination, HS, S2P controls (BSP MIPI defaults: close force bits, width=3, dly=settleTime) */
        ClrSet(mipiPhy, CMB_PHY_TERM_CTL_REG, (0xFu << 0) | (0x3u << 4) | (0xFFu << 16), 0u);
        ClrSet(mipiPhy, CMB_PHY_HS_CTL_REG, (0xFu << 0) | (0x3u << 4) | (0xFFu << 16), 0u);
        ClrSet(mipiPhy, CMB_PHY_S2P_CTL_REG,
               (0xFu << 0) | (0x3u << 8) | (0xFFu << 16),
               (0x3u << 8) | ((settleTime & 0xFFu) << 16));
        /* MIPI RX LP enables + sync_mode=0 + dbc_en (only sel==0 in BSP) */
        uint32_t dbc = (mipiId == 0u) ? (1u << 16) : 0u;
        ClrSet(mipiPhy, CMB_PHY_MIPIRX_CTL_REG,
               (1u << 2) | (0xFu << 8) | (0x3u << 12) | (1u << 16),
               (dtMask << 8) | (0x1u << 12) | dbc);
        /* Enable PHY and frequency counter */
        ClrSet(mipiPhy, CMB_PHY_CTL_REG, 1u << 0, 1u << 0);
        ClrSet(mipiPhy, CMB_PHY_FREQ_CNT_REG, 1u << 0, 1u << 0);
        /* Clock lane deskew: 0x7 for sel!=0, 0x2 for sel==0 (BSP cmb_phy_deskew1_cfg) */
        uint32_t ckDeskew = (mipiId != 0u) ? 0x7u : 0x2u;
        ClrSet(mipiPhy, CMB_PHY_DESKEW1_REG, 0x1Fu << 20, ckDeskew << 20);
    }

    /* 3. MIPI Combo Port (BSP combo_csi_mipi_init) */
    if (mipiPort && mipiPort->Write32) {
        ClrSet(mipiPort, CMB_PORT_CTL_REG, 1u << 0, 0u);

        /* Trigger enables: FS|FE|LS|LE (bits 0..3) + YUV|RGB|RAW (bits 17..19); progressive (bit 30 = 0). */
        ClrSet(mipiPort, CMB_PORT_MIPI_DI_TRIG_REG,
               0xFu | (0x7u << 17) | (1u << 30),
               0xFu | (0x7u << 17));

        /* Port control: lane_num [11:8], channel_num [17:16] = 0 (1 ch), out_num [31] = TWO_DATA for 4-lane. */
        uint32_t outNum = (lanes == 4u) ? (1u << 31) : 0u;
        ClrSet(mipiPort, CMB_PORT_CTL_REG,
               (0xFu << 8) | (0x3u << 16) | (1u << 31),
               (lanes << 8) | outNum);

        /* Lane map for SUN60IW2: phyA={0,1,2,3}, phyB={4,5,6,7}, phyC={8,9} */
        uint32_t baseLane = (mipiId == 1u) ? 4u : ((mipiId == 2u) ? 8u : 0u);
        uint32_t map0 = 0u;
        for (uint32_t i = 0u; i < lanes; ++i) {
            map0 |= ((baseLane + i) & 0xFu) << (i * 4u);
        }
        Wr(mipiPort, CMB_PORT_LANE_MAP_REG0, map0);
        Wr(mipiPort, CMB_PORT_LANE_MAP_REG1, 0u);
        Wr(mipiPort, CMB_PORT_WDR_MODE_REG, 0u);

        /* Unpack enable (bit 0), ph_bitord=0 (bit 6), yuv_seq=0 ([17:16]) */
        ClrSet(mipiPort, CMB_PORT_MIPI_CFG_REG, (1u << 0) | (1u << 6) | (0x3u << 16), 1u << 0);

        /* Channel 0 DT [5:0], VC [7:6] = 0 */
        Wr(mipiPort, CMB_PORT_MIPI_DI_REG, mipiDt & 0x3Fu);

        /* Clear pending status and enable port */
        Wr(mipiPort, CMB_PORT_MIPI_CH0_INT_PD_REG, 0xFFFFFFFFu);
        ClrSet(mipiPort, CMB_PORT_CTL_REG, 1u << 0, 1u << 0);
    }
}

void SunxiMipiComboStop(
    const SUNXI_VIN_HW_IO *mipiPhy,
    const SUNXI_VIN_HW_IO *mipiPort)
{
    if (mipiPort && mipiPort->Write32) {
        ClrSet(mipiPort, CMB_PORT_CTL_REG, 1u << 0, 0u);
    }
    if (mipiPhy && mipiPhy->Write32) {
        ClrSet(mipiPhy, CMB_PHY_CTL_REG, 1u << 0, 0u);
        ClrSet(mipiPhy, CMB_PHY_FREQ_CNT_REG, 1u << 0, 0u);
    }
}

void SunxiCsiParserStart(
    const SUNXI_VIN_HW_IO *csi,
    uint32_t width,
    uint32_t height,
    uint32_t prsInFmt,
    bool continuous)
{
    if (!csi || !csi->Write32) return;

    /* BSP sunxi_csi_subdev_s_stream: pclk_en=1, toggle prs_en 1->0->1 */
    ClrSet(csi, PRS_EN_REG, 1u << 15, 1u << 15);
    ClrSet(csi, PRS_EN_REG, 1u << 0, 1u << 0);
    ClrSet(csi, PRS_EN_REG, 1u << 0, 0u);
    ClrSet(csi, PRS_EN_REG, 1u << 0, 1u << 0);

    /* PRS_MCSI (bit 1 = 1), MCSI IF cfg (FIELD_MODE=0, seq=0), mcsic_en (bit 31 = 1) */
    ClrSet(csi, PRS_EN_REG, 1u << 1, 1u << 1);
    ClrSet(csi, PRS_MCSIC_IF_CFG_REG, (1u << 5) | (0x3u << 6), 0u);
    ClrSet(csi, PRS_EN_REG, 1u << 31, 1u << 31);

    /* Channel 0 input format (0 = FMT_RAW) and output size */
    Wr(csi, PRS_CH0_INFMT_REG, prsInFmt & 0xFu);
    Wr(csi, PRS_CH0_OUTPUT_HSIZE_REG, ((width & 0x1FFFu) << 16) | 0u);
    Wr(csi, PRS_CH0_OUTPUT_VSIZE_REG, ((height & 0x1FFFu) << 16) | 0u);

    /* Capture mode: VCAP (2) for continuous, SCAP (1) for single frame, fps_ds=0 */
    ClrSet(csi, PRS_CAP_REG, (0xFu << 2) | 0x3u, continuous ? 2u : 1u);
}

void SunxiCsiParserStop(const SUNXI_VIN_HW_IO *csi)
{
    if (!csi || !csi->Write32) return;
    ClrSet(csi, PRS_CAP_REG, 0x03030303u, 0u);
    ClrSet(csi, PRS_EN_REG, (1u << 31) | (1u << 15) | (1u << 0), 0u);
}

void SunxiMipiCsiReadDiag(
    const SUNXI_VIN_HW_IO *ccu,
    const SUNXI_VIN_HW_IO *top,
    const SUNXI_VIN_HW_IO *mipiPhy,
    const SUNXI_VIN_HW_IO *mipiPort,
    const SUNXI_VIN_HW_IO *csi,
    SUNXI_MIPI_CSI_DIAG *out)
{
    if (!out) return;
    out->CsicTopEn = Rd(top, CSIC_TOP_EN_REG);
    out->CsicCcuMode = Rd(ccu, CSIC_CCU_MODE_REG);
    out->CsicCcuParserClk = Rd(ccu, CSIC_CCU_PARSER_CLK_EN_REG);
    out->CsicCcuPost0Clk = Rd(ccu, CSIC_CCU_POST0_CLK_EN_REG);
    out->MipiPhyCtl = Rd(mipiPhy, CMB_PHY_CTL_REG);
    out->MipiPhyFreqCnt = Rd(mipiPhy, CMB_PHY_FREQ_CNT_REG);
    out->MipiPhyDbg0 = Rd(mipiPhy, CMB_PHY_DBG_REG0);
    out->MipiPortCtl = Rd(mipiPort, CMB_PORT_CTL_REG);
    out->MipiPortIntPd = Rd(mipiPort, CMB_PORT_MIPI_CH0_INT_PD_REG);
    out->MipiPortCurPh = Rd(mipiPort, CMB_PORT_MIPI_CH0_PH_REG);
    out->PrsEn = Rd(csi, PRS_EN_REG);
    out->PrsSignalSta = Rd(csi, PRS_SIGNAL_STA_REG);
    out->PrsInputPara1 = Rd(csi, PRS_CH0_INPUT_PARA1_REG);
    out->PrsInputPara3 = Rd(csi, PRS_CH0_INPUT_PARA3_REG);
}

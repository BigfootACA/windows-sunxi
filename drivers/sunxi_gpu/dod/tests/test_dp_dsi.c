/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../dp_calc.h"
#include "../dsi_calc.h"
#include "../../sunxi_gpu_features.h"

static void TestDpSinkAndStream(void)
{
    /* DP 1.4 HBR2 4-lane sink with TPS3 and Enhanced Frame */
    const uint8_t dpcd[15] = {
        0x14, 0x14, 0xC4, 0x01, 0x01, 0x00, 0x01, 0x80,
        0x02, 0x00, 0x06, 0x00, 0x00, 0x00, 0x01
    };
    DP_SINK_CAPS caps;
    assert(DpParseSinkCaps(dpcd, &caps));
    assert(caps.rev == 0x14u);
    assert(caps.max_link_rate_mbps == DP_LINK_RATE_HBR2_MBPS);
    assert(caps.max_lane_count == 4u);
    assert(caps.enhanced_frame);
    assert(caps.tps3_supported);
    assert(!caps.assr_supported);
    assert(caps.cr_interval_us == 4000u);
    assert(caps.eq_interval_us == 4000u);

    /* 1080p60: 148.5 MHz -> fits on 4-lane RBR (648 MB/s) AND 2-lane HBR (540 MB/s) */
    const DOD_TIMING fhd = {
        148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u,
        DOD_TIMING_HSYNC_POS | DOD_TIMING_VSYNC_POS, 16u
    };
    DP_STREAM_CONFIG st;
    assert(DpComputeStreamForLink(&fhd, DP_LINK_RATE_HBR_MBPS, 4u, 8u, 200000u, &st));
    assert(st.bw_code == 0x0Au);
    assert(st.pixel_mode == 1u);
    assert(st.mvid == 148500u);
    assert(st.nvid == 270000u);
    /* 148500 * 8 * 24 / 1080 = 26400 -> int 26, frac (400*16)/1000 = 6 */
    assert(st.tu_valid_x1000 == 26400u);
    assert(st.tu_reg == ((((6u << 8) | 26u) << 16) | 64u));
    assert(st.misc0 == 0x20u);

    /* 4K30: 297 MHz -> exceeds 200 MHz limit so pixel_mode must become 2 */
    const DOD_TIMING uhd30 = {
        297000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u,
        DOD_TIMING_HSYNC_POS | DOD_TIMING_VSYNC_POS, 95u
    };
    assert(DpComputeStreamConfig(&uhd30, DP_LINK_RATE_HBR2_MBPS, 4u, 8u, 200000u, false, &st));
    assert(st.pixel_mode == 2u);
    assert(st.lane_count == 4u);
    assert(st.link_rate_mbps == DP_LINK_RATE_HBR_MBPS); /* 297*3=891 MB/s < 1080 MB/s */

    /* USB-C Pin Assignment D (USB3 + 2-lane DP): must cap to 2 lanes and skip RBR */
    assert(DpComputeStreamConfig(&uhd30, DP_LINK_RATE_HBR2_MBPS, 4u, 8u, 200000u, true, &st));
    assert(st.lane_count == 2u);
    assert(st.link_rate_mbps == DP_LINK_RATE_HBR2_MBPS); /* 2*540 = 1080 MB/s */

    /* 1080p60 on USB-C Pin D: must use HBR (not RBR) on 2 lanes */
    assert(DpComputeStreamConfig(&fhd, DP_LINK_RATE_HBR2_MBPS, 4u, 8u, 200000u, true, &st));
    assert(st.lane_count == 2u);
    assert(st.link_rate_mbps == DP_LINK_RATE_HBR_MBPS);
}

static void TestDpTrainingAndAltMode(void)
{
    const uint8_t cr_ok[6] = { 0x11, 0x11, 0x00, 0x00, 0x51, 0x20 };
    assert(DpCheckCrDone(cr_ok, 4u));
    assert(!DpCheckEqDone(cr_ok, 4u));

    const uint8_t eq_ok[6] = { 0x77, 0x77, 0x01, 0x00, 0x00, 0x00 };
    assert(DpCheckCrDone(eq_ok, 4u));
    assert(DpCheckEqDone(eq_ok, 4u));

    /* Missing interlane align bit must fail EQ check */
    const uint8_t eq_no_align[6] = { 0x77, 0x77, 0x00, 0x00, 0x00, 0x00 };
    assert(!DpCheckEqDone(eq_no_align, 4u));

    uint8_t sw[4] = {0}, pre[4] = {0};
    assert(DpExtractAdjust(cr_ok, 4u, sw, pre));
    /* byte 4 = 0x51 -> lane0: sw=1, pre=0; lane1: sw=1, pre=1 */
    assert(sw[0] == 1u && pre[0] == 0u);
    assert(sw[1] == 1u && pre[1] == 1u);
    /* byte 5 = 0x20 -> lane2: sw=0, pre=0; lane3: sw=2, pre=0 */
    assert(sw[2] == 0u && pre[2] == 0u);
    assert(sw[3] == 2u && pre[3] == 0u);

    /* DPCD 0x0103 encoding with MAX_SWING_REACHED */
    assert(DpEncodeTrainingLane(3u, 0u) == 0x07u);
    assert(DpEncodeTrainingLane(0u, 3u) == 0x38u);
    assert(DpEncodeTrainingLane(1u, 2u) == (1u | (2u << 3)));

    /* DP-Alt mode decoding */
    DP_ALT_MODE_DECODED pin_c = DpAltDecode(1u, 1u);
    assert(pin_c.active && !pin_c.usb_dp_concurrent && !pin_c.reverse && pin_c.max_lanes == 4u);

    DP_ALT_MODE_DECODED pin_d = DpAltDecode(2u, 2u);
    assert(pin_d.active && pin_d.usb_dp_concurrent && pin_d.reverse && pin_d.max_lanes == 2u);

    const uint32_t remap[4] = { 0, 1, 2, 3 };
    assert(DpCombo0BuildLaneRemapReg(remap, false) == 0x3210u);
    assert(DpCombo0BuildLaneRemapReg(remap, true)  == 0x0123u);

    const uint32_t tc_remap[4] = { 2, 3, 0, 1 };
    assert(DpCombo0PhysicalLane(0u, true, false, tc_remap) == 2u);
    assert(DpCombo0PhysicalLane(1u, true, false, tc_remap) == 3u);
    assert(DpCombo0PhysicalLane(0u, true, true,  tc_remap) == 1u);
    assert(DpCombo0PhysicalLane(1u, true, true,  tc_remap) == 0u);

    DP_PHY_DRIVE_PARAMS drv;
    assert(DpCombo0GetDriveParams(DP_LINK_RATE_HBR2_MBPS, 0u, 0u, 0u, &drv));
    assert(drv.txdrv == 0x0003u && drv.mgnfs == 0x0025u && drv.cpost == 0x0000u);
    assert(DpCombo0GetDriveParams(DP_LINK_RATE_HBR2_MBPS, 1u, 0u, 0u, &drv));
    assert(drv.mgnfs == 0x0024u);
}

static void TestDsiCalcAndPackets(void)
{
    /* MIPI DSI ECC known test vectors (MIPI DSI spec) */
    assert(DsiCalcEcc(0x000001u) == 0x07u); /* VSS (DT=0x01, WC=0) */
    assert(DsiCalcEcc(0x000021u) == 0x12u); /* HSS (DT=0x21, WC=0) */

    /* CRC-16 CCITT (0x8408) of 0 bytes = 0xFFFF, and repeat matches buffer */
    assert(DsiCalcCrc16(NULL, 0u) == 0xFFFFu);
    uint8_t zeros[16];
    memset(zeros, 0, sizeof(zeros));
    assert(DsiCalcCrc16(zeros, 16u) == DsiCalcCrc16Repeat(0u, 16u));

    /* DSI DISPLL solver for 1080x1920@60 (~148.5 MHz) 4-lane RGB888 burst on 26 MHz & 24 MHz */
    DSI_DISPLL_CONFIG pll24, pll26;
    assert(DsiCalcDispll(24000000u, 148500000u, 4u, DSI_FMT_RGB888, DSI_MODE_VIDEO_BURST, &pll24));
    assert(pll24.vco_hz >= 1260000000u && pll24.vco_hz <= 2520000000u);
    assert(pll24.m0 <= 3u && pll24.m1 <= 15u && pll24.m2 <= 3u && pll24.m3 <= 15u);

    assert(DsiCalcDispll(26000000u, 74250000u, 4u, DSI_FMT_RGB888, DSI_MODE_VIDEO_SYNC_PULSE, &pll26));
    assert(pll26.vco_hz >= 1260000000u && pll26.vco_hz <= 2520000000u);

    /* Low-VCO BSP match for Radxa Display 8HD (70 MHz 4-lane RGB888 on 26 MHz DCXO) */
    DSI_DISPLL_CONFIG pll8hd;
    assert(DsiCalcDispll(26000000u, 70000000u, 4u, DSI_FMT_RGB888, DSI_MODE_VIDEO_SYNC_PULSE, &pll8hd));
    assert(pll8hd.n == 49u && pll8hd.m0 == 0u && pll8hd.m1 == 2u && pll8hd.m2 == 2u && pll8hd.m3 == 5u);
    assert(pll8hd.vco_hz == 1274000000u);

    /* DSI timing params for 800x1280@60 panel */
    const DOD_TIMING panel = {
        70000000u, 800u, 40u, 20u, 40u, 1280u, 20u, 4u, 16u, 0u, 0u
    };
    DSI_TIMING_PARAMS tp;
    assert(DsiCalcTimingParams(&panel, 4u, DSI_FMT_RGB888, DSI_MODE_VIDEO_BURST, &tp));
    assert(tp.pixel_dt == DSI_DT_PIXEL_RGB888);
    assert(tp.pixel_wc == 2400u);
    assert(tp.drq_mode == 1u);
    assert(tp.burst_line_num > 0u);
    assert(tp.tcon_start_delay > 0u);

    assert(DsiCalcTimingParams(&panel, 4u, DSI_FMT_RGB888, DSI_MODE_VIDEO_SYNC_PULSE, &tp));
    assert(tp.vblk_wc == 4u);
    assert(tp.hblk_wc > 0u);

    /* LP DCS packet framing: SLPOUT (0x11) short + long write */
    uint8_t pkt[32];
    const uint8_t slpout = 0x11u;
    assert(DsiBuildPacket(0u, DSI_DT_DCS_WR_0P, &slpout, 1u, pkt, sizeof(pkt)) == 4u);
    assert(pkt[0] == DSI_DT_DCS_WR_0P && pkt[1] == 0x11u && pkt[2] == 0x00u);
    assert(pkt[3] == DsiCalcEcc(0x001105u));

    const uint8_t cmd_long[4] = { 0xB9u, 0xFFu, 0x83u, 0x94u };
    assert(DsiBuildPacket(0u, DSI_DT_DCS_LONG_WR, cmd_long, 4u, pkt, sizeof(pkt)) == 10u);
    assert(pkt[0] == DSI_DT_DCS_LONG_WR && pkt[1] == 4u && pkt[2] == 0u);
    uint16_t crc = DsiCalcCrc16(cmd_long, 4u);
    assert(pkt[8] == (uint8_t)(crc & 0xFFu) && pkt[9] == (uint8_t)(crc >> 8));

    /* Validate ACPI init-seq buffer */
    const uint8_t init_seq[] = {
        120u, DSI_DT_DCS_WR_0P, 1u, 0x11u,
        20u,  DSI_DT_DCS_WR_0P, 1u, 0x29u,
    };
    uint32_t cmds = 0u;
    assert(DsiValidateInitSeq(init_seq, sizeof(init_seq), &cmds));
    assert(cmds == 2u);
    /* Truncated init-seq must fail */
    assert(!DsiValidateInitSeq(init_seq, sizeof(init_seq) - 1u, &cmds));
}

static void TestFeatureMask(void)
{
    uint32_t eff = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_DISPLAY_ALL,
        SUNXI_GPU_FEAT_DISPLAY_ALL | SUNXI_GPU_FEAT_GPU_CORE,
        0xFFFFFFFFu,
        0xFFFFFFFFu);
    assert(eff == SUNXI_GPU_FEAT_DISPLAY_ALL);
    assert(!SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_GPU_CORE));
    assert(!SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_GPU_RENDER));

    eff = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_ALL, SUNXI_GPU_FEAT_ALL, 0xFFFFFFFFu, SUNXI_GPU_FEAT_GOP_SCANOUT);
    assert(eff == SUNXI_GPU_FEAT_GOP_SCANOUT);

    eff = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_DISPLAY_ALL, SUNXI_GPU_FEAT_DISPLAY_ALL,
        ~SUNXI_GPU_FEAT_DP, 0xFFFFFFFFu);
    assert(!SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_DP));
    assert(!SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_DP_ALT));
    assert(SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_DSI));

    eff = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_ALL, SUNXI_GPU_FEAT_ALL,
        ~SUNXI_GPU_FEAT_GPU_CORE, 0xFFFFFFFFu);
    assert(!SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_GPU_CORE));
    assert(!SunxiGpuHasFeature(eff, SUNXI_GPU_FEAT_GPU_RENDER));

    eff = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_ALL, SUNXI_GPU_FEAT_ALL, 0xFFFFFFFFu, 0xFFFFFFFFu);
    assert(eff == SUNXI_GPU_FEAT_ALL);
}

static void TestDscLvdsRgbBackends(void)
{
    /* VESA DSC 1.1: 2560x1600, 2 slices/line, 16 slice_height, 8 bpc -> 8 bpp (3:1) */
    DSI_DSC11_CONFIG dsc;
    assert(DsiCalcDsc11Params(2560u, 1600u, 2u, 16u, 8u, 8u, &dsc));
    assert(dsc.slice_width == 1280u && dsc.chunk_size == 1280u);
    assert(dsc.pps[0] == 0x11u && dsc.pps[5] == 128u);
    uint8_t ppsPkt[140];
    size_t pktLen = DsiBuildDscPpsPacket(0u, &dsc, ppsPkt, sizeof(ppsPkt));
    assert(pktLen == 134u && ppsPkt[0] == DSI_DT_PPS_WR && ppsPkt[1] == 128u && ppsPkt[2] == 0u);
    assert(!DsiCalcDsc11Params(2560u, 1600u, 3u, 16u, 8u, 8u, &dsc)); /* indivisible width */

    /* Dual-Channel 24-bit JEIDA LVDS 1920x1080@60 */
    DOD_TIMING fhd = { 148500000u, 1920, 88, 44, 148, 1080, 4, 5, 36, 3u, 16 };
    TCON_LVDS_CONFIG lvds;
    assert(TconLcdCalcLvdsParams(&fhd, true, false, true, &lvds));
    assert((lvds.lvds_if_reg & (1u << 31)) != 0u);
    assert((lvds.lvds_if_reg & (1u << 30)) != 0u); /* dual-link */
    assert((lvds.lvds_if_reg & (1u << 26)) != 0u); /* JEIDA */
    assert(lvds.lvds_ana0_reg != 0u && lvds.lvds_ana1_reg != 0u && lvds.dclk_div == 7u);
    assert(lvds.tcon_basic0 == ((1919u << 16) | 1079u));

    /* Parallel 24-bit RGB 800x480 */
    DOD_TIMING wvga = { 33260000u, 800, 40, 48, 88, 480, 13, 3, 32, 0u, 0 };
    TCON_RGB_CONFIG rgb;
    assert(TconLcdCalcRgbParams(&wvga, 24u, true, false, &rgb));
    assert(rgb.bus_bits == 24u && rgb.io_pol_reg == 0u);
    assert(rgb.tcon_basic0 == ((799u << 16) | 479u));
    assert(!TconLcdCalcRgbParams(&wvga, 12u, true, false, &rgb)); /* invalid bus width */
}

int main(void)
{
    TestDpSinkAndStream();
    TestDpTrainingAndAltMode();
    TestDsiCalcAndPackets();
    TestFeatureMask();
    TestDscLvdsRgbBackends();
    printf("test_dp_dsi: ALL PASS\n");
    return 0;
}

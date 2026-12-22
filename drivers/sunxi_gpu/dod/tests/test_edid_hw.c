/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../edid.h"
#include "../sun60i_hw_calc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void fix_checksum(uint8_t *blk)
{
    uint32_t sum = 0;
    for (int i = 0; i < 127; ++i) sum += blk[i];
    blk[127] = (uint8_t)((256u - (sum & 0xFFu)) & 0xFFu);
}

static void write_dtd(uint8_t *d, uint32_t clk_10khz,
                      uint32_t w, uint32_t hf, uint32_t hs, uint32_t hb_total,
                      uint32_t h, uint32_t vf, uint32_t vs, uint32_t vb_total,
                      bool hpos, bool vpos)
{
    memset(d, 0, 18);
    d[0] = (uint8_t)(clk_10khz & 0xFFu);
    d[1] = (uint8_t)(clk_10khz >> 8);
    d[2] = (uint8_t)(w & 0xFFu);
    d[3] = (uint8_t)(hb_total & 0xFFu);
    d[4] = (uint8_t)(((w >> 4) & 0xF0u) | ((hb_total >> 8) & 0x0Fu));
    d[5] = (uint8_t)(h & 0xFFu);
    d[6] = (uint8_t)(vb_total & 0xFFu);
    d[7] = (uint8_t)(((h >> 4) & 0xF0u) | ((vb_total >> 8) & 0x0Fu));
    d[8] = (uint8_t)(hf & 0xFFu);
    d[9] = (uint8_t)(hs & 0xFFu);
    d[10] = (uint8_t)(((vf & 0x0Fu) << 4) | (vs & 0x0Fu));
    d[11] = (uint8_t)((((hf >> 8) & 3u) << 6) | (((hs >> 8) & 3u) << 4) |
                      (((vf >> 4) & 3u) << 2) | ((vs >> 4) & 3u));
    d[17] = (uint8_t)(0x18u | (hpos ? 0x02u : 0u) | (vpos ? 0x04u : 0u));
}

int main(void)
{
    /* 1. Build a realistic 3-block EDID: Base (1080p60 + 1440p60 DTD + std/est) + CTA (VSDB + VICs + non-zero tail) + DisplayID (skipped). */
    uint8_t edid[384];
    memset(edid, 0, sizeof(edid));
    static const uint8_t hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    memcpy(edid, hdr, 8);
    edid[18] = 1; edid[19] = 4; edid[20] = 0x80; /* digital */
    edid[35] = 0x21; /* 640x480@60 + 800x600@60 */
    edid[36] = 0x08; /* 1024x768@60 */
    /* Standard timing: 1680x1050@60 (16:10 -> b0=179, b1=0x00) */
    edid[38] = (uint8_t)(1680 / 8 - 31); edid[39] = 0x00;
    /* DTD0: 2560x1440@60 (241.5 MHz, H+ V-) */
    write_dtd(edid + 54, 24150, 2560, 48, 32, 160, 1440, 3, 5, 41, true, false);
    /* DTD1: 1920x1080@60 (148.5 MHz, H+ V+) */
    write_dtd(edid + 72, 14850, 1920, 88, 44, 280, 1080, 4, 5, 45, true, true);
    edid[126] = 2; /* 2 extension blocks */
    fix_checksum(edid);

    /* Block 1: CTA-861 rev 3 with VDB (VIC 16, 4, 95, 31) + HDMI VSDB + non-zero tail byte */
    uint8_t *cta = edid + 128;
    cta[0] = 0x02; cta[1] = 0x03; cta[2] = 17; cta[3] = 0x71;
    cta[4] = (2u << 5) | 4u; /* VDB len 4 */
    cta[5] = 16 | 0x80u; cta[6] = 4; cta[7] = 95; cta[8] = 31;
    cta[9] = (3u << 5) | 5u; /* VSDB len 5 */
    cta[10] = 0x03; cta[11] = 0x0C; cta[12] = 0x00; cta[13] = 0x10; cta[14] = 0x00;
    cta[15] = 0x00; cta[16] = 0x00; /* padding */
    cta[120] = 0xAB; /* non-zero vendor tail byte must NOT kill EDID */
    fix_checksum(cta);

    /* Block 2: DisplayID (tag 0x70) must be gracefully skipped */
    uint8_t *did = edid + 256;
    did[0] = 0x70; did[1] = 0x12;
    fix_checksum(did);

    DOD_EDID_INFO info;
    assert(DodEdidParse(edid, sizeof(edid), &info));
    assert(info.valid && info.is_hdmi);
    assert(info.mode_count >= 7);
    assert(info.modes[0].width == 2560 && info.modes[0].height == 1440 && info.modes[0].flags == DOD_TIMING_HSYNC_POS);
    assert(info.modes[1].width == 1920 && info.modes[1].height == 1080 && info.modes[1].vic == 16);

    /* Check all parsed modes pass hardware validation at 26 MHz and 24 MHz. */
    for (uint32_t i = 0; i < info.mode_count; ++i) {
        assert(Sun60iValidateMode(&info.modes[i], 26000000u));
        assert(Sun60iValidateMode(&info.modes[i], 24000000u));
    }

    /* Verify exact wrapper PLL values match BSP sun60i_phypll_26m for 74.25, 148.5, 297 MHz. */
    SUN60I_WRAPPER_PLL pll;
    assert(Sun60iCalcWrapperPll(26000000u, 148500u, &pll));
    assert(pll.pll_reg == (0xE80F5A00u & 0x007FFFE2u) && pll.sdm1 == 0x80000000u);
    assert(Sun60iCalcWrapperPll(26000000u, 74250u, &pll));
    assert(pll.pll_reg == (0xE81F5A00u & 0x007FFFE2u));
    assert(Sun60iCalcWrapperPll(26000000u, 297000u, &pll));
    assert(pll.pll_reg == (0xE807B602u & 0x007FFFE2u) && pll.sdm1 == 0u);

    /* Verify dynamic VCO solver for non-table clocks: 25.175, 40, 85.5, 146.25, 241.5 MHz. */
    const uint32_t dyn_clks[] = { 25175u, 40000u, 85500u, 146250u, 241500u };
    for (size_t i = 0; i < sizeof(dyn_clks) / sizeof(dyn_clks[0]); ++i) {
        assert(Sun60iCalcWrapperPll(26000000u, dyn_clks[i], &pll));
        uint32_t diff = (pll.actual_khz > dyn_clks[i]) ? (pll.actual_khz - dyn_clks[i]) : (dyn_clks[i] - pll.actual_khz);
        assert(diff <= (dyn_clks[i] * 15u) / 1000u);
    }

    /* Verify Gen2 PHY lookup across drive bands (low, mid). */
    SUN60I_SNPS_PHY phy;
    assert(Sun60iCalcSnpsPhy(148500u, &phy));
    assert(phy.regs[0].val == 0x0001u && phy.regs[1].val == 0x2080u && phy.regs[2].val == 0x020Au);
    assert(phy.regs[3].val == 0x0007u && phy.regs[4].val == 0x8160u && phy.regs[5].val == 0x8188u);
    assert(Sun60iCalcSnpsPhy(297000u, &phy));
    assert(phy.regs[0].val == 0x0000u && phy.regs[1].val == 0x3041u && phy.regs[2].val == 0x0205u);
    assert(phy.regs[3].val == 0x0004u && phy.regs[4].val == 0x8040u && phy.regs[5].val == 0x8E85u);

    /* Verify TCON start_delay calculation. */
    assert(Sun60iCalcTconStartDelay(1125u, 1080u) == 31u);
    assert(Sun60iCalcTconStartDelay(750u, 720u) == 25u);
    assert(Sun60iCalcTconStartDelay(525u, 480u) == 31u);

    /* Reject bad checksum. */
    edid[127] ^= 1;
    assert(!DodEdidParse(edid, sizeof(edid), &info));

    printf("EDID_HW_TEST_PASS (%u modes parsed)\n", info.mode_count);
    return 0;
}

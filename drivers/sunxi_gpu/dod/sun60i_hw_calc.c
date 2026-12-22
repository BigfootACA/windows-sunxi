/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef SUNXI_WDM
#include <ntddk.h>
#endif
#include "sun60i_hw_calc.h"
#include <string.h>

/* Wrapper PLL register bit fields at HDMI + 0xE0020 (sun60iw2 / A733). */
#define WRAP_PLL_FIELDS_MASK  0x007FFFE2u
#define WRAP_PLL_VCO_MIN_KHZ  1260000u
#define WRAP_PLL_VCO_MAX_KHZ  2250000u

typedef struct {
    uint32_t clk_khz;
    uint32_t pll_val;
    uint32_t sdm0;
    uint32_t sdm1;
    uint32_t sdm2;
} WRAP_PLL_ENTRY;

/* Exact wrapper PLL entries for 26 MHz and 24 MHz DCXO (sun60iw2 hardware values). */
static const WRAP_PLL_ENTRY g_pll_26m[] = {
    {  27000u, 0xE8595C00u, 0x00035000u, 0x80000000u, 0x30000000u },
    {  54000u, 0xE80C1A00u, 0x00035000u, 0x80000000u, 0x30000000u },
    {  65000u, 0xE8235A00u, 0x00035000u, 0x80000000u, 0x30000000u },
    {  74250u, 0xE81F5A00u, 0x00035000u, 0x80000000u, 0x30000000u },
    { 108000u, 0xE80C3500u, 0x00035000u, 0x00000000u, 0x30000000u },
    { 148500u, 0xE80F5A00u, 0x00035000u, 0x80000000u, 0x30000000u },
    { 185625u, 0xE80F5A00u, 0x00035000u, 0x80000000u, 0x30000000u },
    /* sun60iw2 BSP phy_top.c:51-53 (26 MHz DCXO, integer-N sdm1=0). */
    { 297000u, 0xE807B602u, 0x00035000u, 0x00000000u, 0x30000000u },
    { 371250u, 0xE807B602u, 0x00035000u, 0x00000000u, 0x30000000u },
    { 594000u, 0xE803B602u, 0x00035000u, 0x00000000u, 0x30000000u },
};

static const WRAP_PLL_ENTRY g_pll_24m[] = {
    {  27000u, 0xE8576200u, 0x00035000u, 0x80000000u, 0x30000000u },
    {  54000u, 0xE82B6200u, 0x00035000u, 0x80000000u, 0x30000000u },
    {  65000u, 0xE8246200u, 0x00035000u, 0x80000000u, 0x30000000u },
    {  74250u, 0xE81F6200u, 0x00035000u, 0x80000000u, 0x30000000u },
    { 148500u, 0xE80F6200u, 0x00035000u, 0x80000000u, 0x30000000u },
    { 185625u, 0xE80F6200u, 0x00035000u, 0x80000000u, 0x30000000u },
    { 297000u, 0xE8076200u, 0x00035000u, 0x00000000u, 0x30000000u },
    { 371250u, 0xE8076200u, 0x00035000u, 0x00000000u, 0x30000000u },
    { 594000u, 0xE8036200u, 0x00035000u, 0x00000000u, 0x30000000u },
};

/* Synopsys Gen2 PHY C422-0 8-bit MPLL parameters (regs 0x06, 0x10, 0x11) for sun60iw2. */
typedef struct {
    uint32_t clk_khz;
    uint16_t r06;
    uint16_t r10;
    uint16_t r11;
} PHY_MPLL_ENTRY;

static const PHY_MPLL_ENTRY g_snps_mpll[] = {
    {  25175u, 0x0003u, 0x0283u, 0x0628u },
    {  27000u, 0x0003u, 0x0283u, 0x0628u },
    {  33750u, 0x0003u, 0x0283u, 0x0628u },
    {  35500u, 0x0003u, 0x0283u, 0x0628u },
    {  36000u, 0x0003u, 0x0285u, 0x0228u },
    {  40000u, 0x0003u, 0x0285u, 0x0228u },
    {  44900u, 0x0003u, 0x0285u, 0x0228u },
    {  49500u, 0x0002u, 0x1183u, 0x0614u },
    {  50000u, 0x0002u, 0x1183u, 0x0614u },
    {  50350u, 0x0002u, 0x1183u, 0x0614u },
    {  54000u, 0x0002u, 0x1183u, 0x0694u },
    {  56250u, 0x0002u, 0x1183u, 0x0614u },
    {  59400u, 0x0002u, 0x1183u, 0x0614u },
    {  65000u, 0x0002u, 0x1183u, 0x0614u },
    {  68250u, 0x0002u, 0x1183u, 0x0614u },
    {  71000u, 0x0002u, 0x1183u, 0x0614u },
    {  72000u, 0x0002u, 0x1142u, 0x0214u },
    {  73250u, 0x0002u, 0x1142u, 0x0214u },
    {  74250u, 0x0002u, 0x1142u, 0x0214u },
    {  82500u, 0x0002u, 0x1142u, 0x0214u },
    {  90000u, 0x0002u, 0x1142u, 0x0214u },
    {  99000u, 0x0001u, 0x20C0u, 0x060Au },
    { 100700u, 0x0001u, 0x20C0u, 0x060Au },
    { 108000u, 0x0001u, 0x20C0u, 0x060Au },
    { 118000u, 0x0001u, 0x20C0u, 0x060Au },
    { 144000u, 0x0001u, 0x2080u, 0x020Au },
    { 148500u, 0x0001u, 0x2080u, 0x020Au },
    { 165000u, 0x0001u, 0x2080u, 0x020Au },
    { 180000u, 0x0001u, 0x2080u, 0x020Au },
    { 185625u, 0x0000u, 0x3040u, 0x0605u },
    { 198000u, 0x0000u, 0x3040u, 0x0605u },
    { 216000u, 0x0000u, 0x3040u, 0x0605u },
    { 237600u, 0x0000u, 0x3040u, 0x0605u },
    { 288000u, 0x0000u, 0x3041u, 0x0205u },
    { 297000u, 0x0000u, 0x3041u, 0x0205u },
    { 330000u, 0x0000u, 0x3041u, 0x0205u },
    { 360000u, 0x0640u, 0x3041u, 0x0205u },
    { 371250u, 0x0640u, 0x3041u, 0x0205u },
    { 396000u, 0x0640u, 0x3041u, 0x0205u },
    { 432000u, 0x0640u, 0x3041u, 0x0205u },
    { 495000u, 0x0640u, 0x3080u, 0x0005u },
    { 505250u, 0x0640u, 0x3080u, 0x0005u },
    { 552750u, 0x0640u, 0x3080u, 0x0005u },
    { 594000u, 0x0640u, 0x3080u, 0x0005u },
};

/* Synopsys Gen2 PHY drive strength rows for sun60iw2 (regs 0x19, 0x0E, 0x09). */
typedef struct {
    uint32_t min_khz;
    uint32_t max_khz;
    uint16_t r19;
    uint16_t r0e;
    uint16_t r09;
} PHY_DRIVE_ENTRY;

static const PHY_DRIVE_ENTRY g_snps_drive[] = {
    {  25000u, 165000u, 0x0007u, 0x8160u, 0x8188u },
    { 165000u, 340000u, 0x0004u, 0x8040u, 0x8E85u },
    { 340000u, 600001u, 0x0000u, 0x80C0u, 0x82F6u },
};

static uint32_t AbsDiff32(uint32_t a, uint32_t b)
{
    return (a > b) ? (a - b) : (b - a);
}

bool Sun60iCalcWrapperPll(uint32_t ref_hz, uint32_t pixel_clk_khz, SUN60I_WRAPPER_PLL *out)
{
    if (!out || !pixel_clk_khz || (ref_hz != 26000000u && ref_hz != 24000000u)) return false;
    memset(out, 0, sizeof(*out));

    const WRAP_PLL_ENTRY *tbl = (ref_hz == 26000000u) ? g_pll_26m : g_pll_24m;
    size_t count = (ref_hz == 26000000u) ? (sizeof(g_pll_26m) / sizeof(g_pll_26m[0]))
                                         : (sizeof(g_pll_24m) / sizeof(g_pll_24m[0]));

    /* 1. Exact/near table match within 0.1%. */
    uint32_t tol = pixel_clk_khz / 1000u;
    for (size_t i = 0; i < count; ++i) {
        if (AbsDiff32(pixel_clk_khz, tbl[i].clk_khz) <= tol) {
            out->pll_reg = tbl[i].pll_val & WRAP_PLL_FIELDS_MASK;
            out->sdm0 = tbl[i].sdm0;
            out->sdm1 = tbl[i].sdm1;
            out->sdm2 = tbl[i].sdm2;
            out->actual_khz = tbl[i].clk_khz;
            return true;
        }
    }

    /* 2. Dynamic VCO solver: VCO = (ref_khz * N) / M in [1260, 2250] MHz, out = VCO / P. */
    uint32_t ref_khz = ref_hz / 1000u;
    uint32_t best_diff = 0xFFFFFFFFu;
    uint32_t best_m = 0u, best_n = 0u, best_p = 0u;
    uint64_t best_vco = 0u;
    uint32_t best_actual = 0u;

    for (uint32_t m = 1u; m <= 2u; ++m) {
        for (uint32_t n = 1u; n <= 255u; ++n) {
            uint64_t vco = ((uint64_t)ref_khz * n) / m;
            if (vco < WRAP_PLL_VCO_MIN_KHZ || vco > WRAP_PLL_VCO_MAX_KHZ) continue;
            for (uint32_t p = 1u; p <= 128u; ++p) {
                uint32_t clk = (uint32_t)(vco / p);
                uint32_t diff = AbsDiff32(clk, pixel_clk_khz);
                bool better = false;
                if (diff < best_diff) {
                    better = true;
                } else if (diff == best_diff) {
                    /* Prefer M=1 over M=2, then higher VCO. */
                    if (m == 1u && best_m != 1u) better = true;
                    else if (m == best_m && vco > best_vco) better = true;
                }
                if (better) {
                    best_diff = diff;
                    best_m = m;
                    best_n = n;
                    best_p = p;
                    best_vco = vco;
                    best_actual = clk;
                }
            }
        }
    }

    /* Require synthesized frequency within 1.5% of target pixel clock. */
    if (!best_m || best_diff > (pixel_clk_khz * 15u) / 1000u) return false;

    out->pll_reg = (((best_p - 1u) & 0x7Fu) << 16) |
                   (((best_n - 1u) & 0xFFu) << 8) |
                   (((best_m - 1u) & 0x01u) << 1);
    out->sdm0 = 0x00035000u;
    out->sdm1 = 0x00000000u;
    out->sdm2 = 0x30000000u;
    out->actual_khz = best_actual;
    return true;
}

bool Sun60iCalcSnpsPhy(uint32_t pixel_clk_khz, SUN60I_SNPS_PHY *out)
{
    if (!out || pixel_clk_khz < 25000u || pixel_clk_khz > 600000u) return false;
    memset(out, 0, sizeof(*out));

    size_t n_mpll = sizeof(g_snps_mpll) / sizeof(g_snps_mpll[0]);
    size_t best_idx = 0u;
    uint32_t best_diff = 0xFFFFFFFFu;
    for (size_t i = 0; i < n_mpll; ++i) {
        uint32_t d = AbsDiff32(pixel_clk_khz, g_snps_mpll[i].clk_khz);
        if (d < best_diff) {
            best_diff = d;
            best_idx = i;
        }
    }

    const PHY_DRIVE_ENTRY *drv = NULL;
    for (size_t i = 0; i < sizeof(g_snps_drive) / sizeof(g_snps_drive[0]); ++i) {
        if (pixel_clk_khz >= g_snps_drive[i].min_khz && pixel_clk_khz < g_snps_drive[i].max_khz) {
            drv = &g_snps_drive[i];
            break;
        }
    }
    if (!drv) return false;

    out->regs[0].reg = 0x06u; out->regs[0].val = g_snps_mpll[best_idx].r06;
    out->regs[1].reg = 0x10u; out->regs[1].val = g_snps_mpll[best_idx].r10;
    out->regs[2].reg = 0x11u; out->regs[2].val = g_snps_mpll[best_idx].r11;
    out->regs[3].reg = 0x19u; out->regs[3].val = drv->r19;
    out->regs[4].reg = 0x0Eu; out->regs[4].val = drv->r0e;
    out->regs[5].reg = 0x09u; out->regs[5].val = drv->r09;
    return true;
}

uint32_t Sun60iCalcTconStartDelay(uint32_t vtotal, uint32_t vactive)
{
    if (vtotal <= vactive + 5u) return 1u;
    uint32_t d = (vtotal - vactive) - 5u;
    return (d > 31u) ? 31u : d;
}

bool Sun60iValidateMode(const DOD_TIMING *mode, uint32_t ref_hz)
{
    if (!mode || mode->hz < 25000000u || mode->hz > 340000000u) return false;
    if (mode->width < 640u || mode->width > 4096u || mode->height < 480u || mode->height > 2160u) return false;
    if (!mode->hfront || !mode->hsync || !mode->hback || !mode->vfront || !mode->vsync || !mode->vback) return false;
    uint32_t hblank = mode->hfront + mode->hsync + mode->hback;
    uint32_t vblank = mode->vfront + mode->vsync + mode->vback;
    if (hblank > 4095u || vblank < 6u || vblank > 255u || mode->vfront > 255u || mode->vsync > 255u) return false;
    if ((mode->flags & ~(DOD_TIMING_HSYNC_POS | DOD_TIMING_VSYNC_POS)) != 0u) return false;

    uint32_t clk_khz = (mode->hz + 500u) / 1000u;
    SUN60I_WRAPPER_PLL pll;
    SUN60I_SNPS_PHY phy;
    return Sun60iCalcWrapperPll(ref_hz, clk_khz, &pll) && Sun60iCalcSnpsPhy(clk_khz, &phy);
}

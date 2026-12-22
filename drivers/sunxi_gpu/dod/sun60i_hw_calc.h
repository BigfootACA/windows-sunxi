#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "edid.h"

typedef struct {
    uint32_t pll_reg;      /* WRAP_PLL fields [22:16]=P0, [15:8]=N, [7:5]=lock/unlock, [1]=div2 */
    uint32_t sdm0;         /* WRAP_PLL_SDM0 (+0x28) */
    uint32_t sdm1;         /* WRAP_PLL_SDM1 (+0x2C) */
    uint32_t sdm2;         /* WRAP_PLL_SDM2 (+0x30) */
    uint32_t actual_khz;
} SUN60I_WRAPPER_PLL;

typedef struct {
    uint8_t reg;
    uint16_t val;
} SUN60I_PHY_PAIR;

typedef struct {
    SUN60I_PHY_PAIR regs[6]; /* 0x06, 0x10, 0x11 (MPLL), 0x19, 0x0E, 0x09 (drive) */
} SUN60I_SNPS_PHY;

#ifdef __cplusplus
extern "C" {
#endif

bool Sun60iCalcWrapperPll(uint32_t ref_hz, uint32_t pixel_clk_khz, SUN60I_WRAPPER_PLL *out);
bool Sun60iCalcSnpsPhy(uint32_t pixel_clk_khz, SUN60I_SNPS_PHY *out);
uint32_t Sun60iCalcTconStartDelay(uint32_t vtotal, uint32_t vactive);
bool Sun60iValidateMode(const DOD_TIMING *mode, uint32_t ref_hz);

#ifdef __cplusplus
}
#endif

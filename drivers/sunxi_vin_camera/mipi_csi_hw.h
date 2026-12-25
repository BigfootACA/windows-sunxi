/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "vin_hw.h"

/*
 * Allwinner A733 (sun60iw2) CSIC internal CCU, Combo MIPI D-PHY + Port, and
 * CSI Parser hardware programming.
 *
 * Register map cross-checked against radxa/allwinner-bsp (65cfe558):
 *   drivers/vin/vin-video/top_reg{_i.h,.c}
 *   drivers/vin/vin-mipi/combo_csi/combo_csi_reg{_i.h,.c}
 *   drivers/vin/vin-mipi/sunxi_mipi.c (MIPI_PING_CONFIG, CONFIG_ARCH_SUN60IW2)
 *   drivers/vin/vin-csi/parser_reg{_i.h,.c}
 *   drivers/vin/vin-csi/sunxi_csi.c
 */

/* Physical register bases on A733 (sun60iw2) */
#define CSIC_CCU_PHYS               0x05800000u
#define CSIC_CCU_WINDOW_MIN         0x01Cu
#define MIPI_COMBO_TOP_PHYS         0x05810000u
#define MIPI_COMBO_TOP_WINDOW_MIN   0x008u
#define MIPI_COMBO_PHY0_PHYS        0x05810100u
#define MIPI_COMBO_PHY_STRIDE       0x0100u
#define MIPI_COMBO_PHY_WINDOW_MIN   0x0F4u
#define MIPI_COMBO_PORT0_PHYS       0x05811000u
#define MIPI_COMBO_PORT_STRIDE      0x0400u
#define MIPI_COMBO_PORT_WINDOW_MIN  0x120u
#define CSI_PARSER0_PHYS            0x05820000u
#define CSI_PARSER_STRIDE           0x1000u
#define CSI_PARSER_WINDOW_MIN       0x050u

#define MIPI_COMBO_MAX              3u
#define CSI_PARSER_MAX              3u

/* MIPI CSI-2 Data Type codes */
#define MIPI_CSI2_DT_RAW8           0x2Au
#define MIPI_CSI2_DT_RAW10          0x2Bu
#define MIPI_CSI2_DT_RAW12          0x2Cu
#define MIPI_CSI2_DT_YUV422_8       0x1Eu
#define MIPI_CSI2_DT_RGB565         0x22u

typedef struct _SUNXI_MIPI_CSI_DIAG {
    uint32_t CsicTopEn;
    uint32_t CsicCcuMode;
    uint32_t CsicCcuParserClk;
    uint32_t CsicCcuPost0Clk;
    uint32_t MipiPhyCtl;
    uint32_t MipiPhyFreqCnt;
    uint32_t MipiPhyDbg0;
    uint32_t MipiPortCtl;
    uint32_t MipiPortIntPd;
    uint32_t MipiPortCurPh;
    uint32_t PrsEn;
    uint32_t PrsSignalSta;
    uint32_t PrsInputPara1;     /* [13:0] HT, [29:16] VT */
    uint32_t PrsInputPara3;     /* [13:0] X,  [29:16] Y  */
} SUNXI_MIPI_CSI_DIAG;

/* Enable CSIC internal CCU sub-clocks and CSIC_TOP bridge/master limits. */
void SunxiVinCsicEnable(
    const SUNXI_VIN_HW_IO *ccu,
    const SUNXI_VIN_HW_IO *top,
    uint32_t mipiId,
    uint32_t csiId,
    uint32_t dmaIndex);

/* Enable or disable the F2S0/S2F0 bridge channel clocks & enables required for ISP0. */
void SunxiVinCsicIspBridgeEnable(
    const SUNXI_VIN_HW_IO *ccu,
    const SUNXI_VIN_HW_IO *top,
    bool enable);

/* Configure and enable MIPI Combo PHY Top + PHY + Port (call while sensor is in LP-11). */
void SunxiMipiComboStart(
    const SUNXI_VIN_HW_IO *mipiTop,
    const SUNXI_VIN_HW_IO *mipiPhy,
    const SUNXI_VIN_HW_IO *mipiPort,
    uint32_t mipiId,
    uint32_t lanes,
    uint32_t mipiDt,
    uint32_t settleTime);

/* Disable MIPI Combo Port and PHY. */
void SunxiMipiComboStop(
    const SUNXI_VIN_HW_IO *mipiPhy,
    const SUNXI_VIN_HW_IO *mipiPort);

/* Configure and enable CSI Parser in MCSI mode (FMT_RAW / VCAP). */
void SunxiCsiParserStart(
    const SUNXI_VIN_HW_IO *csi,
    uint32_t width,
    uint32_t height,
    uint32_t prsInFmt,
    bool continuous);

/* Disable CSI Parser capture. */
void SunxiCsiParserStop(const SUNXI_VIN_HW_IO *csi);

/* Read diagnostic registers across CSIC CCU/TOP, MIPI Combo PHY/Port, and CSI Parser. */
void SunxiMipiCsiReadDiag(
    const SUNXI_VIN_HW_IO *ccu,
    const SUNXI_VIN_HW_IO *top,
    const SUNXI_VIN_HW_IO *mipiPhy,
    const SUNXI_VIN_HW_IO *mipiPort,
    const SUNXI_VIN_HW_IO *csi,
    SUNXI_MIPI_CSI_DIAG *out);

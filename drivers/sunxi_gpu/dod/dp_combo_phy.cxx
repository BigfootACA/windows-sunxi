/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dp_pipeline_internal.hxx"

namespace sunxi_dp_pipeline {

/* ComboPHY0 top offsets */
static constexpr ULONG kCombo0LinkCtrl0       = 0x000u;
static constexpr ULONG kCombo0LinkCtrl1       = 0x004u;
static constexpr ULONG kCombo0LinkCtrl2       = 0x008u;
static constexpr ULONG kCombo0LinkCtrl3       = 0x00Cu;
static constexpr ULONG kCombo0LinkStatus0     = 0x900u;
static constexpr ULONG kCombo0TypecDirBit     = (1u << 12);

struct PmaRegPair {
    USHORT addr;
    USHORT val;
};

/* Common Cadence Torrent ComboPHY0 26 MHz refclk setup for pure 4-lane DP. */
static const PmaRegPair kPureDpCommon[] = {
    {0x0022u, 0x001Au}, {0x002Au, 0x0034u}, {0x002Cu, 0x00DAu},
    {0x0032u, 0x0034u}, {0x0034u, 0x00DAu}, {0x0064u, 0x0082u},
    {0x0065u, 0x0082u}, {0x0074u, 0x001Au}, {0x0104u, 0x0020u},
    {0x0105u, 0x0007u}, {0x010Cu, 0x0020u}, {0x010Du, 0x0007u},
    {0x0114u, 0x030Cu}, {0x0115u, 0x0007u}, {0x0124u, 0x0007u},
    {0x0125u, 0x0003u}, {0x0126u, 0x000Fu}, {0x0128u, 0x0132u},
    {0x8044u, 0x001Au}, {0x8244u, 0x001Au}, {0x8444u, 0x001Au}, {0x8644u, 0x001Au},
    {0x8045u, 0x0082u}, {0x8245u, 0x0082u}, {0x8445u, 0x0082u}, {0x8645u, 0x0082u},
    {0x804Cu, 0x001Au}, {0x824Cu, 0x001Au}, {0x844Cu, 0x001Au}, {0x864Cu, 0x001Au},
    {0x804Du, 0x0082u}, {0x824Du, 0x0082u}, {0x844Du, 0x0082u}, {0x864Du, 0x0082u},
    {0x4123u, 0x0A28u}, {0x4323u, 0x0A28u}, {0x4523u, 0x0A28u}, {0x4723u, 0x0A28u},
    /* VCO calibration & PLL lock detect */
    {0x00C4u, 0x0104u}, {0x00C5u, 0x0005u}, {0x00C6u, 0x0337u}, {0x00C8u, 0x0335u}, {0x00C2u, 0x0003u},
    {0x0084u, 0x0104u}, {0x0085u, 0x0005u}, {0x0086u, 0x0337u}, {0x0088u, 0x0335u}, {0x0082u, 0x0003u},
    {0x00DCu, 0x00CFu}, {0x00DEu, 0x00CEu}, {0x00DFu, 0x0005u},
    {0x009Cu, 0x00CFu}, {0x009Eu, 0x00CEu}, {0x009Fu, 0x0005u},
    /* DP lane map & ISO PLL control */
    {0xC010u, 0x51D9u}, {0xC011u, 0x0100u},
    {0xE003u, 0x0003u}, {0xE005u, 0x000Bu}, {0xE006u, 0x2224u},
    /* TX PSC A0/A2 */
    {0x4100u, 0x00FBu}, {0x4300u, 0x00FBu}, {0x4500u, 0x00FBu}, {0x4700u, 0x00FBu},
    {0x4102u, 0x04AAu}, {0x4302u, 0x04AAu}, {0x4502u, 0x04AAu}, {0x4702u, 0x04AAu},
    /* RX disabled for pure DP TX */
    {0x8000u, 0x0000u}, {0x8200u, 0x0000u}, {0x8400u, 0x0000u}, {0x8600u, 0x0000u},
    {0x8002u, 0x0000u}, {0x8202u, 0x0000u}, {0x8402u, 0x0000u}, {0x8602u, 0x0000u},
    {0x8203u, 0x0000u}, {0x8403u, 0x0000u}, {0x8603u, 0x0000u},
    {0x8006u, 0x0000u}, {0x8206u, 0x0000u}, {0x8406u, 0x0000u}, {0x8606u, 0x0000u},
    {0x8108u, 0x0000u}, {0x8308u, 0x0000u}, {0x8508u, 0x0000u}, {0x8708u, 0x0000u},
    {0x8110u, 0x0000u}, {0x8310u, 0x0000u}, {0x8510u, 0x0000u}, {0x8710u, 0x0000u},
    {0x8118u, 0x0000u}, {0x8318u, 0x0000u}, {0x8518u, 0x0000u}, {0x8718u, 0x0000u},
    /* TX bidi, TXCC, DRV defaults, pull res cal */
    {0x40EAu, 0x000Fu}, {0x42EAu, 0x000Fu}, {0x44EAu, 0x000Fu}, {0x46EAu, 0x000Fu},
    {0x4040u, 0x08A4u}, {0x4240u, 0x08A4u}, {0x4440u, 0x08A4u}, {0x4640u, 0x08A4u},
    {0x40C6u, 0x0003u}, {0x42C6u, 0x0003u}, {0x44C6u, 0x0003u}, {0x46C6u, 0x0003u},
    {0x4050u, 0x002Au}, {0x4250u, 0x002Au}, {0x4450u, 0x002Au}, {0x4650u, 0x002Au},
    {0x404Cu, 0x0000u}, {0x424Cu, 0x0000u}, {0x444Cu, 0x0000u}, {0x464Cu, 0x0000u},
    {0x0103u, 0x007Fu}, {0x010Bu, 0x007Fu},
};

VOID AuxPhyPowerOn(SUNXI_DP_HW *dp)
{
    if (!dp->AuxHpd) return;
    DelayUs(10000u);
    SetBits32(dp->AuxHpd, 0x00u, 24u, 4u, 0x3u);
    SetBits32(dp->AuxHpd, 0x00u, 20u, 2u, 0x3u);
    SetBits32(dp->AuxHpd, 0x00u, 16u, 2u, 0x3u);
    SetBits32(dp->AuxHpd, 0x00u, 12u, 2u, 0x1u);
    SetBits32(dp->AuxHpd, 0x00u,  8u, 1u, 0x1u);

    SetBits32(dp->AuxHpd, 0x04u, 28u, 1u, 0x0u);
    SetBits32(dp->AuxHpd, 0x04u, 24u, 1u, 0x0u);
    SetBits32(dp->AuxHpd, 0x04u, 16u, 1u, 0x1u);
    SetBits32(dp->AuxHpd, 0x04u,  8u, 5u, 0xEu);
    SetBits32(dp->AuxHpd, 0x04u,  0u, 5u, 0xDu);

    Wr32(dp->AuxHpd, 0x08u, 0u);
    SetBits32(dp->AuxHpd, 0x00u, 4u, 1u, 0x1u);
    SetBits32(dp->AuxHpd, 0x00u, 5u, 1u, 0x1u);
    SetBits32(dp->AuxHpd, 0x00u, 0u, 1u, 0x1u);
}

VOID Combo0ApplyLaneRemapAndInvert(SUNXI_DP_HW *dp)
{
    if (dp->SerdesTop2) {
        ULONG val = DpCombo0BuildLaneRemapReg(dp->LaneRemap, dp->Reverse);
        Wr32(dp->SerdesTop2, 0xC24u, val);
    }
    if (dp->Combo0Pma) {
        for (ULONG i = 0u; i < 4u; ++i) {
            ULONG word = 0xF000u + (i * 0x100u);
            USHORT v = PmaRd(dp->Combo0Pma, word);
            if (dp->LaneInvert[i]) v |= (1u << 8);
            else                   v &= static_cast<USHORT>(~(1u << 8));
            PmaWr(dp->Combo0Pma, word, v);
        }
    }
}

static NTSTATUS Combo0PhyReset(SUNXI_DP_HW *dp, bool deassert)
{
    if (!dp->Combo0Top || !dp->SerdesTop2) return STATUS_SUCCESS;

    if (!deassert) {
        Wr32(dp->Combo0Top, kCombo0LinkCtrl0, 0u);
        Wr32(dp->SerdesTop2, 0x04u, 0u);
        Wr32(dp->Combo0Top, kCombo0LinkCtrl3, 0u);
        DelayUs(1000u);
        return STATUS_SUCCESS;
    }

    SetBits32(dp->Combo0Top, kCombo0LinkCtrl2, 0u, 2u, 0u); /* clear IDDQ */
    Wr32(dp->Combo0Top, kCombo0LinkCtrl0, 0x000u);
    Wr32(dp->Combo0Top, kCombo0LinkCtrl0, 0x001u);
    DelayUs(1000u);
    Wr32(dp->Combo0Top, kCombo0LinkCtrl0, 0x101u);
    DelayUs(1000u);
    Wr32(dp->Combo0Top, kCombo0LinkCtrl0, 0x131u);
    DelayUs(1000u);

    ULONG ctrl0 = Rd32(dp->Combo0Top, kCombo0LinkCtrl0);
    if (dp->Reverse) ctrl0 |= kCombo0TypecDirBit;
    else             ctrl0 &= ~kCombo0TypecDirBit;
    Wr32(dp->Combo0Top, kCombo0LinkCtrl0, ctrl0);
    DelayUs(1000u);

    /* Wait PMA_CMN_READY (bit 0) */
    bool ok = false;
    for (ULONG t = 0u; t < 1000u; ++t) {
        if ((Rd32(dp->Combo0Top, kCombo0LinkStatus0) & 0x01u) != 0u) {
            ok = true;
            break;
        }
        DelayUs(5u);
    }
    if (!ok) return STATUS_IO_TIMEOUT;

    SetBits32(dp->SerdesTop2, 0x04u, 0u, 1u, 1u);
    SetBits32(dp->SerdesTop2, 0x04u, 4u, 4u, 0xFu);
    SetBits32(dp->SerdesTop2, 0x04u, 8u, 4u, 0xFu);

    SetBits32(dp->Combo0Top, kCombo0LinkCtrl3, 0u, 1u, 1u);
    ok = false;
    for (ULONG t = 0u; t < 1000u; ++t) {
        if ((Rd32(dp->Combo0Top, kCombo0LinkStatus0) & (1u << 4)) != 0u) {
            ok = true;
            break;
        }
        DelayUs(5u);
    }
    if (!ok) return STATUS_IO_TIMEOUT;

    DelayUs(1000u);
    SetBits32(dp->Combo0Top, kCombo0LinkCtrl3, 4u, 6u, 1u);
    ok = false;
    for (ULONG t = 0u; t < 20000u; ++t) {
        if (((Rd32(dp->Combo0Top, kCombo0LinkStatus0) >> 8) & 0x3Fu) != 0u) {
            ok = true;
            break;
        }
        DelayUs(5u);
    }
    return ok ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

/* Configure Cadence ComboPHY0 for USB3 + 2-lane DP concurrent mode (Type-C Pin D/F). */
static NTSTATUS Combo0ConfigureUsbDp(SUNXI_DP_HW *dp)
{
    if (!dp->Combo0Top || !dp->Combo0Pma) return STATUS_SUCCESS;
    PUCHAR pma = dp->Combo0Pma;

    SetBits32(dp->Combo0Top, kCombo0LinkCtrl2, 0u, 2u, 0u);
    PmaWr(pma, 0xE005u, 0x0003u);
    PmaWr(pma, 0xE006u, 0x1124u);

    Wr32(dp->Combo0Top, kCombo0LinkCtrl1, 0x01100001u);
    for (ULONG i = 0u; i < 38u; ++i) {
        PmaWr(pma, kPureDpCommon[i].addr, kPureDpCommon[i].val);
    }
    PmaWr(pma, 0x01A1u, 0x8600u);
    PmaWr(pma, 0x01C1u, 0x0701u);

    /* Route 2 lanes to USB3 (PLL0) and 2 lanes to DP (PLL1) based on orientation. */
    const ULONG usbBase0 = dp->Reverse ? 0x4400u : 0x4000u;
    const ULONG usbBase1 = dp->Reverse ? 0x4600u : 0x4200u;
    const ULONG dpBase0  = dp->Reverse ? 0x4000u : 0x4400u;
    const ULONG dpBase1  = dp->Reverse ? 0x4200u : 0x4600u;

    PmaWr(pma, usbBase0 + 0xE6u, 0x0000u);
    PmaWr(pma, usbBase1 + 0xE6u, 0x0000u);
    PmaWr(pma, usbBase0 + 0xE7u, 0x0001u);
    PmaWr(pma, usbBase1 + 0xE7u, 0x0001u);
    PmaWr(pma, usbBase0 + 0xE5u, 0x0041u);
    PmaWr(pma, usbBase1 + 0xE5u, 0x0041u);

    PmaWr(pma, dpBase0 + 0xE6u, 0x0001u);
    PmaWr(pma, dpBase1 + 0xE6u, 0x0001u);
    PmaWr(pma, dpBase0 + 0xE7u, 0x0001u);
    PmaWr(pma, dpBase1 + 0xE7u, 0x0001u);
    PmaWr(pma, dpBase0 + 0xE5u, 0x0019u);
    PmaWr(pma, dpBase1 + 0xE5u, 0x0019u);

    /* Dual PLL0 (USB3) + PLL1 (DP 2.7G/5.4G base) */
    static const PmaRegPair kDualPll[] = {
        {0x0094u, 0x0004u}, {0x00D4u, 0x0004u}, {0x01A4u, 0x0509u}, {0x01C4u, 0x0509u},
        {0x01A5u, 0x0F00u}, {0x01C5u, 0x0F00u}, {0x01A6u, 0x0F08u}, {0x01C6u, 0x0F08u},
        {0x0090u, 0x0180u}, {0x00D0u, 0x019Fu}, {0x0091u, 0x9D8Au}, {0x00D1u, 0x6276u},
        {0x0092u, 0x0002u}, {0x00D2u, 0x0002u}, {0x0093u, 0x0102u}, {0x00D3u, 0x0116u},
        {0x01A0u, 0x0002u}, {0x01C0u, 0x0002u}, {0x0098u, 0x0001u},
        {0x0099u, 0x045Fu}, {0x00D9u, 0x04C4u}, {0x009Au, 0x006Bu}, {0x00DAu, 0x006Au},
        {0x009Bu, 0x0004u}, {0x00DBu, 0x0004u},
        {0x0084u, 0x0104u}, {0x00C4u, 0x0104u}, {0x0085u, 0x0005u}, {0x00C5u, 0x0005u},
        {0x0086u, 0x0337u}, {0x00C6u, 0x0337u}, {0x0088u, 0x0335u}, {0x00C8u, 0x0335u},
        {0x0082u, 0x0003u}, {0x00C2u, 0x0003u},
        {0x009Cu, 0x00CFu}, {0x00DCu, 0x00CFu}, {0x009Eu, 0x00CEu}, {0x00DEu, 0x00CEu},
        {0x009Fu, 0x0005u}, {0x00DFu, 0x0005u},
        {0xC010u, 0x5100u}, {0xC011u, 0x0100u}, {0xC018u, 0x0A0Au},
        {0xC01Au, 0x1000u}, {0xC01Bu, 0x0010u}, {0x0041u, 0x8200u}, {0x0047u, 0x8200u},
        {0xE005u, 0x000Bu}, {0xE006u, 0x2224u},
        {0x0103u, 0x007Fu}, {0x010Bu, 0x007Fu},
    };
    for (ULONG i = 0u; i < RTL_NUMBER_OF(kDualPll); ++i) {
        PmaWr(pma, kDualPll[i].addr, kDualPll[i].val);
    }
    PmaWr(pma, 0x00D8u, dp->SscEnable ? 0x0001u : 0x0002u);

    /* Configure DP lanes TX PSC / bidi / TXCC / DRV */
    for (ULONG k = 0u; k < 2u; ++k) {
        ULONG b = (k == 0u) ? dpBase0 : dpBase1;
        PmaWr(pma, b + 0x100u, 0x00FBu);
        PmaWr(pma, b + 0x102u, 0x04AAu);
        PmaWr(pma, b + 0x103u, 0x04AAu);
        PmaWr(pma, b + 0x0EAu, 0x000Fu);
        PmaWr(pma, b + 0x040u, 0x08A4u);
        PmaWr(pma, b + 0x0C6u, 0x0003u);
        PmaWr(pma, b + 0x050u, 0x002Au);
        PmaWr(pma, b + 0x04Cu, 0x0000u);
    }

    ULONG ctrl0 = Rd32(dp->Combo0Top, kCombo0LinkCtrl0);
    if (dp->Reverse) ctrl0 |= kCombo0TypecDirBit;
    else             ctrl0 &= ~kCombo0TypecDirBit;
    Wr32(dp->Combo0Top, kCombo0LinkCtrl0, ctrl0);
    return STATUS_SUCCESS;
}

NTSTATUS Combo0ConfigureRateAndLanes(SUNXI_DP_HW *dp, ULONG rateMbps, ULONG lanes)
{
    if (!dp->Combo0Top || !dp->Combo0Pma) {
        dp->CurrentLinkRateMbps = rateMbps;
        return STATUS_SUCCESS;
    }
    PUCHAR pma = dp->Combo0Pma;

    if (dp->UsbDpState) {
        /* Dynamic rate switch for USB3+DP concurrent mode (2.7G or 5.4G only). */
        const USHORT pllDiv = (rateMbps == DP_LINK_RATE_HBR2_MBPS) ? 0x0601u :
                              (rateMbps == DP_LINK_RATE_HBR_MBPS)  ? 0x0701u : 0u;
        if (pllDiv == 0u) return STATUS_NOT_SUPPORTED;
        const USHORT laneDiv = (rateMbps == DP_LINK_RATE_HBR2_MBPS) ? 0x0000u : 0x0001u;
        PmaWr(pma, 0x01C1u, pllDiv);
        if (dp->Reverse) {
            PmaWr(pma, 0x40E7u, laneDiv);
            PmaWr(pma, 0x42E7u, laneDiv);
        } else {
            PmaWr(pma, 0x44E7u, laneDiv);
            PmaWr(pma, 0x46E7u, laneDiv);
        }
        PmaWr(pma, 0x4011u, 0x0100u);
        dp->CurrentLinkRateMbps = rateMbps;
        return STATUS_SUCCESS;
    }

    /* Pure 4-lane DP PHY reconfiguration. */
    Combo0PhyReset(dp, false);
    SetBits32(dp->Combo0Top, kCombo0LinkCtrl2, 0u, 2u, 0u);
    Wr32(dp->Combo0Top, kCombo0LinkCtrl1, 0x01100001u);

    for (ULONG i = 0u; i < RTL_NUMBER_OF(kPureDpCommon); ++i) {
        PmaWr(pma, kPureDpCommon[i].addr, kPureDpCommon[i].val);
    }

    if (rateMbps == DP_LINK_RATE_RBR_MBPS) {
        PmaWr(pma, 0x4140u, 0x0801u);
        PmaWr(pma, 0x4340u, 0x0801u);
        PmaWr(pma, 0x4540u, 0x0801u);
        PmaWr(pma, 0x4740u, 0x0801u);
    }

    /* SSC & PLL1 parameters per link rate */
    PmaWr(pma, 0x00D8u, dp->SscEnable ? 0x0001u : 0x0002u);
    PmaWr(pma, 0x00D9u, (rateMbps == DP_LINK_RATE_RBR_MBPS) ? 0x044Au : 0x045Fu);
    PmaWr(pma, 0x00DAu, 0x006Au);
    PmaWr(pma, 0x00DBu, 0x0004u);
    PmaWr(pma, 0x0098u, 0x0001u);
    PmaWr(pma, 0x009Au, 0x006Bu);
    PmaWr(pma, 0x009Bu, 0x0004u);

    PmaWr(pma, 0x00D4u, 0x0004u);
    PmaWr(pma, 0x01C4u, 0x0509u);
    PmaWr(pma, 0x01C5u, 0x0F00u);
    PmaWr(pma, 0x01C6u, 0x0F08u);
    PmaWr(pma, 0x01C0u, 0x0002u);
    PmaWr(pma, 0x004Bu, 0x0000u);

    USHORT pll1Clk0 = 0x0701u;
    USHORT laneDiv  = 0x0001u;
    if (rateMbps == DP_LINK_RATE_RBR_MBPS) {
        PmaWr(pma, 0x00D0u, 0x0175u);
        PmaWr(pma, 0x00D1u, 0xD89Eu);
        PmaWr(pma, 0x00D2u, 0x0002u);
        PmaWr(pma, 0x00D3u, 0x00FAu);
        pll1Clk0 = 0x0F01u;
        laneDiv  = 0x0002u;
    } else if (rateMbps == DP_LINK_RATE_HBR_MBPS) {
        PmaWr(pma, 0x00D0u, 0x019Fu);
        PmaWr(pma, 0x00D1u, 0x6276u);
        PmaWr(pma, 0x00D2u, 0x0002u);
        PmaWr(pma, 0x00D3u, 0x0116u);
        pll1Clk0 = 0x0701u;
        laneDiv  = 0x0001u;
    } else if (rateMbps == DP_LINK_RATE_HBR2_MBPS) {
        PmaWr(pma, 0x00D0u, 0x019Fu);
        PmaWr(pma, 0x00D1u, 0x6276u);
        PmaWr(pma, 0x00D2u, 0x0002u);
        PmaWr(pma, 0x00D3u, 0x0116u);
        pll1Clk0 = 0x0601u;
        laneDiv  = 0x0000u;
    } else {
        return STATUS_NOT_SUPPORTED;
    }
    PmaWr(pma, 0x01C1u, pll1Clk0);

    for (ULONG lane = 0u; lane < 4u; ++lane) {
        ULONG off = lane * 0x200u;
        PmaWr(pma, 0x40E6u + off, 0x0001u);
        PmaWr(pma, 0x40E7u + off, laneDiv);
        PmaWr(pma, 0x40E5u + off, 0x0019u);
    }
    PmaWr(pma, 0xE006u, 0x2224u);

    /* PLL0 baseline config */
    PmaWr(pma, 0x01A1u, 0x8600u);
    PmaWr(pma, 0x0094u, 0x0004u);
    PmaWr(pma, 0x01A4u, 0x0509u);
    PmaWr(pma, 0x01A5u, 0x0F00u);
    PmaWr(pma, 0x01A6u, 0x0F08u);
    PmaWr(pma, 0x0090u, 0x0180u);
    PmaWr(pma, 0x0091u, 0x9DBAu);
    PmaWr(pma, 0x0092u, 0x0002u);
    PmaWr(pma, 0x0093u, 0x0102u);
    PmaWr(pma, 0x01A0u, 0x0002u);

    USHORT laneMask = (lanes == 1u) ? 0x010Eu : ((lanes == 2u) ? 0x010Cu : 0x0100u);
    PmaWr(pma, 0x4011u, laneMask);

    Combo0ApplyLaneRemapAndInvert(dp);
    NTSTATUS s = Combo0PhyReset(dp, true);
    if (NT_SUCCESS(s)) {
        dp->CurrentLinkRateMbps = rateMbps;
    }
    return s;
}

VOID Combo0SetSwingPre(SUNXI_DP_HW *dp, ULONG lanes, const UCHAR sw[4], const UCHAR pre[4])
{
    if (!dp->Combo0Pma) return;
    PUCHAR pma = dp->Combo0Pma;

    for (ULONG i = 0u; i < lanes; ++i) {
        ULONG phys = DpCombo0PhysicalLane(i, dp->UsbDpState, dp->Reverse, dp->TypecRemap);
        PmaWr(pma, 0x41E7u + phys * 0x200u, 0x0001u);
    }
    DelayUs(10u);
    for (ULONG i = 0u; i < lanes; ++i) {
        ULONG phys = DpCombo0PhysicalLane(i, dp->UsbDpState, dp->Reverse, dp->TypecRemap);
        PmaWr(pma, 0x4040u + phys * 0x200u, 0x08A4u);

        DP_PHY_DRIVE_PARAMS drv = {};
        if (DpCombo0GetDriveParams(dp->CurrentLinkRateMbps, i, sw[i], pre[i], &drv)) {
            ULONG byteOff = phys * 0x400u;
            Wr16(pma, 0x818Cu + byteOff, drv.txdrv);
            Wr16(pma, 0x80A0u + byteOff, drv.mgnfs);
            Wr16(pma, 0x8098u + byteOff, drv.cpost);
        }
    }
    DelayUs(10u);
    for (ULONG i = 0u; i < lanes; ++i) {
        ULONG phys = DpCombo0PhysicalLane(i, dp->UsbDpState, dp->Reverse, dp->TypecRemap);
        PmaWr(pma, 0x41E7u + phys * 0x200u, 0x0000u);
    }
}

} // namespace sunxi_dp_pipeline

NTSTATUS DpHwApplyAltMode(SUNXI_DP_HW *dp, ULONG pinAssignment, ULONG orientation)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped) return STATUS_DEVICE_NOT_READY;
    DP_ALT_MODE_DECODED dec = DpAltDecode(pinAssignment, orientation);
    dp->Reverse = dec.reverse;

    if (!dec.active) {
        if (dp->Edp) SetBits32(dp->Edp, kTrVideoStreamEn, 0u, 1u, 0u);
        dp->UsbDpState = false;
        dp->LinkTrained = false;
        dp->SinkCapsValid = false;
        return STATUS_SUCCESS;
    }

    dp->UsbDpState = dec.usb_dp_concurrent;
    if (dp->UsbDpState) {
        Combo0PhyReset(dp, false);
        Combo0ConfigureUsbDp(dp);
        Combo0ApplyLaneRemapAndInvert(dp);
        return Combo0PhyReset(dp, true);
    }

    if (dp->Combo0Top) {
        ULONG ctrl0 = Rd32(dp->Combo0Top, kCombo0LinkCtrl0);
        if (dp->Reverse) ctrl0 |= kCombo0TypecDirBit;
        else             ctrl0 &= ~kCombo0TypecDirBit;
        Wr32(dp->Combo0Top, kCombo0LinkCtrl0, ctrl0);
    }
    return STATUS_SUCCESS;
}

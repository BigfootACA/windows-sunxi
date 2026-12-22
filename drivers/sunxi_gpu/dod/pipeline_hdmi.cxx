/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pipeline_internal.hxx"

namespace sunxi_pipeline {

/* TCON-TV0 offsets */
static constexpr ULONG kTvGctl    = 0x00;
static constexpr ULONG kTvInt     = 0x04;
static constexpr ULONG kTvSrc     = 0x40;
static constexpr ULONG kTvIoPol   = 0x88;
static constexpr ULONG kTvIoTri   = 0x8C;
static constexpr ULONG kTvCtl     = 0x90;
static constexpr ULONG kTvBasic1  = 0x98;
static constexpr ULONG kTvBasic2  = 0x9C;
static constexpr ULONG kTvBasic3  = 0xA0;
static constexpr ULONG kTvBasic4  = 0xA4;
static constexpr ULONG kTvBasic5  = 0xA8;
static constexpr ULONG kTvDebug   = 0xFC;

/* DW HDMI TX byte registers */
static constexpr ULONG kIhI2cmPhyStat0   = 0x0108;
static constexpr ULONG kIhMute           = 0x01FF;
static constexpr ULONG kTxInvid0         = 0x0200;
static constexpr ULONG kTxInstuffing     = 0x0201;
static constexpr ULONG kTxGydata0        = 0x0202;
static constexpr ULONG kVpPrCd           = 0x0801;
static constexpr ULONG kVpStuff          = 0x0802;
static constexpr ULONG kVpRemap          = 0x0803;
static constexpr ULONG kVpConf           = 0x0804;
static constexpr ULONG kFcInvidconf      = 0x1000;
static constexpr ULONG kFcInhactv0       = 0x1001;
static constexpr ULONG kFcInhblank0      = 0x1003;
static constexpr ULONG kFcInvactv0       = 0x1005;
static constexpr ULONG kFcInvblank       = 0x1007;
static constexpr ULONG kFcHsyncindelay0  = 0x1008;
static constexpr ULONG kFcHsyncinwidth0  = 0x100A;
static constexpr ULONG kFcVsyncindelay   = 0x100C;
static constexpr ULONG kFcVsyncinwidth   = 0x100D;
static constexpr ULONG kFcCtrldur        = 0x1011;
static constexpr ULONG kFcExctrldur      = 0x1012;
static constexpr ULONG kFcExctrlspac     = 0x1013;
static constexpr ULONG kFcCh0pream       = 0x1014;
static constexpr ULONG kFcCh1pream       = 0x1015;
static constexpr ULONG kFcCh2pream       = 0x1016;
static constexpr ULONG kFcGcp            = 0x1018;
static constexpr ULONG kFcAviconf0       = 0x1019;
static constexpr ULONG kFcAviconf1       = 0x101A;
static constexpr ULONG kFcAviconf2       = 0x101B;
static constexpr ULONG kFcAvivid         = 0x101C;
static constexpr ULONG kFcVsdpayload     = 0x10B3;
static constexpr ULONG kFcDatauto3       = 0x10B7;
static constexpr ULONG kFcPrconf         = 0x10E0;
static constexpr ULONG kFcScramblerCtrl  = 0x10E1;
static constexpr ULONG kFcDrmUp          = 0x1167;
static constexpr ULONG kFcDrmHb0         = 0x1168;
static constexpr ULONG kFcDrmHb1         = 0x1169;
static constexpr ULONG kFcDrmPb0         = 0x116A;
static constexpr ULONG kFcDbgForce       = 0x1200;
static constexpr ULONG kFcDbgTmds0       = 0x1219;
static constexpr ULONG kPhyConf0         = 0x3000;
static constexpr ULONG kPhyStat0         = 0x3004;
static constexpr ULONG kPhyI2cmSlave     = 0x3020;
static constexpr ULONG kPhyI2cmAddress   = 0x3021;
static constexpr ULONG kPhyI2cmDatao1    = 0x3022;
static constexpr ULONG kPhyI2cmDatao0    = 0x3023;
static constexpr ULONG kPhyI2cmOp        = 0x3026;
static constexpr ULONG kJtagPhyConfig    = 0x3034;
static constexpr ULONG kMcClkdis         = 0x4001;
static constexpr ULONG kMcSwrstzreq      = 0x4002;
static constexpr ULONG kMcFlowctrl       = 0x4004;
static constexpr ULONG kMcPhyrstz        = 0x4005;

/* HDMI PHY wrapper (32-bit registers at HDMI + 0xE0000) */
static constexpr ULONG kWrapBase       = 0xE0000;
static constexpr ULONG kWrapPll        = kWrapBase + 0x20;
static constexpr ULONG kWrapClk        = kWrapBase + 0x24;
static constexpr ULONG kWrapPllSdm0    = kWrapBase + 0x28;
static constexpr ULONG kWrapPllSdm1    = kWrapBase + 0x2C;
static constexpr ULONG kWrapPllSdm2    = kWrapBase + 0x30;
static constexpr ULONG kWrapPllStatus  = kWrapBase + 0x40;

static constexpr ULONG kWrapPllFields  = 0x007FFFE2u;
static constexpr ULONG kWrapPllEn      = 1u << 31;
static constexpr ULONG kWrapPllLdoEn   = 1u << 30;
static constexpr ULONG kWrapPllLockEn  = 1u << 29;
static constexpr ULONG kWrapPllOutGate = 1u << 27;
static constexpr ULONG kWrapClkLvlShft = 1u << 7;
static constexpr ULONG kWrapClkCcuSel  = 1u << 8;

static constexpr UCHAR kConf0EnHpdRxSense = 1u << 2;
static constexpr UCHAR kConf0TxPwrOn      = 1u << 3;
static constexpr UCHAR kConf0Pddq         = 1u << 4;
static constexpr UCHAR kConf0Svsret       = 1u << 5;
static constexpr UCHAR kConf0EnTmds       = 1u << 6;
static constexpr UCHAR kConf0Pdz          = 1u << 7;

static inline VOID SetAvMute(PUCHAR hdmi, bool mute)
{
    Mod8(hdmi, kFcGcp, 0x03u, mute ? 0x02u : 0x01u);
}

static NTSTATUS PhyI2cWrite(PUCHAR hdmi, UCHAR reg, USHORT value)
{
    Wr8(hdmi, kIhI2cmPhyStat0, 0xFFu);
    Wr8(hdmi, kPhyI2cmAddress, reg);
    Wr8(hdmi, kPhyI2cmDatao1, static_cast<UCHAR>(value >> 8));
    Wr8(hdmi, kPhyI2cmDatao0, static_cast<UCHAR>(value & 0xFFu));
    Wr8(hdmi, kPhyI2cmOp, 0x10u);

    /*
     * PHY I2C write completes in ~40-80 us. Never call KeDelayExecutionThread
     * inside a 5 ms loop: a default 15.6 ms system timer tick would sleep past
     * the deadline before reading kIhI2cmPhyStat0 a second time.
     */
    const ULONGLONG start = KeQueryInterruptTime();
    for (ULONG iter = 0u; iter < 500u; ++iter) {
        UCHAR st = Rd8(hdmi, kIhI2cmPhyStat0) & 0x03u;
        if (st != 0u) {
            Wr8(hdmi, kIhI2cmPhyStat0, st);
            return (st == 0x02u) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
        }
        if (KeQueryInterruptTime() - start >= 50000ULL) break; /* 5 ms */
        KeStallExecutionProcessor(10u);
    }
    UCHAR st = Rd8(hdmi, kIhI2cmPhyStat0) & 0x03u;
    if (st != 0u) {
        Wr8(hdmi, kIhI2cmPhyStat0, st);
        return (st == 0x02u) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_IO_TIMEOUT;
}

static VOID ProgramTconTv0(PUCHAR tv, const DOD_TIMING *mode)
{
    const ULONG htotal = mode->width + mode->hfront + mode->hsync + mode->hback;
    const ULONG vtotal = mode->height + mode->vfront + mode->vsync + mode->vback;
    const ULONG startDelay = Sun60iCalcTconStartDelay(vtotal, mode->height);

    Wr32(tv, kTvCtl, 0u);
    Wr32(tv, kTvInt, 0u);
    Wr32(tv, kTvGctl, 1u << 31);

    Wr32(tv, kTvBasic1, (vtotal * 2u) | ((mode->vic == 39u) ? (1u << 31) : 0u));
    Wr32(tv, kTvBasic2, ((mode->width - 1u) << 16) | (mode->height - 1u));
    Wr32(tv, kTvBasic3, ((htotal - 1u) << 16) | (mode->hsync + mode->hback - 1u));
    Wr32(tv, kTvBasic4, ((vtotal * 2u) << 16) | (mode->vsync + mode->vback - 1u));
    Wr32(tv, kTvBasic5, ((mode->hsync - 1u) << 16) | (mode->vsync - 1u));
    Wr32(tv, kTvIoPol,
        (1u << 26) |
        ((mode->flags & DOD_TIMING_HSYNC_POS) ? (1u << 25) : 0u) |
        ((mode->flags & DOD_TIMING_VSYNC_POS) ? (1u << 24) : 0u));
    Wr32(tv, kTvIoTri, 0x0FFFFFFFu);
    Wr32(tv, kTvSrc, 0u);

    Wr32(tv, kTvCtl, startDelay << 4);
    Wr32(tv, kTvCtl, (1u << 31) | (startDelay << 4));
}

static VOID ProgramDwHdmi(PUCHAR hdmi, const DOD_TIMING *mode, bool isHdmi)
{
    const USHORT hblank = static_cast<USHORT>(mode->hfront + mode->hsync + mode->hback);
    const UCHAR vblank = static_cast<UCHAR>(mode->vfront + mode->vsync + mode->vback);
    const UCHAR conf = static_cast<UCHAR>(
        (1u << 4) | /* DE active high */
        (isHdmi ? (1u << 3) : 0u) |
        ((mode->flags & DOD_TIMING_VSYNC_POS) ? (1u << 6) : 0u) |
        ((mode->flags & DOD_TIMING_HSYNC_POS) ? (1u << 5) : 0u));

    /* Preserve global interrupt mute; never disturb DDC I2CM registers. */
    Wr8(hdmi, kIhMute, 0x03u);

    Wr8(hdmi, kFcInvidconf, conf);
    Wr16Pair(hdmi, kFcInhactv0, static_cast<USHORT>(mode->width));
    Wr16Pair(hdmi, kFcInhblank0, hblank);
    Wr16Pair(hdmi, kFcInvactv0, static_cast<USHORT>(mode->height));
    Wr8(hdmi, kFcInvblank, vblank);
    Wr16Pair(hdmi, kFcHsyncindelay0, static_cast<USHORT>(mode->hfront));
    Wr16Pair(hdmi, kFcHsyncinwidth0, static_cast<USHORT>(mode->hsync));
    Wr8(hdmi, kFcVsyncindelay, static_cast<UCHAR>(mode->vfront));
    Wr8(hdmi, kFcVsyncinwidth, static_cast<UCHAR>(mode->vsync));
    Wr8(hdmi, kFcCtrldur, 12u);
    Wr8(hdmi, kFcExctrldur, 32u);
    Wr8(hdmi, kFcExctrlspac, 1u);
    Wr8(hdmi, kFcCh0pream, 0x0Bu);
    Wr8(hdmi, kFcCh1pream, 0x16u);
    Wr8(hdmi, kFcCh2pream, 0x21u);
    Wr8(hdmi, kFcPrconf, 0x10u);

    /* 24-bit RGB straight through, no pixel repetition, no CSC. */
    Wr8(hdmi, kVpPrCd, 0x40u);
    Wr8(hdmi, kVpStuff, 0x07u);
    Wr8(hdmi, kVpRemap, 0x00u);
    Wr8(hdmi, kVpConf, 0x47u);
    Wr8(hdmi, kMcFlowctrl, 0x00u);
    Wr8(hdmi, kTxInvid0, 0x01u);
    Wr8(hdmi, kTxInstuffing, 0x07u);
    for (ULONG r = kTxGydata0; r <= kTxGydata0 + 5u; ++r) {
        Wr8(hdmi, r, 0u);
    }

    if (isHdmi) {
        Wr8(hdmi, kFcVsdpayload, 0u);
        Wr8(hdmi, kFcAviconf0, 0x40u);
        Wr8(hdmi, kFcAviconf1, 0xA8u);
        Wr8(hdmi, kFcAviconf2, 0x08u);
        Wr8(hdmi, kFcAvivid, static_cast<UCHAR>(mode->vic));
        Mod8(hdmi, kFcGcp, 0x04u, 0u); /* clear default_phase */
    }

    Wr8(hdmi, kMcClkdis, 0x6Cu);
    Wr8(hdmi, kFcScramblerCtrl, 0u);
    Wr8(hdmi, kMcSwrstzreq, 0xFDu); /* TMDS clock domain software reset */
    Wr8(hdmi, kFcInvidconf, conf);  /* rewrite required after TMDS reset */
}

static NTSTATUS ProgramWrapperPll(PUCHAR hdmi, const SUN60I_WRAPPER_PLL *pll, ULONG *outPllReg)
{
    /* Clear output gate and lock-enable before changing P/N/M/SDM on warm retunes. */
    Wr32(hdmi, kWrapPll, Rd32(hdmi, kWrapPll) & ~(kWrapPllOutGate | kWrapPllLockEn));
    Wr32(hdmi, kWrapClk, Rd32(hdmi, kWrapClk) & ~kWrapClkCcuSel);

    ULONG reg = (Rd32(hdmi, kWrapPll) & ~kWrapPllFields) | (pll->pll_reg & kWrapPllFields);
    Wr32(hdmi, kWrapPll, reg);
    Wr32(hdmi, kWrapPllSdm0, pll->sdm0);
    Wr32(hdmi, kWrapPllSdm1, pll->sdm1);
    Wr32(hdmi, kWrapPllSdm2, pll->sdm2);

    Wr32(hdmi, kWrapPll, Rd32(hdmi, kWrapPll) | kWrapPllEn);
    Wr32(hdmi, kWrapPll, Rd32(hdmi, kWrapPll) | kWrapPllLdoEn);
    Wr32(hdmi, kWrapClk, Rd32(hdmi, kWrapClk) | kWrapClkLvlShft);
    KeStallExecutionProcessor(5u);
    Wr32(hdmi, kWrapPll, Rd32(hdmi, kWrapPll) | kWrapPllLockEn);

    bool locked = false;
    /* Fast stall poll for the first 1 ms (PLL normally locks in < 100 us). */
    for (ULONG iter = 0u; iter < 50u; ++iter) {
        if ((Rd32(hdmi, kWrapPllStatus) & 1u) != 0u) {
            locked = true;
            break;
        }
        KeStallExecutionProcessor(20u);
    }
    if (!locked) {
        const ULONGLONG start = KeQueryInterruptTime();
        for (;;) {
            if ((Rd32(hdmi, kWrapPllStatus) & 1u) != 0u) {
                locked = true;
                break;
            }
            if (KeQueryInterruptTime() - start >= 500000ULL) break; /* 50 ms */
            DelayUs(1000u);
        }
    }
    if (!locked) return STATUS_IO_TIMEOUT;

    KeStallExecutionProcessor(20u);
    Wr32(hdmi, kWrapPll, Rd32(hdmi, kWrapPll) | kWrapPllOutGate);
    if (outPllReg) *outPllReg = Rd32(hdmi, kWrapPll);
    return STATUS_SUCCESS;
}

static NTSTATUS ProgramSnpsPhy(PUCHAR hdmi, const SUN60I_SNPS_PHY *phy, UCHAR *outFailedReg)
{
    if (outFailedReg) *outFailedReg = 0xFFu;
    Wr8(hdmi, kMcPhyrstz, 1u);
    Mod8(hdmi, kPhyConf0, kConf0TxPwrOn, kConf0Pddq | kConf0EnHpdRxSense);
    Mod8(hdmi, kPhyConf0, kConf0Svsret, 0u);
    KeStallExecutionProcessor(5u);
    Mod8(hdmi, kPhyConf0, 0u, kConf0Svsret);
    Wr8(hdmi, kMcPhyrstz, 0u);

    Wr8(hdmi, kJtagPhyConfig, 0x10u);
    Wr8(hdmi, kPhyI2cmSlave, 0x69u);
    for (ULONG i = 0; i < 6u; ++i) {
        NTSTATUS s = STATUS_IO_TIMEOUT;
        for (ULONG attempt = 0u; attempt < 3u; ++attempt) {
            s = PhyI2cWrite(hdmi, phy->regs[i].reg, phy->regs[i].val);
            if (NT_SUCCESS(s) || s != STATUS_IO_TIMEOUT) break;
            KeStallExecutionProcessor(50u);
        }
        if (!NT_SUCCESS(s)) {
            if (outFailedReg) *outFailedReg = phy->regs[i].reg;
            return s;
        }
    }

    Mod8(hdmi, kPhyConf0, kConf0Pddq, kConf0TxPwrOn | kConf0EnHpdRxSense);

    /* Fast stall poll for the first 2 ms (Gen2 PHY PLL normally locks in < 500 us). */
    for (ULONG iter = 0u; iter < 100u; ++iter) {
        if ((Rd8(hdmi, kPhyStat0) & 0x01u) != 0u) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(20u);
    }
    const ULONGLONG start = KeQueryInterruptTime();
    for (;;) {
        if ((Rd8(hdmi, kPhyStat0) & 0x01u) != 0u) {
            return STATUS_SUCCESS;
        }
        if (KeQueryInterruptTime() - start >= 1000000ULL) break; /* 100 ms */
        DelayUs(1000u);
    }
    return STATUS_IO_TIMEOUT;
}

static bool VerifyTconProgress(PUCHAR tv)
{
    const ULONG first = Rd32(tv, kTvDebug) & 0xFFFu;
    ULONG changes = 0u;
    ULONG prev = first;
    /* Fast stall poll for first 2 ms (~130 scanlines at 1080p60/4K30). */
    for (ULONG iter = 0u; iter < 40u; ++iter) {
        const ULONG cur = Rd32(tv, kTvDebug) & 0xFFFu;
        if (cur != prev) {
            prev = cur;
            if (++changes >= 2u) return true;
        }
        KeStallExecutionProcessor(50u);
    }
    const ULONGLONG start = KeQueryInterruptTime();
    for (;;) {
        const ULONG cur = Rd32(tv, kTvDebug) & 0xFFFu;
        if (cur != prev) {
            prev = cur;
            if (++changes >= 2u) return true;
        }
        if (KeQueryInterruptTime() - start >= 1000000ULL) break; /* 100 ms */
        DelayUs(1000u);
    }
    return false;
}

static bool DwHdmiDdcReadBytes(PUCHAR hdmi, UCHAR slave7, UCHAR startOffset, UCHAR *dst, ULONG count)
{
    constexpr ULONG kIhI2cmStat0  = 0x0105u;
    constexpr ULONG kI2cmSlave    = 0x7E00u;
    constexpr ULONG kI2cmAddress  = 0x7E01u;
    constexpr ULONG kI2cmDatai    = 0x7E03u;
    constexpr ULONG kI2cmOp       = 0x7E04u;
    constexpr ULONG kI2cmDiv      = 0x7E07u;

    /* Only run if DDC SCL timing was initialized by firmware / hotplug engine. */
    if (Rd8(hdmi, kI2cmDiv) != 0u) return false;
    const UCHAR savedSlave = Rd8(hdmi, kI2cmSlave);

    bool ok = true;
    Wr8(hdmi, kI2cmSlave, slave7);
    for (ULONG i = 0u; i < count; ++i) {
        Wr8(hdmi, kIhI2cmStat0, 0x03u); /* W1C error | done */
        Wr8(hdmi, kI2cmAddress, static_cast<UCHAR>(startOffset + i));
        Wr8(hdmi, kI2cmOp, 0x01u); /* single-byte standard read */
        bool got = false;
        const ULONGLONG dl = KeQueryInterruptTime() + 150000ULL; /* 15 ms */
        while (KeQueryInterruptTime() < dl) {
            const UCHAR st = Rd8(hdmi, kIhI2cmStat0) & 0x03u;
            if (st != 0u) {
                Wr8(hdmi, kIhI2cmStat0, st);
                if ((st & 0x02u) != 0u && (st & 0x01u) == 0u) {
                    dst[i] = Rd8(hdmi, kI2cmDatai);
                    got = true;
                }
                break;
            }
            KeStallExecutionProcessor(50u);
        }
        if (!got) {
            ok = false;
            break;
        }
    }
    /* Restore EDID slave address (0x50) so hotplug engine is undisturbed. */
    Wr8(hdmi, kI2cmSlave, savedSlave ? savedSlave : 0x50u);
    Wr8(hdmi, kIhI2cmStat0, 0x03u);
    return ok;
}

static ULONG PopCount8(UCHAR v)
{
    ULONG c = 0u;
    while (v) { c += (v & 1u); v >>= 1; }
    return c;
}

} // namespace sunxi_pipeline

NTSTATUS PipelineApplyMode(
    SUNXI_PIPELINE *pipe,
    ULONG dispIndex,
    ULONG refHz,
    const DOD_TIMING *mode,
    bool isHdmi,
    ULONGLONG fbPhys,
    ULONG pitch,
    ULONG *outPllReg)
{
    using namespace sunxi_pipeline;

    if (!pipe || !pipe->MappedAll || !mode || !pitch) return STATUS_INVALID_PARAMETER;
    if (!Sun60iValidateMode(mode, refHz)) return STATUS_NOT_SUPPORTED;

    const ULONG clkKhz = (mode->hz + 500u) / 1000u;
    SUN60I_WRAPPER_PLL pll = {};
    SUN60I_SNPS_PHY phy = {};
    if (!Sun60iCalcWrapperPll(refHz, clkKhz, &pll) || !Sun60iCalcSnpsPhy(clkKhz, &phy)) {
        return STATUS_NOT_SUPPORTED;
    }

    /* 1. Quiesce HDMI output and TCON before reconfiguring clocks/timing. */
    if (isHdmi) SetAvMute(pipe->Hdmi, true);
    Mod8(pipe->Hdmi, kPhyConf0, kConf0Pdz | kConf0EnTmds | kConf0TxPwrOn, kConf0Pddq | kConf0EnHpdRxSense);
    Wr32(pipe->Tv, kTvCtl, 0u);

    /* 2. Reprogram DE352 mixer (dispIndex 0 or 1 -> TCON-TV0 mux 4) geometry + scanout + stride. */
    PipelineProgramDeMixer(pipe->De, dispIndex, 4u, mode, fbPhys, pitch, 1u);

    /* 3. Reprogram TCON-TV0 timing, sync polarity, and start_delay, then enable TCON. */
    ProgramTconTv0(pipe->Tv, mode);

    /* 4. Reprogram DW HDMI Frame Composer + AVI infoframe + TMDS reset. */
    ProgramDwHdmi(pipe->Hdmi, mode, isHdmi);

    /* 5. Retune Wrapper PLL and wait for lock. */
    NTSTATUS s = ProgramWrapperPll(pipe->Hdmi, &pll, outPllReg);
    if (!NT_SUCCESS(s)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "SUNXI_KMD: PipelineApplyMode %lux%lu@%lukHz ref=%lu PLL fail 0x%08x\n",
                   mode->width, mode->height, clkKhz, refHz, s);
        return s;
    }

    /* 6. Reprogram Synopsys Gen2 PHY and wait for TX_PHY_LOCK. */
    UCHAR failedPhyReg = 0xFFu;
    s = ProgramSnpsPhy(pipe->Hdmi, &phy, &failedPhyReg);
    if (!NT_SUCCESS(s)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "SUNXI_KMD: PipelineApplyMode %lux%lu@%lukHz PHY fail 0x%08x reg=0x%02x stat0=0x%02x pll=0x%08x\n",
                   mode->width, mode->height, clkKhz, s, failedPhyReg,
                   Rd8(pipe->Hdmi, kPhyStat0), Rd32(pipe->Hdmi, kWrapPll));
        return s;
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "SUNXI_KMD: PipelineApplyMode %lux%lu@%lukHz ref=%lu pll=0x%08x sdm1=0x%08x p0=%02x st0=%02x OK\n",
               mode->width, mode->height, clkKhz, refHz, Rd32(pipe->Hdmi, kWrapPll), pll.sdm1,
               Rd8(pipe->Hdmi, kPhyConf0), Rd8(pipe->Hdmi, kPhyStat0));

    /* 7. Confirm TCON line counter advances, then unmute HDMI output. */
    if (!VerifyTconProgress(pipe->Tv)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "SUNXI_KMD: PipelineApplyMode %lux%lu@%lukHz TCON progress fail\n",
                   mode->width, mode->height, clkKhz);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (isHdmi) {
        DelayUs(20000u);
        SetAvMute(pipe->Hdmi, false);
    }
    return STATUS_SUCCESS;
}

NTSTATUS PipelineSetDpms(
    SUNXI_PIPELINE *pipe,
    ULONG dispIndex,
    bool on,
    ULONG refHz,
    const DOD_TIMING *mode,
    bool isHdmi,
    ULONGLONG fbPhys,
    ULONG pitch)
{
    using namespace sunxi_pipeline;

    if (!pipe || !pipe->MappedAll) return STATUS_SUCCESS;
    if (!on) {
        if (isHdmi) SetAvMute(pipe->Hdmi, true);
        Mod8(pipe->Hdmi, kPhyConf0, kConf0Pdz | kConf0EnTmds | kConf0TxPwrOn, kConf0Pddq | kConf0EnHpdRxSense);
        Wr32(pipe->Tv, kTvCtl, 0u);
        return STATUS_SUCCESS;
    }
    return PipelineApplyMode(pipe, dispIndex, refHz, mode, isHdmi, fbPhys, pitch, nullptr);
}

VOID PipelineProgramHdmiColorimetry(
    SUNXI_PIPELINE *pipe,
    bool isHdmi,
    const DOD_HDMI_COLOR_STATE *cs)
{
    using namespace sunxi_pipeline;

    if (!pipe || !pipe->Hdmi || !isHdmi || !cs) return;
    PUCHAR hdmi = pipe->Hdmi;

    /* 1. Update AVI InfoFrame colorimetry (C1:C0 in FC_AVICONF1[7:6], EC2:EC0 in FC_AVICONF2[6:4]). */
    if (cs->Bt2020) {
        Mod8(hdmi, kFcAviconf1, 0xC0u, 0xC0u); /* C=11: Extended colorimetry */
        Mod8(hdmi, kFcAviconf2, 0x70u, 0x60u); /* EC=6: BT.2020 RGB */
    } else {
        Mod8(hdmi, kFcAviconf1, 0xC0u, 0x80u); /* C=10: ITU-R BT.709 */
        Mod8(hdmi, kFcAviconf2, 0x70u, 0x00u); /* EC=0 */
    }

    /*
     * 1b. Update DW HDMI Video Packetizer color depth (VP_PR_CD[7:4]):
     *     4 = 24-bit (8-bpc SDR), 5 = 30-bit (10-bpc Deep Color for HDR10/HLG).
     */
    const bool enable10b = cs->DeepColor10 && (cs->Hdr10 || cs->Hlg);
    Mod8(hdmi, kVpPrCd, 0xF0u, enable10b ? 0x50u : 0x40u);

    /*
     * 2. Program CTA-861.3 Dynamic Range and Mastering (DRM) InfoFrame (type 0x87)
     *    only when HDR is active and the DW HDMI core design ID indicates HDMI 2.0a+.
     *    In SDR mode avoid touching unverified FC_DATAUTO3 / FC_DRM* offsets.
     */
    if (cs->Hdr10 || cs->Hlg) {
        const UCHAR designId = Rd8(hdmi, 0x0000u);
        if (designId < 0x20u) return;
        UCHAR pb[26] = {};
        pb[0] = cs->Hdr10 ? 2u : 3u; /* EOTF: 2=SMPTE ST 2084 (HDR10), 3=HLG */
        pb[1] = 0u;                  /* Static Metadata Descriptor ID = Type 1 */
        /* Display primaries (G, B, R, W per CTA-861.3 Table 45, little-endian 0.00002 units) */
        const USHORT gx = cs->Gx ? cs->Gx : 8500u;   /* BT.2020 default G(0.170, 0.797) */
        const USHORT gy = cs->Gy ? cs->Gy : 39850u;
        const USHORT bx = cs->Bx ? cs->Bx : 6550u;   /* BT.2020 default B(0.131, 0.046) */
        const USHORT by = cs->By ? cs->By : 2300u;
        const USHORT rx = cs->Rx ? cs->Rx : 35400u;  /* BT.2020 default R(0.708, 0.292) */
        const USHORT ry = cs->Ry ? cs->Ry : 14600u;
        const USHORT wx = cs->Wx ? cs->Wx : 15635u;  /* D65 white point (0.3127, 0.3290) */
        const USHORT wy = cs->Wy ? cs->Wy : 16450u;
        pb[2]  = static_cast<UCHAR>(gx & 0xFFu); pb[3]  = static_cast<UCHAR>(gx >> 8);
        pb[4]  = static_cast<UCHAR>(gy & 0xFFu); pb[5]  = static_cast<UCHAR>(gy >> 8);
        pb[6]  = static_cast<UCHAR>(bx & 0xFFu); pb[7]  = static_cast<UCHAR>(bx >> 8);
        pb[8]  = static_cast<UCHAR>(by & 0xFFu); pb[9]  = static_cast<UCHAR>(by >> 8);
        pb[10] = static_cast<UCHAR>(rx & 0xFFu); pb[11] = static_cast<UCHAR>(rx >> 8);
        pb[12] = static_cast<UCHAR>(ry & 0xFFu); pb[13] = static_cast<UCHAR>(ry >> 8);
        pb[14] = static_cast<UCHAR>(wx & 0xFFu); pb[15] = static_cast<UCHAR>(wx >> 8);
        pb[16] = static_cast<UCHAR>(wy & 0xFFu); pb[17] = static_cast<UCHAR>(wy >> 8);
        const USHORT maxLum = static_cast<USHORT>(cs->MaxLuminanceNits ? (cs->MaxLuminanceNits > 65535u ? 65535u : cs->MaxLuminanceNits) : 1000u);
        const USHORT minLum = static_cast<USHORT>(cs->MinLuminanceTenThous > 65535u ? 65535u : cs->MinLuminanceTenThous);
        const USHORT maxFall = static_cast<USHORT>(cs->MaxFallNits > 65535u ? 65535u : cs->MaxFallNits);
        pb[18] = static_cast<UCHAR>(maxLum & 0xFFu);  pb[19] = static_cast<UCHAR>(maxLum >> 8);
        pb[20] = static_cast<UCHAR>(minLum & 0xFFu);  pb[21] = static_cast<UCHAR>(minLum >> 8);
        pb[22] = static_cast<UCHAR>(maxLum & 0xFFu);  pb[23] = static_cast<UCHAR>(maxLum >> 8);
        pb[24] = static_cast<UCHAR>(maxFall & 0xFFu); pb[25] = static_cast<UCHAR>(maxFall >> 8);

        Wr8(hdmi, kFcDrmHb0, 1u);  /* DRM InfoFrame Version = 1 */
        Wr8(hdmi, kFcDrmHb1, 26u); /* Payload length = 26 bytes */
        for (ULONG i = 0u; i < 26u; ++i) {
            Wr8(hdmi, kFcDrmPb0 + i, pb[i]);
        }
        Wr8(hdmi, kFcDrmUp, 1u);
        Mod8(hdmi, kFcDatauto3, 0x40u, 0x40u); /* Enable automatic DRM InfoFrame transmission */
    }
}

NTSTATUS PipelineSetVrrRefresh(
    SUNXI_PIPELINE *pipe,
    const DOD_TIMING *baseMode,
    const DOD_EDID_VRR_CAPS *vrrCaps,
    ULONG targetRefreshMilliHz,
    ULONG *outVtotal)
{
    using namespace sunxi_pipeline;

    if (!pipe || !pipe->MappedAll || !pipe->Tv || !pipe->Hdmi || !baseMode || !vrrCaps || !vrrCaps->vrr_capable) {
        return STATUS_NOT_SUPPORTED;
    }
    const ULONG htotal = baseMode->width + baseMode->hfront + baseMode->hsync + baseMode->hback;
    const ULONG baseVtotal = baseMode->height + baseMode->vfront + baseMode->vsync + baseMode->vback;
    if (htotal == 0u || baseVtotal == 0u || baseMode->hz == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONGLONG minMhz = static_cast<ULONGLONG>(vrrCaps->min_vfreq) * 1000ULL;
    const ULONGLONG maxMhz = static_cast<ULONGLONG>(vrrCaps->max_vfreq) * 1000ULL;
    if (targetRefreshMilliHz < minMhz || targetRefreshMilliHz > maxMhz || targetRefreshMilliHz == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Compute extended vtotal = pixel_clock_hz * 1000 / (htotal * targetRefreshMilliHz). */
    const ULONGLONG denom = static_cast<ULONGLONG>(htotal) * static_cast<ULONGLONG>(targetRefreshMilliHz);
    ULONG newVtotal = static_cast<ULONG>((static_cast<ULONGLONG>(baseMode->hz) * 1000ULL + denom / 2ULL) / denom);
    if (newVtotal < baseVtotal) newVtotal = baseVtotal;
    const ULONG maxVtotal = baseMode->height + 255u; /* DW HDMI 8-bit FC_INVBLANK ceiling */
    if (newVtotal > maxVtotal) newVtotal = maxVtotal;

    const ULONG newVblank = newVtotal - baseMode->height;
    const ULONG newVfront = (newVblank > baseMode->vsync + baseMode->vback)
                          ? (newVblank - baseMode->vsync - baseMode->vback)
                          : baseMode->vfront;

    /* Glitch-free update of TCON-TV0 & DW HDMI Vtotal without touching PLL or PHY. */
    Wr32(pipe->Tv, kTvBasic1, (newVtotal * 2u) | ((baseMode->vic == 39u) ? (1u << 31) : 0u));
    Wr32(pipe->Tv, kTvBasic4, ((newVtotal * 2u) << 16) | (baseMode->vsync + baseMode->vback - 1u));
    Wr8(pipe->Hdmi, kFcInvblank, static_cast<UCHAR>(newVblank & 0xFFu));
    Wr8(pipe->Hdmi, kFcVsyncindelay, static_cast<UCHAR>(newVfront & 0xFFu));
    KeMemoryBarrier();

    if (outVtotal) *outVtotal = newVtotal;
    return STATUS_SUCCESS;
}

NTSTATUS PipelineProbeHdmiHdcp(SUNXI_PIPELINE *pipe, DOD_HDCP_STATUS *outStatus)
{
    using namespace sunxi_pipeline;

    if (!outStatus) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(outStatus, sizeof(*outStatus));
    if (!pipe || !pipe->Hdmi) return STATUS_NOT_SUPPORTED;

    PUCHAR hdmi = pipe->Hdmi;
    outStatus->DwDesignId    = Rd8(hdmi, 0x0000u);
    outStatus->DwConfig1Id   = Rd8(hdmi, 0x0005u);
    outStatus->DwConfig3Id   = Rd8(hdmi, 0x0007u);
    outStatus->DwHdcpPresent = (outStatus->DwConfig1Id & 0x02u) != 0u;
    outStatus->HdcpCfg0      = Rd8(hdmi, 0x5000u);
    outStatus->HdcpCfg1      = Rd8(hdmi, 0x5001u);
    outStatus->HdcpObs0      = Rd8(hdmi, 0x5002u);
    outStatus->HdcpIntStat   = Rd8(hdmi, 0x5006u);

    /* Read-only HDCP 1.4/2.2 sink registers via DDC slave 0x3A (8-bit 0x74). */
    UCHAR bksv[5] = {};
    if (DwHdmiDdcReadBytes(hdmi, 0x3Au, 0x00u, bksv, 5u)) {
        outStatus->SinkDdcOk = true;
        RtlCopyMemory(outStatus->SinkBksv, bksv, 5u);
        ULONG ones = 0u;
        for (ULONG i = 0u; i < 5u; ++i) ones += PopCount8(bksv[i]);
        outStatus->SinkBksvValid = (ones == 20u);

        UCHAR bcaps = 0u;
        if (DwHdmiDdcReadBytes(hdmi, 0x3Au, 0x40u, &bcaps, 1u)) {
            outStatus->SinkBcaps = bcaps;
        }
        UCHAR bstat[2] = {};
        if (DwHdmiDdcReadBytes(hdmi, 0x3Au, 0x41u, bstat, 2u)) {
            outStatus->SinkBstatus = static_cast<USHORT>(bstat[0] | (static_cast<USHORT>(bstat[1]) << 8));
        }
        UCHAR hdcp2 = 0u;
        if (DwHdmiDdcReadBytes(hdmi, 0x3Au, 0x50u, &hdcp2, 1u)) {
            outStatus->SinkHdcp2Ver = hdcp2;
        }
    }
    return STATUS_SUCCESS;
}

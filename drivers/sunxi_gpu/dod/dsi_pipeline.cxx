/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dsi_pipeline.hxx"
#include "pipeline.hxx"

namespace {

/* VO0 TCON-TOP0 offsets */
constexpr ULONG kVo0DsiSrcSel  = 0x04u;
constexpr ULONG kVo0ClkSrc     = 0x0Cu;
constexpr ULONG kVo0ClkGate    = 0x20u;

/* TCON-LCD0 offsets */
constexpr ULONG kLcdGctl       = 0x00u;
constexpr ULONG kLcdGint0      = 0x04u;
constexpr ULONG kLcdTcon0Ctl   = 0x40u;
constexpr ULONG kLcdDclk       = 0x44u;
constexpr ULONG kLcdBasic0     = 0x48u;
constexpr ULONG kLcdBasic1     = 0x4Cu;
constexpr ULONG kLcdBasic2     = 0x50u;
constexpr ULONG kLcdBasic3     = 0x54u;
constexpr ULONG kLcdCpuCtl     = 0x60u;
constexpr ULONG kLcdIoTri      = 0x8Cu;
constexpr ULONG kLcdCpuTri0    = 0x160u;
constexpr ULONG kLcdCpuTri1    = 0x164u;
constexpr ULONG kLcdCpuTri2    = 0x168u;
constexpr ULONG kLcdVolumeCtl  = 0x1F0u;

/* DSI0 v1 controller offsets */
constexpr ULONG kDsiGctl       = 0x00u;
constexpr ULONG kDsiGint0      = 0x04u;
constexpr ULONG kDsiBasicCtl   = 0x0Cu;
constexpr ULONG kDsiBasicCtl0  = 0x10u;
constexpr ULONG kDsiBasicCtl1  = 0x14u;
constexpr ULONG kDsiBasicSize0 = 0x18u;
constexpr ULONG kDsiBasicSize1 = 0x1Cu;
constexpr ULONG kDsiInstFunc0  = 0x20u; /* 8 entries @ +4 */
constexpr ULONG kDsiLoopSel    = 0x40u;
constexpr ULONG kDsiLoopNum    = 0x44u;
constexpr ULONG kDsiJumpSel    = 0x48u;
constexpr ULONG kDsiJumpCfg0   = 0x4Cu;
constexpr ULONG kDsiLoopNum2   = 0x54u;
constexpr ULONG kDsiTransStart = 0x60u;
constexpr ULONG kDsiTransZero  = 0x78u;
constexpr ULONG kDsiTconDrq    = 0x7Cu;
constexpr ULONG kDsiPixelCtl0  = 0x80u;
constexpr ULONG kDsiPixelPh    = 0x90u;
constexpr ULONG kDsiPixelPd    = 0x94u;
constexpr ULONG kDsiPixelPf0   = 0x98u;
constexpr ULONG kDsiPixelPf1   = 0x9Cu;
constexpr ULONG kDsiSyncHss    = 0xB0u;
constexpr ULONG kDsiSyncHse    = 0xB4u;
constexpr ULONG kDsiSyncVss    = 0xB8u;
constexpr ULONG kDsiSyncVse    = 0xBCu;
constexpr ULONG kDsiBlkHsa0    = 0xC0u;
constexpr ULONG kDsiBlkHsa1    = 0xC4u;
constexpr ULONG kDsiBlkHbp0    = 0xC8u;
constexpr ULONG kDsiBlkHbp1    = 0xCCu;
constexpr ULONG kDsiBlkHfp0    = 0xD0u;
constexpr ULONG kDsiBlkHfp1    = 0xD4u;
constexpr ULONG kDsiBlkHblk0   = 0xE0u;
constexpr ULONG kDsiBlkHblk1   = 0xE4u;
constexpr ULONG kDsiBlkVblk0   = 0xE8u;
constexpr ULONG kDsiBlkVblk1   = 0xECu;
constexpr ULONG kDsiBurstLine  = 0xF0u;
constexpr ULONG kDsiBurstDrq   = 0xF4u;
constexpr ULONG kDsiInstFunc1  = 0x120u; /* 7 entries @ +4 */
constexpr ULONG kDsiLoopSel1   = 0x140u;
constexpr ULONG kDsiJumpSel1   = 0x148u;
constexpr ULONG kDsiCmdCtl     = 0x200u;
constexpr ULONG kDsiDebugData  = 0x2F8u;
constexpr ULONG kDsiCmdTx      = 0x300u;

/* DSI0 ComboPHY offsets */
constexpr ULONG kPhyGctl       = 0x00u;
constexpr ULONG kPhyTxCtl      = 0x04u;
constexpr ULONG kPhyTxTime0    = 0x10u;
constexpr ULONG kPhyTxTime1    = 0x14u;
constexpr ULONG kPhyTxTime2    = 0x18u;
constexpr ULONG kPhyTxTime3    = 0x1Cu;
constexpr ULONG kPhyTxTime4    = 0x20u;
constexpr ULONG kPhyAna0       = 0x4Cu;
constexpr ULONG kPhyAna1       = 0x50u;
constexpr ULONG kPhyAna2       = 0x54u;
constexpr ULONG kPhyAna3       = 0x58u;
constexpr ULONG kPhyAna4       = 0x5Cu;
constexpr ULONG kPhyDbg0       = 0xE0u;
constexpr ULONG kPhyPllReg0    = 0x104u;
constexpr ULONG kPhyPllReg1    = 0x108u;
constexpr ULONG kPhyPllReg2    = 0x10Cu;
constexpr ULONG kPhyComboReg0  = 0x110u;
constexpr ULONG kPhyComboReg2  = 0x118u;

/* DSI instruction IDs */
constexpr ULONG kInstLp11    = 0u;
constexpr ULONG kInstTba     = 1u;
constexpr ULONG kInstHsc     = 2u;
constexpr ULONG kInstHsd     = 3u;
constexpr ULONG kInstLpdt    = 4u;
constexpr ULONG kInstHscexit = 5u;
constexpr ULONG kInstNop     = 6u;
constexpr ULONG kInstDly     = 7u;
constexpr ULONG kInstEnd     = 15u;

inline ULONG Rd32(PUCHAR base, ULONG off)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32(PUCHAR base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

inline VOID SetBits32(PUCHAR base, ULONG off, ULONG shift, ULONG width, ULONG val)
{
    const ULONG mask = (width >= 32u) ? 0xFFFFFFFFu : (((1u << width) - 1u) << shift);
    ULONG r = Rd32(base, off);
    r = (r & ~mask) | ((val << shift) & mask);
    Wr32(base, off, r);
}

inline VOID DelayUs(ULONG us)
{
    if (us < 50u) {
        KeStallExecutionProcessor(us);
        return;
    }
    LARGE_INTEGER interval;
    interval.QuadPart = -10LL * static_cast<LONGLONG>(us);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

inline ULONG MakeInstWord(ULONG mode, ULONG esc, ULONG pkt, ULONG cen, ULONG den)
{
    return (den & 0xFu) |
           ((cen & 1u) << 4) |
           ((pkt & 0xFu) << 20) |
           ((esc & 0xFu) << 24) |
           ((mode & 0xFu) << 28);
}

inline ULONG MakeShortHdr(UCHAR vc, UCHAR dt, UCHAR d0, UCHAR d1)
{
    ULONG hdr = static_cast<ULONG>((dt & 0x3Fu) | ((vc & 0x03u) << 6)) |
                (static_cast<ULONG>(d0) << 8) |
                (static_cast<ULONG>(d1) << 16);
    return hdr | (static_cast<ULONG>(DsiCalcEcc(hdr)) << 24);
}

inline ULONG MakeLongHdr(UCHAR vc, UCHAR dt, USHORT wc)
{
    ULONG hdr = static_cast<ULONG>((dt & 0x3Fu) | ((vc & 0x03u) << 6)) |
                (static_cast<ULONG>(wc) << 8);
    return hdr | (static_cast<ULONG>(DsiCalcEcc(hdr)) << 24);
}

VOID DsiStartInst(PUCHAR dsi0, bool hsMode)
{
    if (hsMode) {
        ULONG jump = (kInstHsc << (4u * kInstLp11)) |
                     (kInstNop << (4u * kInstHsc)) |
                     (kInstHsd << (4u * kInstNop)) |
                     (kInstDly << (4u * kInstHsd)) |
                     (kInstNop << (4u * kInstDly)) |
                     (kInstEnd << (4u * kInstHscexit));
        Wr32(dsi0, kDsiJumpSel, jump);
    } else {
        ULONG jump = (kInstLpdt << (4u * kInstLp11)) |
                     (kInstEnd  << (4u * kInstLpdt));
        Wr32(dsi0, kDsiJumpSel, jump);
    }
    SetBits32(dsi0, kDsiBasicCtl0, 0u, 1u, 0u);
    SetBits32(dsi0, kDsiBasicCtl0, 0u, 1u, 1u);
}

NTSTATUS DsiPhyEnableAndLock(SUNXI_DSI_HW *dsi, const DSI_DISPLL_CONFIG *pll)
{
    PUCHAR phy = dsi->Dsi0Phy;
    const ULONG laneDen = (1u << dsi->Lanes) - 1u;

    /* A733 (sun60iw2) DSI ComboPHY analog & timing presets */
    Wr32(phy, kPhyTxTime0, (0x0Eu) | (6u << 16) | (9u << 24));
    Wr32(phy, kPhyAna0, (7u) | (7u << 4) | (7u << 8) | (7u << 12) | (7u << 16) | (7u << 20));
    Wr32(phy, kPhyAna4,
        (0x1Fu) | (1u << 5) | (1u << 6) | (2u << 8) | (3u << 12) |
        (4u << 16) | (3u << 20) | (1u << 23) | (4u << 24) |
        (2u << 28) | (1u << 30) | (1u << 31));

    SetBits32(phy, kPhyAna2, 4u, 1u, 1u);  /* enck_cpu */
    SetBits32(phy, kPhyAna2, 1u, 1u, 1u);  /* enib */
    SetBits32(phy, kPhyAna3, 18u, 1u, 1u); /* enldor */
    SetBits32(phy, kPhyAna3, 25u, 1u, 1u); /* enldoc */
    SetBits32(phy, kPhyAna3, 24u, 1u, 1u); /* enldod */

    Wr32(phy, kPhyComboReg0, (1u << 0) | (1u << 1) | (1u << 3)); /* en_cp | en_comboldo | en_mipi */
    Wr32(phy, kPhyComboReg2, 20u); /* hs_stop_dly */
    DelayUs(5u);

    SetBits32(phy, kPhyAna3, 27u, 1u, 1u);      /* envttc */
    SetBits32(phy, kPhyAna3, 28u, 4u, laneDen); /* envttd */
    SetBits32(phy, kPhyAna3, 26u, 1u, 1u);      /* endiv */
    SetBits32(phy, kPhyAna1, 31u, 1u, 1u);      /* reg_vttmode */
    SetBits32(phy, kPhyAna2, 24u, 4u, laneDen); /* enp2s_cpu */

    /* D-PHY TX timings */
    SetBits32(phy, kPhyGctl, 0u, 1u, 0u);
    SetBits32(phy, kPhyGctl, 4u, 2u, dsi->Lanes - 1u);
    SetBits32(phy, kPhyTxCtl, 28u, 1u, 1u); /* hstx_clk_cont */
    Wr32(phy, kPhyTxTime1, (7u) | (50u << 8) | (3u << 16) | (10u << 24));
    Wr32(phy, kPhyTxTime2, 30u);
    Wr32(phy, kPhyTxTime3, 0u);
    Wr32(phy, kPhyTxTime4, 3u | (3u << 8));
    SetBits32(phy, kPhyGctl, 0u, 1u, 1u);

    /* Program & lock DISPLL */
    Wr32(phy, kPhyPllReg2, 0u); /* disable SDM */
    ULONG r0 = (pll->m1 & 0xFu) |
               ((pll->m0 & 0x3u) << 4) |
               (1u << 7) | /* ndet */
               ((pll->n & 0xFFu) << 8) |
               ((pll->p & 0xFu) << 16) |
               (1u << 20) | /* pll_en */
               (1u << 21) | /* en_lvs */
               (1u << 22) | /* ldo_en */
               (1u << 23) | /* cp36_en */
               ((pll->m3 & 0xFu) << 24) |
               ((pll->m2 & 0x3u) << 28);
    Wr32(phy, kPhyPllReg0, r0);
    SetBits32(phy, kPhyPllReg1, 12u, 1u, 1u); /* lockdet_en */
    SetBits32(phy, kPhyPllReg1, 21u, 1u, 1u); /* ls_gating */
    SetBits32(phy, kPhyPllReg1, 22u, 1u, 1u); /* hs_gating */
    Wr32(phy, kPhyPllReg0, r0 | (1u << 31));  /* reg_update */

    ULONG locked = 0u;
    for (ULONG t = 0u; t < 40000u && locked < 3u; ++t) {
        if ((Rd32(phy, kPhyDbg0) & (1u << 26)) != 0u) locked++;
        else locked = 0u;
        DelayUs(5u);
    }
    DelayUs(20u);
    return (locked >= 3u) ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

VOID DsiPhyDisable(SUNXI_DSI_HW *dsi)
{
    PUCHAR phy = dsi->Dsi0Phy;
    if (!phy) return;

    Wr32(phy, kPhyTxTime0, 0u);
    DelayUs(1u);
    SetBits32(phy, kPhyAna2, 24u, 4u, 0u);
    SetBits32(phy, kPhyAna1, 31u, 1u, 0u);
    DelayUs(1u);
    SetBits32(phy, kPhyAna2, 4u, 1u, 0u);
    DelayUs(1u);
    SetBits32(phy, kPhyAna3, 26u, 1u, 0u);
    DelayUs(1u);
    SetBits32(phy, kPhyAna3, 27u, 5u, 0u);
    DelayUs(1u);
    SetBits32(phy, kPhyAna3, 18u, 1u, 0u);
    SetBits32(phy, kPhyAna3, 24u, 2u, 0u);
    DelayUs(5u);
    SetBits32(phy, kPhyAna2, 1u, 1u, 0u);
    Wr32(phy, kPhyAna4, 0u);

    /* Power down DISPLL */
    SetBits32(phy, kPhyPllReg1, 21u, 2u, 0u);
    SetBits32(phy, kPhyPllReg1, 12u, 1u, 0u);
    SetBits32(phy, kPhyPllReg0, 20u, 3u, 0u);
    SetBits32(phy, kPhyPllReg0, 31u, 1u, 0u);
}

VOID ProgramTconLcd0(SUNXI_DSI_HW *dsi, const DOD_TIMING *mode, const DSI_TIMING_PARAMS *tp)
{
    PUCHAR vo0 = dsi->Vo0;
    PUCHAR tcon = dsi->TconLcd0;
    const ULONG ht = mode->width + mode->hfront + mode->hsync + mode->hback;
    const ULONG vt = mode->height + mode->vfront + mode->vsync + mode->vback;

    /* VO0 TCON-TOP0: DSI0 <- TCON-LCD0, DISPLL clock source, gate on */
    SetBits32(vo0, kVo0DsiSrcSel, 0u, 1u, 0u);
    SetBits32(vo0, kVo0ClkSrc, 0u, 1u, 1u);   /* lcd0_clk_src */
    SetBits32(vo0, kVo0ClkSrc, 4u, 1u, 1u);   /* combo_phy0_clk_src */
    SetBits32(vo0, kVo0ClkGate, 16u, 1u, 1u); /* dsi0_clk_gate */

    SetBits32(tcon, kLcdTcon0Ctl, 31u, 1u, 0u);
    SetBits32(tcon, kLcdGctl, 31u, 1u, 0u);
    Wr32(tcon, kLcdGint0, 0u);
    SetBits32(tcon, kLcdGctl, 31u, 1u, 1u);

    Wr32(tcon, kLcdBasic0, ((mode->width - 1u) << 16) | (mode->height - 1u));
    Wr32(tcon, kLcdBasic1, ((ht - 1u) << 16) | ((mode->hback + mode->hsync) ? (mode->hback + mode->hsync - 1u) : 0u));
    Wr32(tcon, kLcdBasic2, ((vt * 2u) << 16) | ((mode->vback + mode->vsync) ? (mode->vback + mode->vsync - 1u) : 0u));
    Wr32(tcon, kLcdBasic3, ((mode->hsync ? mode->hsync - 1u : 0u) << 16) | (mode->vsync ? mode->vsync - 1u : 0u));

    /* TCON0 CPU/DSI trigger mode (tcon0_if = 1, cpu_mode = MODE_DSI = 1) */
    SetBits32(tcon, kLcdTcon0Ctl, 24u, 2u, 1u);
    SetBits32(tcon, kLcdTcon0Ctl, 4u, 5u, 2u);
    SetBits32(tcon, kLcdTcon0Ctl, 0u, 3u, 0u);
    Wr32(tcon, kLcdCpuCtl, (1u << 28)); /* cpu_mode = MODE_DSI, clears BIST bit 3 */
    Wr32(tcon, kLcdCpuTri0, (mode->width - 1u) | (tp->tcon_block_space << 16));
    Wr32(tcon, kLcdCpuTri1, mode->height - 1u);
    Wr32(tcon, kLcdCpuTri2, (10u) | (tp->tcon_start_delay << 16));
    SetBits32(tcon, kLcdCpuCtl, 2u, 1u, 1u);  /* trigger_fifo_en (bit 2) */
    SetBits32(tcon, kLcdCpuCtl, 0u, 1u, 1u);  /* trigger_en (bit 0) */
    SetBits32(tcon, kLcdCpuCtl, 16u, 1u, 1u); /* flush (bit 16) */

    Wr32(tcon, kLcdVolumeCtl, 3u | ((tp->tcon_safe_period & 0x1FFFu) << 16));
    Wr32(tcon, kLcdIoTri, 0u);
    Wr32(tcon, kLcdDclk, (0xFu << 28) | 1u); /* dclk_en=0xF, dclk_div=1 (DISPLL) */
    SetBits32(tcon, kLcdTcon0Ctl, 31u, 1u, 1u);
    DelayUs(100000u); /* BSP tcon_dsi_open settle delay */
}

VOID ProgramDsiController(SUNXI_DSI_HW *dsi, const DOD_TIMING *mode, const DSI_TIMING_PARAMS *tp)
{
    PUCHAR reg = dsi->Dsi0;
    const ULONG laneDen = (1u << dsi->Lanes) - 1u;
    const ULONG vt = mode->height + mode->vfront + mode->vsync + mode->vback;
    const bool cmdMode = (dsi->Mode == DSI_MODE_COMMAND);
    const bool burstMode = (dsi->Mode == DSI_MODE_VIDEO_BURST);

    Wr32(reg, kDsiGctl, 0u);
    Wr32(reg, kDsiGint0, 0u);

    /* Basic control: ECC + CRC enabled */
    ULONG ctl0 = (1u << 16) | (1u << 17);
    Wr32(reg, kDsiBasicCtl0, ctl0);

    if (cmdMode) {
        Wr32(reg, kDsiBasicCtl1, 0u);
        Wr32(reg, kDsiTransStart, 10u);
        Wr32(reg, kDsiTransZero, 0u);
    } else {
        ULONG ctl1 = (1u << 0) | /* dsi_mode = video */
                     (1u << 1) | /* video_frame_start */
                     (1u << 2) | /* video_precision_mode_align */
                     (1u << 4);  /* video_start_delay = 1 */
        if (burstMode) {
            ctl1 |= (tp->burst_tri_delay << 16);
        }
        Wr32(reg, kDsiBasicCtl1, ctl1);
        Wr32(reg, kDsiTransStart, 10u);
        Wr32(reg, kDsiTransZero, 0u);

        if (burstMode) {
            Wr32(reg, kDsiBurstDrq, (tp->burst_edge0 & 0xFFFFu) | ((tp->burst_edge1 & 0xFFFFu) << 16));
            Wr32(reg, kDsiTconDrq, (1u << 28));
            Wr32(reg, kDsiBurstLine, (tp->burst_line_num & 0xFFFFu) | ((tp->burst_sync_point & 0xFFFFu) << 16));
            Wr32(reg, kDsiBasicCtl, (1u << 0) | (tp->hsa_hse_dis << 1) | (tp->hbp_dis << 2));
        } else {
            Wr32(reg, kDsiBasicCtl, 0u);
            Wr32(reg, kDsiTconDrq, (tp->drq_mode << 28) | (tp->drq_set & 0x3FFu));
        }
    }

    /* Instruction slots 0..7 */
    Wr32(reg, kDsiInstFunc0 + 4u * kInstLp11,    MakeInstWord(0u, 0u, 0u, 1u, laneDen));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstTba,     MakeInstWord(1u, 0u, 0u, 0u, 1u));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstHsc,     MakeInstWord(2u, 0u, 0u, 1u, 0u));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstHsd,     MakeInstWord(2u, 0u, 0u, 0u, laneDen));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstLpdt,    MakeInstWord(3u, 0u, 1u, 0u, 1u));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstHscexit, MakeInstWord(4u, 0u, 0u, 1u, 0u));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstNop,     MakeInstWord(0u, 0u, 0u, 0u, laneDen));
    Wr32(reg, kDsiInstFunc0 + 4u * kInstDly,     MakeInstWord(5u, 0u, 0u, 1u, laneDen));

    Wr32(reg, kDsiLoopSel, (2u << (4u * kInstLp11)) | (3u << (4u * kInstDly)));
    ULONG loopN1 = (cmdMode || burstMode) ? 0u : 49u;
    Wr32(reg, kDsiLoopNum,  49u | (loopN1 << 16));
    Wr32(reg, kDsiLoopNum2, 49u | (loopN1 << 16));

    ULONG jumpCfg0 = (cmdMode ? mode->height : 1u) |
                     (kInstNop << 16) |
                     (kInstHscexit << 20) |
                     ((cmdMode ? 1u : 0u) << 28);
    Wr32(reg, kDsiJumpCfg0, jumpCfg0);
    Wr32(reg, kDsiDebugData, 0xFFu);

    /* Pixel packet configuration */
    if (cmdMode) {
        Wr32(reg, kDsiPixelCtl0, static_cast<ULONG>(dsi->Format));
        Wr32(reg, kDsiPixelPh, MakeLongHdr(0u, DSI_DT_DCS_LONG_WR, static_cast<USHORT>(tp->pixel_wc)));
        Wr32(reg, kDsiPixelPd, 0x2Cu | (0x3Cu << 16));
        Wr32(reg, kDsiPixelPf0, 0xFFFFu);
        Wr32(reg, kDsiPixelPf1, 0xE4E9u | (0xF468u << 16));
    } else {
        Wr32(reg, kDsiPixelCtl0, (1u << 16) | (8u + static_cast<ULONG>(dsi->Format)));
        Wr32(reg, kDsiPixelPh, MakeLongHdr(0u, static_cast<UCHAR>(tp->pixel_dt), static_cast<USHORT>(tp->pixel_wc)));
        Wr32(reg, kDsiPixelPf0, 0xFFFFu);
        Wr32(reg, kDsiPixelPf1, 0xFFFFFFFFu);

        Wr32(reg, kDsiSyncHss, MakeShortHdr(0u, DSI_DT_HSS, 0u, 0u));
        Wr32(reg, kDsiSyncHse, MakeShortHdr(0u, DSI_DT_HSE, 0u, 0u));
        Wr32(reg, kDsiSyncVss, MakeShortHdr(0u, DSI_DT_VSS, 0u, 0u));
        Wr32(reg, kDsiSyncVse, MakeShortHdr(0u, burstMode ? DSI_DT_HSS : DSI_DT_VSE, 0u, 0u));

        Wr32(reg, kDsiBasicSize0, (mode->vsync & 0xFFFu) | ((mode->vback & 0xFFFu) << 16));
        Wr32(reg, kDsiBasicSize1, (mode->height & 0xFFFu) | ((vt & 0x1FFFu) << 16));

        Wr32(reg, kDsiBlkHsa0,  MakeLongHdr(0u, DSI_DT_BLK, static_cast<USHORT>(tp->hsa_wc)));
        Wr32(reg, kDsiBlkHsa1,  static_cast<ULONG>(DsiCalcCrc16Repeat(0u, tp->hsa_wc)) << 16);
        Wr32(reg, kDsiBlkHbp0,  MakeLongHdr(0u, DSI_DT_BLK, static_cast<USHORT>(tp->hbp_wc)));
        Wr32(reg, kDsiBlkHbp1,  static_cast<ULONG>(DsiCalcCrc16Repeat(0u, tp->hbp_wc)) << 16);
        Wr32(reg, kDsiBlkHfp0,  MakeLongHdr(0u, DSI_DT_BLK, static_cast<USHORT>(tp->hfp_wc)));
        Wr32(reg, kDsiBlkHfp1,  static_cast<ULONG>(DsiCalcCrc16Repeat(0u, tp->hfp_wc)) << 16);
        Wr32(reg, kDsiBlkHblk0, MakeLongHdr(0u, DSI_DT_BLK, static_cast<USHORT>(tp->hblk_wc)));
        Wr32(reg, kDsiBlkHblk1, static_cast<ULONG>(DsiCalcCrc16Repeat(0u, tp->hblk_wc)) << 16);
        Wr32(reg, kDsiBlkVblk0, MakeLongHdr(0u, DSI_DT_BLK, static_cast<USHORT>(tp->vblk_wc)));
        Wr32(reg, kDsiBlkVblk1, static_cast<ULONG>(DsiCalcCrc16Repeat(0u, tp->vblk_wc)) << 16);
    }

    Wr32(reg, kDsiGctl, 1u);
}

VOID RunPanelInitSequence(SUNXI_DSI_HW *dsi)
{
    if (dsi->InitSeqBytes > 0u) {
        ULONG pos = 0u;
        while (pos + 3u <= dsi->InitSeqBytes) {
            UCHAR delayMs = dsi->InitSeq[pos];
            UCHAR dt      = dsi->InitSeq[pos + 1u];
            UCHAR plen    = dsi->InitSeq[pos + 2u];
            pos += 3u;
            if (pos + plen > dsi->InitSeqBytes) break;
            (void)DsiHwSendLpPacket(dsi, 0u, dt, dsi->InitSeq + pos, plen);
            pos += plen;
            if (delayMs > 0u) DelayUs(static_cast<ULONG>(delayMs) * 1000u);
        }
        return;
    }

    /* Default minimal DCS wake sequence: SLPOUT (0x11) then DISPON (0x29). */
    const UCHAR slpout = 0x11u;
    const UCHAR dispon = 0x29u;
    (void)DsiHwSendLpPacket(dsi, 0u, DSI_DT_DCS_WR_0P, &slpout, 1u);
    DelayUs(120000u);
    (void)DsiHwSendLpPacket(dsi, 0u, DSI_DT_DCS_WR_0P, &dispon, 1u);
    DelayUs(20000u);
}

} // namespace

VOID DsiHwInitStruct(SUNXI_DSI_HW *dsi)
{
    RtlZeroMemory(dsi, sizeof(*dsi));
    dsi->Lanes = 4u;
    dsi->Format = DSI_FMT_RGB888;
    dsi->Mode = DSI_MODE_VIDEO_BURST;
}

NTSTATUS DsiHwSendLpPacket(SUNXI_DSI_HW *dsi, UCHAR vc, UCHAR dt, const UCHAR *payload, ULONG len)
{
    if (!dsi || !dsi->Mapped || !dsi->Dsi0) return STATUS_DEVICE_NOT_READY;
    UCHAR pkt[256];
    SIZE_T pktLen = DsiBuildPacket(vc, dt, payload, len, pkt, sizeof(pkt));
    if (pktLen == 0u) return STATUS_INVALID_PARAMETER;

    for (ULONG t = 0u; t < 500u; ++t) {
        if ((Rd32(dsi->Dsi0, kDsiBasicCtl0) & 1u) == 0u) break;
        DelayUs(10u);
    }
    SetBits32(dsi->Dsi0, kDsiBasicCtl0, 0u, 1u, 0u);

    for (SIZE_T i = 0u; i < pktLen; ++i) {
        WRITE_REGISTER_UCHAR(dsi->Dsi0 + kDsiCmdTx + i, pkt[i]);
    }
    SetBits32(dsi->Dsi0, kDsiCmdCtl, 0u, 8u, static_cast<ULONG>(pktLen - 1u));
    DsiStartInst(dsi->Dsi0, false);

    for (ULONG t = 0u; t < 500u; ++t) {
        if ((Rd32(dsi->Dsi0, kDsiBasicCtl0) & 1u) == 0u) return STATUS_SUCCESS;
        DelayUs(10u);
    }
    return STATUS_IO_TIMEOUT;
}

NTSTATUS DsiHwApplyMode(
    SUNXI_DSI_HW *dsi,
    ULONG dispIndex,
    ULONG refHz,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch,
    bool sendPanelInit)
{
    if (!dsi || !dsi->Mapped || !mode) return STATUS_INVALID_PARAMETER;
    if (refHz != 24000000u && refHz != 26000000u) refHz = 24000000u;

    DSI_DISPLL_CONFIG pll = {};
    DSI_TIMING_PARAMS tp = {};
    if (!DsiCalcDispll(refHz, mode->hz, dsi->Lanes, dsi->Format, dsi->Mode, &pll) ||
        !DsiCalcTimingParams(mode, dsi->Lanes, dsi->Format, dsi->Mode, &tp)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
    }

    /* Program DE352 mixer -> TCON-LCD0 (mux index 0). */
    PipelineProgramDeMixer(dsi->De, dispIndex, 0u, mode, fbPhys, pitch, 1u);

    NTSTATUS s = DsiPhyEnableAndLock(dsi, &pll);
    if (!NT_SUCCESS(s)) return s;

    ProgramDsiController(dsi, mode, &tp);
    if (sendPanelInit) {
        RunPanelInitSequence(dsi);
    }
    ProgramTconLcd0(dsi, mode, &tp);
    DsiStartInst(dsi->Dsi0, true);
    dsi->Running = true;
    return STATUS_SUCCESS;
}

NTSTATUS DsiHwSetDpms(
    SUNXI_DSI_HW *dsi,
    bool on,
    ULONG dispIndex,
    ULONG refHz,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch)
{
    if (!dsi || !dsi->Mapped || !dsi->Dsi0) return STATUS_SUCCESS;
    if (!on) {
        /* Exit HS video loop cleanly via jump_cfg0 enable, then DISPOFF + SLPIN + gate off */
        SetBits32(dsi->Dsi0, kDsiJumpCfg0, 28u, 1u, 1u);
        DelayUs(30000u);
        const UCHAR dispoff = 0x28u;
        const UCHAR slpin   = 0x10u;
        (void)DsiHwSendLpPacket(dsi, 0u, DSI_DT_DCS_WR_0P, &dispoff, 1u);
        DelayUs(20000u);
        (void)DsiHwSendLpPacket(dsi, 0u, DSI_DT_DCS_WR_0P, &slpin, 1u);
        DelayUs(120000u);

        SetBits32(dsi->TconLcd0, kLcdTcon0Ctl, 31u, 1u, 0u);
        Wr32(dsi->TconLcd0, kLcdDclk, 0u);
        SetBits32(dsi->Vo0, kVo0ClkGate, 16u, 1u, 0u);
        DsiPhyDisable(dsi);
        dsi->Running = false;
        return STATUS_SUCCESS;
    }
    return DsiHwApplyMode(dsi, dispIndex, refHz, mode, fbPhys, pitch, true);
}

NTSTATUS DsiHwApplyLvdsMode(
    SUNXI_DSI_HW *dsi,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    const TCON_LVDS_CONFIG *lvds,
    ULONGLONG fbPhys,
    ULONG pitch)
{
    if (!dsi || !dsi->Mapped || !dsi->De || !dsi->TconLcd0 || !mode || !lvds) {
        return STATUS_INVALID_PARAMETER;
    }
    constexpr ULONG kLcdLvdsIf   = 0x84u;
    constexpr ULONG kLcdLvdsAna0 = 0x220u;
    constexpr ULONG kLcdLvdsAna1 = 0x224u;

    PipelineProgramDeMixer(dsi->De, dispIndex, 0u, mode, fbPhys, pitch, 1u);
    Wr32(dsi->TconLcd0, kLcdTcon0Ctl, 0u);
    Wr32(dsi->TconLcd0, kLcdGint0, 0u);
    Wr32(dsi->TconLcd0, kLcdGctl, 1u << 31);
    Wr32(dsi->TconLcd0, kLcdBasic0, lvds->tcon_basic0);
    Wr32(dsi->TconLcd0, kLcdBasic1, lvds->tcon_basic1);
    Wr32(dsi->TconLcd0, kLcdBasic2, lvds->tcon_basic2);
    Wr32(dsi->TconLcd0, kLcdBasic3, lvds->tcon_basic3);
    Wr32(dsi->TconLcd0, kLcdLvdsIf, lvds->lvds_if_reg);
    Wr32(dsi->TconLcd0, kLcdLvdsAna0, lvds->lvds_ana0_reg);
    Wr32(dsi->TconLcd0, kLcdLvdsAna1, lvds->lvds_ana1_reg);
    Wr32(dsi->TconLcd0, kLcdDclk, (0xFu << 28) | (lvds->dclk_div & 0x7Fu));
    Wr32(dsi->TconLcd0, kLcdIoTri, 0u);
    Wr32(dsi->TconLcd0, kLcdTcon0Ctl, (1u << 31) | (1u << 24)); /* HV/LVDS interface */
    dsi->Running = true;
    return STATUS_SUCCESS;
}

NTSTATUS DsiHwApplyRgbMode(
    SUNXI_DSI_HW *dsi,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    const TCON_RGB_CONFIG *rgb,
    ULONGLONG fbPhys,
    ULONG pitch)
{
    if (!dsi || !dsi->Mapped || !dsi->De || !dsi->TconLcd0 || !mode || !rgb) {
        return STATUS_INVALID_PARAMETER;
    }
    constexpr ULONG kLcdHvIf  = 0x58u;
    constexpr ULONG kLcdIoPol = 0x88u;

    PipelineProgramDeMixer(dsi->De, dispIndex, 0u, mode, fbPhys, pitch, 1u);
    Wr32(dsi->TconLcd0, kLcdTcon0Ctl, 0u);
    Wr32(dsi->TconLcd0, kLcdGint0, 0u);
    Wr32(dsi->TconLcd0, kLcdGctl, 1u << 31);
    Wr32(dsi->TconLcd0, kLcdBasic0, rgb->tcon_basic0);
    Wr32(dsi->TconLcd0, kLcdBasic1, rgb->tcon_basic1);
    Wr32(dsi->TconLcd0, kLcdBasic2, rgb->tcon_basic2);
    Wr32(dsi->TconLcd0, kLcdBasic3, rgb->tcon_basic3);
    Wr32(dsi->TconLcd0, kLcdHvIf, rgb->hv_if_reg);
    Wr32(dsi->TconLcd0, kLcdIoPol, rgb->io_pol_reg);
    Wr32(dsi->TconLcd0, kLcdDclk, (0xFu << 28) | 4u);
    Wr32(dsi->TconLcd0, kLcdIoTri, 0u);
    Wr32(dsi->TconLcd0, kLcdTcon0Ctl, (1u << 31)); /* HV parallel RGB */
    dsi->Running = true;
    return STATUS_SUCCESS;
}

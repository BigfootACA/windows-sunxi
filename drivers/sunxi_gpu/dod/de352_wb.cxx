/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * de352_wb.cxx - Allwinner A733 (sun60iw2) DE352 Hardware Write-Back (RTWB).
 *
 * Register offsets and programming sequence verified against Allwinner A733
 * Linux BSP (drivers/drm/sunxi_device/hardware/lowlevel_de/de_top.c and
 * wb/de_wb.c, wb/de_wb_type.h).
 */
#include "de352_wb.hxx"

namespace {

/* DE352 Top registers (relative to DE base 0x05000000) */
constexpr ULONG kDeResetOffset       = 0x008000u;
constexpr ULONG kDeClkOffset         = 0x008004u;
constexpr ULONG kDeMbusClkOffset     = 0x008008u;
constexpr ULONG kDeRtwbCtlOffset     = 0x008020u;
constexpr ULONG kDeRtwbMuxV2Offset   = 0x008024u;
constexpr ULONG kDeClkWbBit          = 16u; /* disp_clk_shift(4) * DE_CLK_WB(4) */
constexpr ULONG kDeRtwbTimingShift   = 4u;  /* 0 = TIMING_FROM_TCON, 1 = SELF_GENERATED */

/* DE352 RTWB register block base (DE_TOP_RTWB_OFFSET 0x010000 + RTWB_WB_OFFSET 0x01000) */
constexpr ULONG kWbBase              = 0x011000u;

/* WB registers (relative to kWbBase, matching struct wb_reg) */
constexpr ULONG kWbGctrl             = 0x0000u;
constexpr ULONG kWbSize              = 0x0004u;
constexpr ULONG kWbCropCoord         = 0x0008u;
constexpr ULONG kWbCropSize          = 0x000Cu;
constexpr ULONG kWbAddrA0            = 0x0010u;
constexpr ULONG kWbAddrA1            = 0x0014u;
constexpr ULONG kWbAddrA2            = 0x0018u;
constexpr ULONG kWbAddrAh            = 0x001Cu;
constexpr ULONG kWbAddrB0            = 0x0020u;
constexpr ULONG kWbAddrB1            = 0x0024u;
constexpr ULONG kWbAddrB2            = 0x0028u;
constexpr ULONG kWbAddrBh            = 0x002Cu;
constexpr ULONG kWbPitch0            = 0x0030u;
constexpr ULONG kWbPitch1            = 0x0034u;
constexpr ULONG kWbAddrSwitch        = 0x0040u;
constexpr ULONG kWbFmt               = 0x0044u;
constexpr ULONG kWbIntr              = 0x0048u;
constexpr ULONG kWbStatus            = 0x004Cu;
constexpr ULONG kWbSftm              = 0x0050u;
constexpr ULONG kWbBypass            = 0x0054u;
constexpr ULONG kWbBwc               = 0x0058u;
constexpr ULONG kWbCsHorz            = 0x0070u;
constexpr ULONG kWbCsVert            = 0x0074u;
constexpr ULONG kWbFsInSize          = 0x0080u;
constexpr ULONG kWbFsOutSize         = 0x0084u;
constexpr ULONG kWbFsHStep           = 0x0088u;
constexpr ULONG kWbFsVStep           = 0x008Cu;
constexpr ULONG kWbCscCtl            = 0x0090u;
constexpr ULONG kWbCscD0             = 0x0094u;
constexpr ULONG kWbCscD1             = 0x0098u;
constexpr ULONG kWbCscD2             = 0x009Cu;
constexpr ULONG kWbCscC0             = 0x00A0u; /* 4 dwords */
constexpr ULONG kWbCscC1             = 0x00B0u; /* 4 dwords */
constexpr ULONG kWbCscC2             = 0x00C0u; /* 4 dwords */
constexpr ULONG kWbYhCoeff           = 0x0200u; /* 16 dwords */
constexpr ULONG kWbChCoeff           = 0x0280u; /* 16 dwords */

constexpr ULONG kWbMaxLineBuf        = 2048u;
constexpr ULONG kWbLocFracBits       = 18u;

/* Lanczos-2 16-phase fine-scaler coefficient tables from Allwinner BSP de_wb.c */
constexpr ULONG kLan2TabUp[16] = {
    0x00004000u, 0x00033ffeu, 0x00063efcu, 0x000a3bfbu,
    0xff0f37fbu, 0xfe1433fbu, 0xfd192ffbu, 0xfd1f29fbu,
    0xfc2424fcu, 0xfb291ffdu, 0xfb2f19fdu, 0xfb3314feu,
    0xfb370fffu, 0xfb3b0a00u, 0xfc3e0600u, 0xfe3f0300u,
};

constexpr ULONG kLan2TabDown[16] = {
    0x000e240eu, 0x0010240cu, 0x0013230au, 0x00142309u,
    0x00162208u, 0x01182106u, 0x011a2005u, 0x021b1f04u,
    0x031d1d03u, 0x041e1c02u, 0x05201a01u, 0x06211801u,
    0x07221601u, 0x09231400u, 0x0a231300u, 0x0c231100u,
};

/*
 * BT.709 RGB (0..255) -> YCbCr limited (Y:16..235, Cb/Cr:16..240)
 * Verified on A733 DE352 silicon:
 *   - 3x3 matrix coefficients are 20-bit signed 2's complement Q17 (1.0 = 0x20000).
 *   - c[3] output constants are 10-bit unsigned offsets (16*4 = 0x040, 128*4 = 0x200).
 *   - DE352 WB CSC channel order for NV12 (0xD) is row 0 = Y, row 1 = Cr (V), row 2 = Cb (U).
 */
constexpr ULONG kBt709Rgb2YuvC0[4] = { 0x00005d7cu, 0x00013a7du, 0x00001fbfu, 0x00000040u }; /* Y  + 16  */
constexpr ULONG kBt709Rgb2YuvC1[4] = { 0x0000e0e1u, 0x000f33beu, 0x000feb61u, 0x00000200u }; /* Cr + 128 */
constexpr ULONG kBt709Rgb2YuvC2[4] = { 0x000fcc78u, 0x000f52a7u, 0x0000e0e1u, 0x00000200u }; /* Cb + 128 */

inline ULONG Rd32(PUCHAR base, ULONG off)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32(PUCHAR base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

bool IsYuvFormat(DE352_WB_FORMAT fmt)
{
    return fmt == De352WbFmtYuv420P || fmt == De352WbFmtNv21 || fmt == De352WbFmtNv12;
}

bool IsValidFormat(DE352_WB_FORMAT fmt)
{
    switch (fmt) {
    case De352WbFmtRgb888:
    case De352WbFmtBgr888:
    case De352WbFmtArgb8888:
    case De352WbFmtAbgr8888:
    case De352WbFmtBgra8888:
    case De352WbFmtRgba8888:
    case De352WbFmtYuv420P:
    case De352WbFmtNv21:
    case De352WbFmtNv12:
        return true;
    default:
        return false;
    }
}

VOID Delay1Ms()
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL; /* 1 ms relative */
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

} // namespace

NTSTATUS De352WritebackCapture(
    PUCHAR deBase,
    const DE352_WB_REQUEST *req,
    DE352_WB_RESULT *outResult)
{
    if (outResult) RtlZeroMemory(outResult, sizeof(*outResult));
    if (!deBase || !req) return STATUS_INVALID_PARAMETER;
    if (req->DispIndex > 1u || !IsValidFormat(req->Format)) return STATUS_INVALID_PARAMETER;
    if (req->InWidth == 0u || req->InHeight == 0u ||
        req->OutWidth == 0u || req->OutHeight == 0u ||
        req->OutWidth > kWbMaxLineBuf) {
        return STATUS_INVALID_PARAMETER;
    }
    if (req->OutPhys[0] == 0ULL || req->OutPitch[0] == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    const bool isYuv = IsYuvFormat(req->Format);
    if (isYuv && (req->OutPhys[1] == 0ULL || req->OutPitch[1] == 0u)) {
        return STATUS_INVALID_PARAMETER;
    }

    const ULONG cropX = req->CropX;
    const ULONG cropY = req->CropY;
    const ULONG cropW = req->CropWidth ? req->CropWidth : (req->InWidth - cropX);
    const ULONG cropH = req->CropHeight ? req->CropHeight : (req->InHeight - cropY);
    if (cropX >= req->InWidth || cropY >= req->InHeight ||
        cropW == 0u || cropH == 0u ||
        cropX + cropW > req->InWidth || cropY + cropH > req->InHeight) {
        return STATUS_INVALID_PARAMETER;
    }
    /* DE352 WB supports 1:1 and downscale (no upscaling). */
    if (cropW < req->OutWidth || cropH < req->OutHeight) {
        return STATUS_INVALID_PARAMETER;
    }

    /* 1. Enable WB module clock & deassert WB reset in DE352 TOP (bit 16). */
    ULONG clk = Rd32(deBase, kDeClkOffset);
    Wr32(deBase, kDeClkOffset, clk | (1u << kDeClkWbBit) | 0x10000u);

    ULONG rst = Rd32(deBase, kDeResetOffset);
    Wr32(deBase, kDeResetOffset, rst | (1u << kDeClkWbBit) | 0x10000u);

    /* Ensure MBUS clock & reset are active. */
    ULONG mbus = Rd32(deBase, kDeMbusClkOffset);
    Wr32(deBase, kDeMbusClkOffset, mbus | 0x11u);

    /* 2. Configure RTWB timing and source mux. */
    const ULONG flags = req->Flags;
    const bool selfTiming = (flags & 0x04u) != 0u;
    const bool rtwbStart  = (flags & 0x02u) != 0u || selfTiming;
    const bool noAutoGate = (flags & 0x08u) != 0u;
    const bool setUrgency = (flags & 0x10u) != 0u;
    const bool noVblank   = (flags & 0x20u) != 0u;
    const bool useRtmxRcq = (flags & 0x40u) != 0u;
    const bool useRtwbRcq = (flags & 0x80u) != 0u;

    if (setUrgency) {
        ULONG urg = Rd32(deBase, 0x008080u);
        Wr32(deBase, 0x008080u, (urg & 0xFFFFu) | (2048u << 16));
        ULONG ac = Rd32(deBase, 0x00810Cu + req->DispIndex * 0x40u);
        Wr32(deBase, 0x00810Cu + req->DispIndex * 0x40u, ac | 1u);
    }

    ULONG rtwbCtl = Rd32(deBase, kDeRtwbCtlOffset);
    rtwbCtl &= ~((1u << kDeRtwbTimingShift) | 1u);
    if (selfTiming) {
        rtwbCtl |= (1u << kDeRtwbTimingShift);
    }
    Wr32(deBase, kDeRtwbCtlOffset, rtwbCtl);

    ULONG rtwbMux = Rd32(deBase, kDeRtwbMuxV2Offset);
    const ULONG muxVal = (req->DispIndex * 2u) + (req->FromDisp ? 1u : 0u);
    rtwbMux = (rtwbMux & ~0x7u) | (muxVal & 0x7u);
    Wr32(deBase, kDeRtwbMuxV2Offset, rtwbMux);

    KeMemoryBarrier();

    /*
     * Optional atomic RCQ path (matching Allwinner A733 sunxi_de.c RCQ_MODE):
     * Build a 1-page contiguous RCQ header + shadow wb_reg buffer so DE352's
     * RCQ engine latches WB registers atomically on the hardware VSYNC edge.
     */
    PUCHAR rcqMem = nullptr;
    ULONGLONG rcqPhys = 0ULL;
    if (useRtmxRcq || useRtwbRcq) {
        PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
        high.QuadPart = 0xFFFFFFFFLL;
        rcqMem = static_cast<PUCHAR>(
            MmAllocateContiguousMemorySpecifyCache(4096u, low, high, boundary, MmWriteCombined));
        if (!rcqMem) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(rcqMem, 4096u);
        rcqPhys = static_cast<ULONGLONG>(MmGetPhysicalAddress(rcqMem).QuadPart);
    }

    /* Shadow register block at rcqMem + 0x400 (32-byte aligned) when RCQ is used. */
    PUCHAR regDst = rcqMem ? (rcqMem + 0x400u) : (deBase + kWbBase);
    auto SetReg = [&](ULONG off, ULONG val) {
        if (rcqMem) {
            *reinterpret_cast<volatile ULONG *>(regDst + off) = val;
        } else {
            Wr32(deBase + kWbBase, off, val);
        }
    };

    /* 3. Cleanly reset WB, release reset, and clear stale status bits. */
    PUCHAR wb = deBase + kWbBase;
    Wr32(wb, kWbGctrl, 0x10000010u); /* auto_gate_en=1, soft_reset=1 */
    KeMemoryBarrier();
    KeStallExecutionProcessor(20);
    Wr32(wb, kWbGctrl, 0x10000000u); /* auto_gate_en=1, wb_en=0 */
    KeMemoryBarrier();
    Wr32(wb, kWbIntr, 0u);
    Wr32(wb, kWbStatus, 0x71u); /* W1C clear irq, finish, overflow, timeout */

    /* 4. Geometry & crop window. (gctrl stays wb_en=0 in CTL; WB_REG_BLK_START writes wb_en=1 LAST!) */
    SetReg(kWbGctrl,     noAutoGate ? 0x00000000u : 0x10000000u);
    SetReg(kWbSize,      (req->InWidth - 1u) | ((req->InHeight - 1u) << 16));
    SetReg(kWbCropCoord, cropX | (cropY << 16));
    SetReg(kWbCropSize,  (cropW - 1u) | ((cropH - 1u) << 16));
    SetReg(kWbSftm,      0x20u);

    /* 5. Output physical addresses (full 40-bit) & strides. */
    SetReg(kWbAddrA0, static_cast<ULONG>(req->OutPhys[0] & 0xFFFFFFFFULL));
    SetReg(kWbAddrA1, static_cast<ULONG>(req->OutPhys[1] & 0xFFFFFFFFULL));
    SetReg(kWbAddrA2, static_cast<ULONG>(req->OutPhys[2] & 0xFFFFFFFFULL));
    const ULONG hAddr =
        (static_cast<ULONG>((req->OutPhys[0] >> 32) & 0xFFULL)) |
        (static_cast<ULONG>((req->OutPhys[1] >> 32) & 0xFFULL) << 8) |
        (static_cast<ULONG>((req->OutPhys[2] >> 32) & 0xFFULL) << 16);
    SetReg(kWbAddrAh, hAddr);
    SetReg(kWbAddrB0, 0u);
    SetReg(kWbAddrB1, 0u);
    SetReg(kWbAddrB2, 0u);
    SetReg(kWbAddrBh, 0u);
    SetReg(kWbPitch0, req->OutPitch[0]);
    SetReg(kWbPitch1, req->OutPitch[1]);
    SetReg(kWbAddrSwitch, 0u);
    SetReg(kWbFmt, static_cast<ULONG>(req->Format) & 0xFu);
    SetReg(kWbBwc, 0u);

    /* 6. Coarse scaler (used when crop > 2 * out OR cropW > 2048 fine-scaler linebuf). */
    ULONG bypass = 0u;
    ULONG csOutW0 = cropW;
    ULONG csOutH0 = cropH;
    const bool needCs = (cropW > kWbMaxLineBuf) ||
                        (cropW > (req->OutWidth << 1)) ||
                        (cropH > (req->OutHeight << 1));
    if (needCs) {
        if (cropW > (req->OutWidth << 1)) {
            csOutW0 = req->OutWidth << 1;
        }
        if (csOutW0 > kWbMaxLineBuf) {
            csOutW0 = kWbMaxLineBuf;
        }
        if (cropH > (req->OutHeight << 1)) {
            csOutH0 = req->OutHeight << 1;
        }
        SetReg(kWbCsHorz, cropW | (csOutW0 << 16));
        SetReg(kWbCsVert, cropH | (csOutH0 << 16));
        bypass |= 0x2u;
    } else {
        SetReg(kWbCsHorz, 0u);
        SetReg(kWbCsVert, 0u);
    }

    /* 7. Fine scaler (16-phase Lanczos-2). */
    const ULONG csOutW1 = csOutW0;
    const ULONG csOutH1 = csOutH0;
    const ULONG fsOutW0 = req->OutWidth;
    const ULONG fsOutH0 = req->OutHeight;
    const ULONG fsOutW1 = isYuv ? (req->OutWidth >> 1) : req->OutWidth;
    const ULONG fsOutH1 = isYuv ? (req->OutHeight >> 1) : req->OutHeight;

    if (csOutW0 == fsOutW0 && csOutH0 == fsOutH0 &&
        csOutW1 == fsOutW1 && csOutH1 == fsOutH1) {
        SetReg(kWbFsHStep, 1u << 20);
        SetReg(kWbFsVStep, 1u << 20);
    } else {
        bypass |= 0x4u;
        const ULONGLONG stepH = (static_cast<ULONGLONG>(csOutW0) << kWbLocFracBits) / req->OutWidth;
        const ULONGLONG stepV = (static_cast<ULONGLONG>(csOutH0) << kWbLocFracBits) / req->OutHeight;
        const ULONG hIntg = static_cast<ULONG>(stepH >> kWbLocFracBits);
        const ULONG hFrac = static_cast<ULONG>(stepH & ((1ULL << kWbLocFracBits) - 1ULL));
        const ULONG vIntg = static_cast<ULONG>(stepV >> kWbLocFracBits);
        const ULONG vFrac = static_cast<ULONG>(stepV & ((1ULL << kWbLocFracBits) - 1ULL));
        SetReg(kWbFsHStep, (hFrac << 2) | (hIntg << 20));
        SetReg(kWbFsVStep, (vFrac << 2) | (vIntg << 20));

        const bool downY = (csOutW0 > fsOutW0);
        const bool downC = (csOutW1 > fsOutW1);
        for (ULONG i = 0; i < 16u; ++i) {
            SetReg(kWbYhCoeff + i * 4u, downY ? kLan2TabDown[i] : kLan2TabUp[i]);
            SetReg(kWbChCoeff + i * 4u, downC ? kLan2TabDown[i] : kLan2TabUp[i]);
        }
    }
    SetReg(kWbBypass,    bypass);
    SetReg(kWbFsInSize,  (csOutW0 - 1u) | ((csOutH0 - 1u) << 16));
    SetReg(kWbFsOutSize, (req->OutWidth - 1u) | ((req->OutHeight - 1u) << 16));

    /* 8. CSC: bypass for RGB outputs, BT.709 RGB->YUV for NV12/NV21/YUV420P. */
    if (isYuv) {
        SetReg(kWbCscCtl, 1u);
        SetReg(kWbCscD0, 0u);
        SetReg(kWbCscD1, 0u);
        SetReg(kWbCscD2, 0u);
        for (ULONG i = 0; i < 4u; ++i) {
            SetReg(kWbCscC0 + i * 4u, kBt709Rgb2YuvC0[i]);
            SetReg(kWbCscC1 + i * 4u, kBt709Rgb2YuvC1[i]);
            SetReg(kWbCscC2 + i * 4u, kBt709Rgb2YuvC2[i]);
        }
    } else {
        SetReg(kWbCscCtl, 0u);
    }

    KeMemoryBarrier();

    /*
     * 9. Arm WB either atomically via DE352 RCQ or via direct AHB at VBLANK.
     */
    const ULONG rtmxStsOff = 0x008104u + req->DispIndex * 0x40u;
    const ULONG rcqCtlOff  = useRtwbRcq ? 0x008210u : (0x008110u + req->DispIndex * 0x40u);
    if (rcqMem) {
        /* 4 RCQ descriptors (64 bytes, 2-aligned): CTL, COEFF0, COEFF1, START (written LAST!) */
        struct DeRcqHead {
            ULONG low_addr;
            ULONG dw0;        /* bits[23:0]=len, bits[31:24]=high_addr */
            ULONG dirty;      /* bit 0 = 1 */
            ULONG reg_offset; /* offset from DE base */
        };
        auto *hd = reinterpret_cast<volatile DeRcqHead *>(rcqMem);
        const ULONGLONG pCtl   = rcqPhys + 0x400u;
        const ULONGLONG pC0    = rcqPhys + 0x600u;
        const ULONGLONG pC1    = rcqPhys + 0x680u;
        const ULONGLONG pStart = rcqPhys + 0x4E0u;
        *reinterpret_cast<volatile ULONG *>(rcqMem + 0x4E0u) =
            noAutoGate ? 0x00000001u : 0x10000001u;

        hd[0].low_addr   = static_cast<ULONG>(pCtl & 0xFFFFFFFFULL);
        hd[0].dw0        = 0xD0u | (static_cast<ULONG>((pCtl >> 32) & 0xFFULL) << 24);
        hd[0].dirty      = 1u;
        hd[0].reg_offset = kWbBase;

        hd[1].low_addr   = static_cast<ULONG>(pC0 & 0xFFFFFFFFULL);
        hd[1].dw0        = 0x40u | (static_cast<ULONG>((pC0 >> 32) & 0xFFULL) << 24);
        hd[1].dirty      = (bypass & 0x4u) ? 1u : 0u;
        hd[1].reg_offset = kWbBase + kWbYhCoeff;

        hd[2].low_addr   = static_cast<ULONG>(pC1 & 0xFFFFFFFFULL);
        hd[2].dw0        = 0x40u | (static_cast<ULONG>((pC1 >> 32) & 0xFFULL) << 24);
        hd[2].dirty      = (bypass & 0x4u) ? 1u : 0u;
        hd[2].reg_offset = kWbBase + kWbChCoeff;

        hd[3].low_addr   = static_cast<ULONG>(pStart & 0xFFFFFFFFULL);
        hd[3].dw0        = 0x04u | (static_cast<ULONG>((pStart >> 32) & 0xFFULL) << 24);
        hd[3].dirty      = 1u;
        hd[3].reg_offset = kWbBase;

        KeMemoryBarrier();
        Wr32(wb, kWbStatus, 0x71u);
        Wr32(deBase, rtmxStsOff, 0x0Cu); /* W1C RCQ_FINISH | RCQ_ACCEPT */
        Wr32(deBase, rcqCtlOff + 0x4u, static_cast<ULONG>(rcqPhys & 0xFFFFFFFFULL));
        Wr32(deBase, rcqCtlOff + 0x8u, static_cast<ULONG>((rcqPhys >> 32) & 0xFFULL));
        Wr32(deBase, rcqCtlOff + 0xCu, 4u * sizeof(DeRcqHead));
        KeMemoryBarrier();
        /* Wait for DE active video (de_busy bit 4 == 1) per de_top_set_rcq_update */
        const ULONGLONG busyDl = KeQueryInterruptTime() + 400000ULL;
        while (KeQueryInterruptTime() < busyDl) {
            if ((Rd32(deBase, rtmxStsOff) & 0x10u) != 0u) break;
            KeStallExecutionProcessor(50);
        }
        Wr32(deBase, rcqCtlOff, 1u); /* rcq_update = 1 */
        KeMemoryBarrier();
    } else {
        /* Make sure kWbGctrl wasn't written prematurely before VBLANK */
        Wr32(wb, kWbGctrl, 0x10000000u);
        if (!noVblank && !selfTiming) {
            Wr32(deBase, rtmxStsOff, 1u); /* W1C FRAME_END bit 0 */
            KeMemoryBarrier();
            const ULONGLONG vblankDeadline = KeQueryInterruptTime() + 450000ULL;
            while (KeQueryInterruptTime() < vblankDeadline) {
                if ((Rd32(deBase, rtmxStsOff) & 1u) != 0u) {
                    break;
                }
                KeStallExecutionProcessor(100);
            }
        }
        Wr32(wb, kWbStatus, 0x71u);
        KeMemoryBarrier();
        Wr32(wb, kWbGctrl, noAutoGate ? 0x00000001u : 0x10000001u);
        if (rtwbStart) {
            Wr32(deBase, kDeRtwbCtlOffset, rtwbCtl | 1u);
        }
        KeMemoryBarrier();
    }

    /* 10. Poll WB status for completion: ONLY bit 4 (finish) is success; 0x60 is error. */
    const ULONGLONG tArm = KeQueryInterruptTime();
    const ULONG timeoutMs = (req->TimeoutMs >= 10u && req->TimeoutMs <= 1000u) ? req->TimeoutMs : 120u;
    const ULONGLONG deadline = tArm + static_cast<ULONGLONG>(timeoutMs) * 10000ULL;
    ULONG rawSt = 0u;
    NTSTATUS status = STATUS_IO_TIMEOUT;

    for (;;) {
        rawSt = Rd32(wb, kWbStatus);
        if ((rawSt & 0x10u) != 0u) { /* finish */
            status = STATUS_SUCCESS;
            break;
        }
        if ((rawSt & 0x60u) != 0u) { /* overflow | timeout */
            status = STATUS_DEVICE_DATA_ERROR;
            break;
        }
        if (KeQueryInterruptTime() >= deadline) {
            break;
        }
        Delay1Ms();
    }

    /* 11. Stop WB first, disarm RCQ, then clear status so live scanout stays untouched. */
    if (rcqMem) {
        Wr32(deBase, rcqCtlOff, 0u);
    }
    if (rtwbStart) {
        Wr32(deBase, kDeRtwbCtlOffset, rtwbCtl & ~1u);
    }
    Wr32(wb, kWbGctrl, 0x20000010u); /* clk_gate=1, soft_reset=1 */
    KeMemoryBarrier();
    KeStallExecutionProcessor(50);
    Wr32(wb, kWbStatus, 0x71u);
    KeMemoryBarrier();

    if (rcqMem) {
        MmFreeContiguousMemory(rcqMem);
    }

    const ULONGLONG tEnd = KeQueryInterruptTime();
    if (outResult) {
        outResult->RawStatus = rawSt;
        outResult->ElapsedUs = static_cast<ULONG>((tEnd - tArm) / 10ULL);
    }
    return status;
}

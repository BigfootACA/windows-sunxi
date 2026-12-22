/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dp_pipeline_internal.hxx"

namespace sunxi_dp_pipeline {

/* Trilinear DP 1.4 register offsets (kTrVideoStreamEn in internal header). */
static constexpr ULONG kTrLinkBwSet           = 0x000u;
static constexpr ULONG kTrLaneCountSet        = 0x004u;
static constexpr ULONG kTrEnhancedFrameEn     = 0x008u;
static constexpr ULONG kTrTrainingPatternSet  = 0x00Cu;
static constexpr ULONG kTrScramblingDisable   = 0x014u;
static constexpr ULONG kTrCapabilityConfig    = 0x01Cu;
static constexpr ULONG kTrTxOutputEn          = 0x080u;
static constexpr ULONG kTrSoftReset           = 0x090u;
static constexpr ULONG kTrInputSourceEn       = 0x094u;
static constexpr ULONG kTrAuxCommand          = 0x100u;
static constexpr ULONG kTrAuxWriteFifo        = 0x104u;
static constexpr ULONG kTrAuxAddress          = 0x108u;
static constexpr ULONG kTrAuxClockDivider     = 0x10Cu;
static constexpr ULONG kTrAuxReplyTimeoutIntv = 0x110u;
static constexpr ULONG kTrHpdInputState       = 0x128u;
static constexpr ULONG kTrInterruptState      = 0x130u;
static constexpr ULONG kTrAuxReplyDataFifo    = 0x134u;
static constexpr ULONG kTrAuxReplyCode        = 0x138u;
static constexpr ULONG kTrInterruptCause      = 0x140u;
static constexpr ULONG kTrInterruptMask       = 0x144u;
static constexpr ULONG kTrAuxStatus           = 0x14Cu;
static constexpr ULONG kTrGpHostTimer         = 0x158u;
static constexpr ULONG kTrSecondStreamEn      = 0x804u;
static constexpr ULONG kTrSecondDataWindow    = 0x808u;
static constexpr ULONG kTrMainHtotal          = 0x820u;
static constexpr ULONG kTrMainVtotal          = 0x824u;
static constexpr ULONG kTrMainPolar           = 0x828u;
static constexpr ULONG kTrMainHsw             = 0x82Cu;
static constexpr ULONG kTrMainVsw             = 0x830u;
static constexpr ULONG kTrMainHres            = 0x834u;
static constexpr ULONG kTrMainVres            = 0x838u;
static constexpr ULONG kTrMainHstart          = 0x83Cu;
static constexpr ULONG kTrMainVstart          = 0x840u;
static constexpr ULONG kTrMainMisc0           = 0x844u;
static constexpr ULONG kTrMvid                = 0x84Cu;
static constexpr ULONG kTrTuConfig            = 0x850u;
static constexpr ULONG kTrNvid                = 0x854u;
static constexpr ULONG kTrUserPixelCnt        = 0x858u;
static constexpr ULONG kTrUserDataCnt         = 0x85Cu;
static constexpr ULONG kTrMainInterlace       = 0x860u;

/* AUX command codes */
static constexpr ULONG kAuxCmdNativeRead      = (0x09u << 8);
static constexpr ULONG kAuxCmdNativeWrite     = (0x08u << 8);
static constexpr ULONG kAuxCmdI2cRead         = (0x01u << 8);
static constexpr ULONG kAuxCmdI2cWrite        = (0x00u << 8);
static constexpr ULONG kAuxCmdI2cReadMot      = (0x05u << 8);
static constexpr ULONG kAuxCmdI2cWriteMot     = (0x04u << 8);

/* AUX status / reply bits */
static constexpr ULONG kAuxStatReplyRecv      = (1u << 0);
static constexpr ULONG kAuxStatReqInProgress  = (1u << 2);
static constexpr ULONG kAuxStatReplyErr       = (1u << 3);
static constexpr ULONG kIrqReplyTimeout       = (1u << 3);

/* VO1 TCON-TOP1 offsets */
static constexpr ULONG kVo1TvSetup            = 0x00u;
static constexpr ULONG kVo1ClkGate            = 0x20u;

/* TCON-TV1 offsets (same layout as TCON-TV0) */
static constexpr ULONG kTvGctl                = 0x00u;
static constexpr ULONG kTvInt                 = 0x04u;
static constexpr ULONG kTvSrc                 = 0x40u;
static constexpr ULONG kTvIoPol               = 0x88u;
static constexpr ULONG kTvIoTri               = 0x8Cu;
static constexpr ULONG kTvCtl                 = 0x90u;
static constexpr ULONG kTvBasic1              = 0x98u;
static constexpr ULONG kTvBasic2              = 0x9Cu;
static constexpr ULONG kTvBasic3              = 0xA0u;
static constexpr ULONG kTvBasic4              = 0xA4u;
static constexpr ULONG kTvBasic5              = 0xA8u;

/* Single low-level Trilinear AUX transaction (up to 16 bytes). */
static NTSTATUS AuxXferOnce(
    SUNXI_DP_HW *dp,
    ULONG cmdCode,
    ULONG addr,
    ULONG len,
    UCHAR *buf,
    bool isWrite)
{
    if (!dp->Edp || len == 0u || len > 16u) return STATUS_INVALID_PARAMETER;

    /* Wait for prior AUX request to finish */
    bool ready = false;
    for (ULONG t = 0u; t < 5000u; ++t) {
        if ((Rd32(dp->Edp, kTrAuxStatus) & kAuxStatReqInProgress) == 0u) {
            ready = true;
            break;
        }
        DelayUs(5u);
    }
    if (!ready) return STATUS_IO_TIMEOUT;

    /* Clear stale interrupt cause */
    (void)Rd32(dp->Edp, kTrInterruptCause);
    Wr32(dp->Edp, kTrAuxAddress, addr);
    if (isWrite) {
        for (ULONG i = 0u; i < len; ++i) {
            Wr32(dp->Edp, kTrAuxWriteFifo, buf[i]);
        }
    }
    Wr32(dp->Edp, kTrAuxCommand, cmdCode | (len - 1u));

    for (ULONG t = 0u; t < 5000u; ++t) {
        ULONG st = Rd32(dp->Edp, kTrAuxStatus);
        ULONG irq = Rd32(dp->Edp, kTrInterruptState);
        if ((irq & kIrqReplyTimeout) != 0u) return STATUS_IO_TIMEOUT;
        if ((st & kAuxStatReplyErr) != 0u)  return STATUS_IO_DEVICE_ERROR;
        if ((st & kAuxStatReplyRecv) != 0u) {
            ULONG reply = Rd32(dp->Edp, kTrAuxReplyCode) & 0x0Fu;
            if (reply == 0u) {
                if (!isWrite) {
                    for (ULONG i = 0u; i < len; ++i) {
                        buf[i] = static_cast<UCHAR>(Rd32(dp->Edp, kTrAuxReplyDataFifo) & 0xFFu);
                    }
                }
                return STATUS_SUCCESS;
            }
            return STATUS_RETRY;
        }
        DelayUs(5u);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS AuxXferRetry(
    SUNXI_DP_HW *dp,
    ULONG cmdCode,
    ULONG addr,
    ULONG len,
    UCHAR *buf,
    bool isWrite)
{
    NTSTATUS s = STATUS_IO_TIMEOUT;
    for (ULONG attempt = 0u; attempt < 7u; ++attempt) {
        s = AuxXferOnce(dp, cmdCode, addr, len, buf, isWrite);
        if (NT_SUCCESS(s)) return s;
        DelayUs(500u); /* DP CTS >= 400 us between AUX retries */
    }
    return s;
}

static NTSTATUS AuxI2cReadBlock(SUNXI_DP_HW *dp, ULONG blockIdx, UCHAR out[128])
{
    KeWaitForSingleObject(&dp->AuxLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = STATUS_SUCCESS;

    /* For E-DDC blocks >= 2, write segment pointer at I2C 0x30 first. */
    if (blockIdx >= 2u) {
        UCHAR seg = static_cast<UCHAR>(blockIdx / 2u);
        (void)AuxXferRetry(dp, kAuxCmdI2cWriteMot, 0x30u, 1u, &seg, true);
    }

    UCHAR offset = static_cast<UCHAR>((blockIdx & 1u) * 128u);
    s = AuxXferRetry(dp, kAuxCmdI2cWriteMot, 0x50u, 1u, &offset, true);
    if (NT_SUCCESS(s)) {
        for (ULONG pos = 0u; pos < 128u; pos += 16u) {
            bool last = (pos + 16u >= 128u);
            ULONG cmd = last ? kAuxCmdI2cRead : kAuxCmdI2cReadMot;
            s = AuxXferRetry(dp, cmd, 0x50u, 16u, out + pos, false);
            if (!NT_SUCCESS(s)) break;
        }
    }

    KeReleaseMutex(&dp->AuxLock, FALSE);
    return s;
}

static bool ValidEdidBlockChecksum(const UCHAR blk[128])
{
    UCHAR sum = 0u;
    for (ULONG i = 0u; i < 128u; ++i) sum = static_cast<UCHAR>(sum + blk[i]);
    return sum == 0u;
}

static VOID ProgramTconTv1(SUNXI_DP_HW *dp, const DOD_TIMING *mode, ULONG pixelMode)
{
    if (!dp->Tv1 || !dp->Vo1) return;

    /* Route VO1 TCON-TOP1 TV1 clock & eDP/DP mux. */
    SetBits32(dp->Vo1, kVo1TvSetup, 5u, 1u, 1u);  /* tv1_edp_hdmi_sel = 1 */
    SetBits32(dp->Vo1, kVo1ClkGate, 21u, 1u, 1u); /* tv1_clk_gate = 1 */

    const ULONG htotal = mode->width + mode->hfront + mode->hsync + mode->hback;
    const ULONG vtotal = mode->height + mode->vfront + mode->vsync + mode->vback;
    const ULONG startDelay = Sun60iCalcTconStartDelay(vtotal, mode->height);
    const ULONG pmBits = (pixelMode == 4u) ? 2u : ((pixelMode == 2u) ? 1u : 0u);

    Wr32(dp->Tv1, kTvCtl, 0u);
    Wr32(dp->Tv1, kTvInt, 0u);
    Wr32(dp->Tv1, kTvGctl, (1u << 31) | (pmBits << 20));
    Wr32(dp->Tv1, kTvBasic1, vtotal * 2u);
    Wr32(dp->Tv1, kTvBasic2, ((mode->width - 1u) << 16) | (mode->height - 1u));
    Wr32(dp->Tv1, kTvBasic3, ((htotal - 1u) << 16) | (mode->hsync + mode->hback - 1u));
    Wr32(dp->Tv1, kTvBasic4, ((vtotal * 2u) << 16) | (mode->vsync + mode->vback - 1u));
    Wr32(dp->Tv1, kTvBasic5, ((mode->hsync - 1u) << 16) | (mode->vsync - 1u));
    Wr32(dp->Tv1, kTvIoPol,
        (1u << 26) |
        ((mode->flags & DOD_TIMING_HSYNC_POS) ? (1u << 25) : 0u) |
        ((mode->flags & DOD_TIMING_VSYNC_POS) ? (1u << 24) : 0u));
    Wr32(dp->Tv1, kTvIoTri, 0x0FFFFFFFu);
    Wr32(dp->Tv1, kTvSrc, 0u);
    Wr32(dp->Tv1, kTvCtl, (1u << 31) | (startDelay << 4));
}

static NTSTATUS TrainLinkOnce(SUNXI_DP_HW *dp, const DP_STREAM_CONFIG *st)
{
    UCHAR sw[4] = {0, 0, 0, 0};
    UCHAR pre[4] = {0, 0, 0, 0};
    UCHAR linkStatus[6] = {};
    const ULONG lanes = st->lane_count;
    const ULONG crDelayUs = dp->SinkCapsValid ? dp->SinkCaps.cr_interval_us : 100u;
    const ULONG eqDelayUs = dp->SinkCapsValid ? dp->SinkCaps.eq_interval_us : 400u;

    /* Disable scrambling during TPS1/2/3 training. */
    SetBits32(dp->Edp, kTrScramblingDisable, 0u, 1u, 1u);

    NTSTATUS s = Combo0ConfigureRateAndLanes(dp, st->link_rate_mbps, lanes);
    if (!NT_SUCCESS(s)) return s;

    SetBits32(dp->Edp, kTrLinkBwSet, 0u, 8u, st->bw_code);
    SetBits32(dp->Edp, kTrLaneCountSet, 0u, 5u, lanes);

    /* Write DPCD LINK_BW_SET + LANE_COUNT_SET (preserving Enhanced Frame bit). */
    UCHAR dpcdLane[2] = { st->bw_code, static_cast<UCHAR>(lanes) };
    if (dp->SinkCapsValid && dp->SinkCaps.enhanced_frame) {
        dpcdLane[1] |= 0x80u;
    }
    s = DpHwAuxWrite(dp, DPCD_LINK_BW_SET, 2u, dpcdLane);
    if (!NT_SUCCESS(s)) return s;

    Combo0SetSwingPre(dp, lanes, sw, pre);
    UCHAR laneSet[4] = {};
    for (ULONG i = 0u; i < lanes; ++i) laneSet[i] = DpEncodeTrainingLane(sw[i], pre[i]);
    s = DpHwAuxWrite(dp, DPCD_TRAINING_LANE0_SET, lanes, laneSet);
    if (!NT_SUCCESS(s)) return s;

    /* Link soft reset before TPS1 */
    SetBits32(dp->Edp, kTrSoftReset, 4u, 1u, 1u);
    DelayUs(5000u);

    /* Phase 1: Clock Recovery (TPS1) */
    SetBits32(dp->Edp, kTrTrainingPatternSet, 0u, 3u, DP_TPS1);
    DelayUs(2000u);
    UCHAR tps = static_cast<UCHAR>(DP_TPS1 | 0x20u); /* scrambling disabled */
    s = DpHwAuxWrite(dp, DPCD_TRAINING_PATTERN_SET, 1u, &tps);
    if (!NT_SUCCESS(s)) return s;

    bool crDone = false;
    ULONG sameLevel = 0u;
    for (ULONG iter = 0u; iter < 10u; ++iter) {
        DelayUs(crDelayUs * 5u);
        s = DpHwAuxRead(dp, DPCD_LANE0_1_STATUS, 6u, linkStatus);
        if (!NT_SUCCESS(s)) return s;
        if (DpCheckCrDone(linkStatus, lanes)) {
            crDone = true;
            break;
        }
        bool maxSw = false;
        for (ULONG i = 0u; i < lanes; ++i) {
            if (sw[i] >= 3u) maxSw = true;
        }
        if (maxSw) break;

        bool changed = DpExtractAdjust(linkStatus, lanes, sw, pre);
        sameLevel = changed ? 0u : (sameLevel + 1u);
        if (sameLevel >= 5u) break;

        Combo0SetSwingPre(dp, lanes, sw, pre);
        for (ULONG i = 0u; i < lanes; ++i) laneSet[i] = DpEncodeTrainingLane(sw[i], pre[i]);
        s = DpHwAuxWrite(dp, DPCD_TRAINING_LANE0_SET, lanes, laneSet);
        if (!NT_SUCCESS(s)) return s;
    }
    if (!crDone) return STATUS_IO_DEVICE_ERROR;

    /* Phase 2: Channel Equalization (TPS3 if sink supports it, else TPS2) */
    const UCHAR eqPat = (dp->SinkCapsValid && dp->SinkCaps.tps3_supported) ? DP_TPS3 : DP_TPS2;
    SetBits32(dp->Edp, kTrTrainingPatternSet, 0u, 3u, eqPat);
    DelayUs(2000u);
    tps = static_cast<UCHAR>(eqPat | 0x20u);
    s = DpHwAuxWrite(dp, DPCD_TRAINING_PATTERN_SET, 1u, &tps);
    if (!NT_SUCCESS(s)) return s;

    bool eqDone = false;
    for (ULONG iter = 0u; iter < 5u; ++iter) {
        DelayUs(eqDelayUs * 5u);
        s = DpHwAuxRead(dp, DPCD_LANE0_1_STATUS, 6u, linkStatus);
        if (!NT_SUCCESS(s)) return s;
        if (DpCheckEqDone(linkStatus, lanes)) {
            eqDone = true;
            break;
        }
        (void)DpExtractAdjust(linkStatus, lanes, sw, pre);
        Combo0SetSwingPre(dp, lanes, sw, pre);
        for (ULONG i = 0u; i < lanes; ++i) laneSet[i] = DpEncodeTrainingLane(sw[i], pre[i]);
        s = DpHwAuxWrite(dp, DPCD_TRAINING_LANE0_SET, lanes, laneSet);
        if (!NT_SUCCESS(s)) return s;
    }
    if (!eqDone) return STATUS_IO_DEVICE_ERROR;

    /* Clear training pattern and re-enable scrambling */
    SetBits32(dp->Edp, kTrTrainingPatternSet, 0u, 3u, DP_TPS_DISABLE);
    DelayUs(2000u);
    tps = DP_TPS_DISABLE;
    s = DpHwAuxWrite(dp, DPCD_TRAINING_PATTERN_SET, 1u, &tps);
    DelayUs(eqDelayUs);
    SetBits32(dp->Edp, kTrScramblingDisable, 0u, 1u, 0u);
    return s;
}

} // namespace sunxi_dp_pipeline

VOID DpHwInitStruct(SUNXI_DP_HW *dp)
{
    RtlZeroMemory(dp, sizeof(*dp));
    KeInitializeMutex(&dp->AuxLock, 0);
    dp->MaxLanes = 4u;
    dp->MaxLinkRateMbps = DP_LINK_RATE_HBR2_MBPS;
    dp->PclkLimitKhz = 200000u;
    dp->LaneRemap[0] = 0u; dp->LaneRemap[1] = 1u; dp->LaneRemap[2] = 2u; dp->LaneRemap[3] = 3u;
    dp->TypecRemap[0] = 2u; dp->TypecRemap[1] = 3u; dp->TypecRemap[2] = 0u; dp->TypecRemap[3] = 1u;
    dp->LaneInvert[0] = 1u; dp->LaneInvert[1] = 1u; dp->LaneInvert[2] = 1u; dp->LaneInvert[3] = 1u;
}

NTSTATUS DpHwInitController(SUNXI_DP_HW *dp)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !dp->Edp) return STATUS_DEVICE_NOT_READY;

    AuxPhyPowerOn(dp);
    Combo0ApplyLaneRemapAndInvert(dp);

    if (dp->EdpTop) {
        Wr32(dp->EdpTop, 0x00u, 1u);
        Wr32(dp->EdpTop, 0x04u, 1u);
    }

    /* Disable GP timer, mask IRQs (we poll/subscribe safely), configure AUX (200 MHz APB, 440 ms timeout). */
    SetBits32(dp->Edp, kTrGpHostTimer, 31u, 1u, 0u);
    SetBits32(dp->Edp, kTrInterruptMask, 0u, 7u, 0x7Fu);
    SetBits32(dp->Edp, kTrCapabilityConfig, 1u, 1u, dp->IsEdp ? 1u : 0u);
    Wr32(dp->Edp, kTrAuxClockDivider, 200u);
    Wr32(dp->Edp, kTrAuxReplyTimeoutIntv, 440u);

    /* Enable SST channel 0 & transmitter output */
    SetBits32(dp->Edp, kTrInputSourceEn, 0u, 3u, 1u);
    SetBits32(dp->Edp, kTrTxOutputEn, 0u, 1u, 1u);
    DelayUs(1000u);

    dp->Initialized = true;
    return STATUS_SUCCESS;
}

NTSTATUS DpHwAuxRead(SUNXI_DP_HW *dp, ULONG addr, ULONG len, UCHAR *buf)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !dp->Edp || !buf || len == 0u) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&dp->AuxLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = STATUS_SUCCESS;
    for (ULONG off = 0u; off < len; off += 16u) {
        ULONG chunk = (len - off > 16u) ? 16u : (len - off);
        s = AuxXferRetry(dp, kAuxCmdNativeRead, addr + off, chunk, buf + off, false);
        if (!NT_SUCCESS(s)) break;
    }
    KeReleaseMutex(&dp->AuxLock, FALSE);
    return s;
}

NTSTATUS DpHwAuxWrite(SUNXI_DP_HW *dp, ULONG addr, ULONG len, const UCHAR *buf)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !dp->Edp || !buf || len == 0u) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&dp->AuxLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = STATUS_SUCCESS;
    UCHAR tmp[16];
    for (ULONG off = 0u; off < len; off += 16u) {
        ULONG chunk = (len - off > 16u) ? 16u : (len - off);
        RtlCopyMemory(tmp, buf + off, chunk);
        s = AuxXferRetry(dp, kAuxCmdNativeWrite, addr + off, chunk, tmp, true);
        if (!NT_SUCCESS(s)) break;
    }
    KeReleaseMutex(&dp->AuxLock, FALSE);
    return s;
}

NTSTATUS DpHwReadEdid(SUNXI_DP_HW *dp, UCHAR *edid, SIZE_T cap, SIZE_T *outLen)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !edid || cap < 128u || !outLen) return STATUS_INVALID_PARAMETER;
    *outLen = 0u;
    if (!dp->Initialized) {
        NTSTATUS init = DpHwInitController(dp);
        if (!NT_SUCCESS(init)) return init;
    }

    NTSTATUS s = AuxI2cReadBlock(dp, 0u, edid);
    if (!NT_SUCCESS(s)) return s;
    static const UCHAR kHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (RtlCompareMemory(edid, kHdr, 8u) != 8u || !ValidEdidBlockChecksum(edid)) {
        return STATUS_DATA_ERROR;
    }

    ULONG extCount = edid[126];
    ULONG maxBlocks = static_cast<ULONG>(cap / 128u);
    if (maxBlocks > 4u) maxBlocks = 4u;
    ULONG totalBlocks = 1u + extCount;
    if (totalBlocks > maxBlocks) totalBlocks = maxBlocks;

    ULONG readBlocks = 1u;
    for (ULONG b = 1u; b < totalBlocks; ++b) {
        s = AuxI2cReadBlock(dp, b, edid + (b * 128u));
        if (!NT_SUCCESS(s) || !ValidEdidBlockChecksum(edid + (b * 128u))) break;
        readBlocks = b + 1u;
    }
    *outLen = static_cast<SIZE_T>(readBlocks) * 128u;
    return STATUS_SUCCESS;
}

NTSTATUS DpHwProbeSink(SUNXI_DP_HW *dp)
{
    if (!dp || !dp->Mapped) return STATUS_DEVICE_NOT_READY;
    if (!dp->Initialized) {
        NTSTATUS init = DpHwInitController(dp);
        if (!NT_SUCCESS(init)) return init;
    }
    UCHAR wake = DPCD_SET_POWER_D0;
    (void)DpHwAuxWrite(dp, DPCD_SET_POWER, 1u, &wake);

    UCHAR dpcd[15] = {};
    NTSTATUS s = DpHwAuxRead(dp, DPCD_REV, 15u, dpcd);
    if (!NT_SUCCESS(s)) {
        dp->SinkCapsValid = false;
        return s;
    }
    dp->SinkCapsValid = DpParseSinkCaps(dpcd, &dp->SinkCaps);
    return dp->SinkCapsValid ? STATUS_SUCCESS : STATUS_DATA_ERROR;
}

bool DpHwGetHpdState(SUNXI_DP_HW *dp)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !dp->Edp) return false;
    return (Rd32(dp->Edp, kTrHpdInputState) & 0x01u) != 0u;
}

NTSTATUS DpHwApplyMode(
    SUNXI_DP_HW *dp,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch,
    DP_STREAM_CONFIG *outStream)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !dp->Edp || !mode) return STATUS_INVALID_PARAMETER;
    if (!dp->Initialized) {
        NTSTATUS init = DpHwInitController(dp);
        if (!NT_SUCCESS(init)) return init;
    }
    if (!dp->SinkCapsValid) {
        (void)DpHwProbeSink(dp);
    }

    ULONG maxRate = dp->MaxLinkRateMbps;
    ULONG maxLanes = dp->MaxLanes;
    if (dp->SinkCapsValid) {
        if (dp->SinkCaps.max_link_rate_mbps < maxRate) maxRate = dp->SinkCaps.max_link_rate_mbps;
        if (dp->SinkCaps.max_lane_count < maxLanes)    maxLanes = dp->SinkCaps.max_lane_count;
    }
    if (dp->UsbDpState && maxLanes > 2u) maxLanes = 2u;

    DP_STREAM_CONFIG st = {};
    if (!DpComputeStreamConfig(mode, maxRate, maxLanes, 8u, dp->PclkLimitKhz, dp->UsbDpState, &st)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
    }

    /* Program DE352 mixer -> TCON-TV1 (mux index 5). */
    PipelineProgramDeMixer(dp->De, dispIndex, 5u, mode, fbPhys, pitch, st.pixel_mode);
    ProgramTconTv1(dp, mode, st.pixel_mode);

    /* Stop old video stream before link training. */
    SetBits32(dp->Edp, kTrVideoStreamEn, 0u, 1u, 0u);

    NTSTATUS s = TrainLinkOnce(dp, &st);
    if (!NT_SUCCESS(s) && st.link_rate_mbps == DP_LINK_RATE_HBR2_MBPS) {
        /* Fallback HBR2 -> HBR if the mode still fits. */
        DP_STREAM_CONFIG fallback = {};
        if (DpComputeStreamForLink(mode, DP_LINK_RATE_HBR_MBPS, st.lane_count, 8u, dp->PclkLimitKhz, &fallback)) {
            s = TrainLinkOnce(dp, &fallback);
            if (NT_SUCCESS(s)) st = fallback;
        }
    }
    if (!NT_SUCCESS(s)) {
        dp->LinkTrained = false;
        return s;
    }

    /* ASSR is strictly for eDP only; enabling it on DP blanks the monitor. */
    bool useAssr = dp->IsEdp && dp->SinkCapsValid && dp->SinkCaps.assr_supported;
    SetBits32(dp->Edp, kTrCapabilityConfig, 0u, 1u, useAssr ? 1u : 0u);

    bool useEnh = dp->SinkCapsValid && dp->SinkCaps.enhanced_frame;
    SetBits32(dp->Edp, kTrEnhancedFrameEn, 0u, 1u, useEnh ? 1u : 0u);

    /* Program MSA & video timings */
    const ULONG htotal = mode->width + mode->hfront + mode->hsync + mode->hback;
    const ULONG vtotal = mode->height + mode->vfront + mode->vsync + mode->vback;
    Wr32(dp->Edp, kTrMvid, st.mvid);
    Wr32(dp->Edp, kTrNvid, st.nvid);
    SetBits32(dp->Edp, kTrMainMisc0, 0u, 8u, st.misc0);
    SetBits32(dp->Edp, kTrUserDataCnt, 0u, 18u, st.user_data_cnt);
    SetBits32(dp->Edp, kTrMainInterlace, 0u, 1u, 0u);

    Wr32(dp->Edp, kTrMainHtotal, htotal);
    Wr32(dp->Edp, kTrMainHsw, mode->hsync);
    Wr32(dp->Edp, kTrMainHres, mode->width);
    Wr32(dp->Edp, kTrMainHstart, mode->hsync + mode->hback);
    Wr32(dp->Edp, kTrMainVtotal, vtotal);
    Wr32(dp->Edp, kTrMainVsw, mode->vsync);
    Wr32(dp->Edp, kTrMainVres, mode->height);
    Wr32(dp->Edp, kTrMainVstart, mode->vsync + mode->vback);
    SetBits32(dp->Edp, kTrMainPolar, 0u, 1u, (mode->flags & DOD_TIMING_HSYNC_POS) ? 1u : 0u);
    SetBits32(dp->Edp, kTrMainPolar, 1u, 1u, (mode->flags & DOD_TIMING_VSYNC_POS) ? 1u : 0u);

    Wr32(dp->Edp, kTrSecondDataWindow, st.sec_data_window);
    Wr32(dp->Edp, kTrTuConfig, st.tu_reg);
    SetBits32(dp->Edp, kTrUserPixelCnt, 0u, 3u, st.pixel_mode);

    /* Video soft reset then start stream */
    SetBits32(dp->Edp, kTrSoftReset, 0u, 1u, 1u);
    DelayUs(5000u);
    SetBits32(dp->Edp, kTrVideoStreamEn, 0u, 1u, 1u);
    SetBits32(dp->Edp, kTrSecondStreamEn, 0u, 1u, 1u);

    dp->LinkTrained = true;
    if (outStream) *outStream = st;
    return STATUS_SUCCESS;
}

NTSTATUS DpHwSetDpms(
    SUNXI_DP_HW *dp,
    bool on,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch)
{
    using namespace sunxi_dp_pipeline;

    if (!dp || !dp->Mapped || !dp->Edp) return STATUS_SUCCESS;
    if (!on) {
        SetBits32(dp->Edp, kTrVideoStreamEn, 0u, 1u, 0u);
        UCHAR d3 = DPCD_SET_POWER_D3;
        (void)DpHwAuxWrite(dp, DPCD_SET_POWER, 1u, &d3);
        dp->LinkTrained = false;
        return STATUS_SUCCESS;
    }
    UCHAR d0 = DPCD_SET_POWER_D0;
    (void)DpHwAuxWrite(dp, DPCD_SET_POWER, 1u, &d0);
    DelayUs(2000u);
    return DpHwApplyMode(dp, dispIndex, mode, fbPhys, pitch, nullptr);
}

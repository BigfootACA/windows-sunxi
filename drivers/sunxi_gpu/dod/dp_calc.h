#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "edid.h"

#ifdef __cplusplus
extern "C" {
#endif

/* DisplayPort standard link rates in Mbps (per lane). */
#define DP_LINK_RATE_RBR_MBPS   1620u
#define DP_LINK_RATE_HBR_MBPS   2700u
#define DP_LINK_RATE_HBR2_MBPS  5400u

/* DPCD standard register addresses. */
#define DPCD_REV                      0x0000u
#define DPCD_MAX_LINK_RATE            0x0001u
#define DPCD_MAX_LANE_COUNT           0x0002u
#define DPCD_MAX_DOWNSPREAD           0x0003u
#define DPCD_EDP_CONFIG_CAP           0x000Du
#define DPCD_TRAINING_AUX_RD_INTERVAL 0x000Eu
#define DPCD_LINK_BW_SET              0x0100u
#define DPCD_LANE_COUNT_SET           0x0101u
#define DPCD_TRAINING_PATTERN_SET     0x0102u
#define DPCD_TRAINING_LANE0_SET       0x0103u
#define DPCD_DOWNSPREAD_CTRL          0x0107u
#define DPCD_EDP_CONFIG_SET           0x010Au
#define DPCD_LANE0_1_STATUS           0x0202u
#define DPCD_LANE_ALIGN_STATUS        0x0204u
#define DPCD_ADJUST_REQUEST_LANE0_1   0x0206u
#define DPCD_SET_POWER                0x0600u

#define DPCD_SET_POWER_D0             0x01u
#define DPCD_SET_POWER_D3             0x02u

#define DP_TPS_DISABLE                0u
#define DP_TPS1                       1u
#define DP_TPS2                       2u
#define DP_TPS3                       3u

typedef struct {
    uint8_t rev;
    uint32_t max_link_rate_mbps;
    uint32_t max_lane_count;
    bool enhanced_frame;
    bool tps3_supported;
    bool fast_train;
    bool assr_supported;
    uint32_t cr_interval_us;
    uint32_t eq_interval_us;
} DP_SINK_CAPS;

typedef struct {
    uint32_t link_rate_mbps;   /* 1620 / 2700 / 5400 */
    uint8_t  bw_code;          /* 0x06 / 0x0A / 0x14 */
    uint32_t lane_count;       /* 1 / 2 / 4 */
    uint32_t bpc;              /* 6 / 8 / 10 / 12 */
    uint32_t bpp;              /* 18 / 24 / 30 / 36 */
    uint32_t pixel_mode;       /* 1 / 2 / 4 */
    uint32_t tu_reg;           /* TR_SRC0_TU_CONFIG value */
    uint32_t tu_valid_x1000;   /* Average valid symbols per 64-symbol TU * 1000 */
    uint32_t mvid;             /* TR_SRC0_MVID */
    uint32_t nvid;             /* TR_SRC0_NVID */
    uint32_t sec_data_window;  /* TR_SRC0_SECOND_DATA_WINDOW */
    uint32_t user_data_cnt;    /* TR_SRC0_USER_DATA_CNT */
    uint32_t misc0;            /* TR_SRC0_MAIN_STREAM_MISC0 */
} DP_STREAM_CONFIG;

typedef struct {
    bool active;               /* True if Pin Assignment C/D/E/F is active */
    bool usb_dp_concurrent;    /* True for Pin Assignment D/F (2 DP lanes + USB3) */
    bool reverse;              /* True for flipped Type-C plug orientation */
    uint32_t max_lanes;        /* 4 for C/E, 2 for D/F, 0 for None */
} DP_ALT_MODE_DECODED;

typedef struct {
    uint16_t txdrv;
    uint16_t mgnfs;
    uint16_t cpost;
} DP_PHY_DRIVE_PARAMS;

/* Parse 15-byte DPCD receiver capability block (0x0000..0x000E). */
bool DpParseSinkCaps(const uint8_t dpcd[15], DP_SINK_CAPS *out);

/* Compute multi-pixel mode (1, 2, or 4) from pixel clock and controller limit. */
uint32_t DpCalcPixelMode(uint32_t pixel_clk_hz, uint32_t pclk_limit_khz);

/* Map link rate in Mbps to DPCD/Trilinear bandwidth code (0 if unsupported). */
uint8_t DpLinkRateToCode(uint32_t link_rate_mbps);

/*
 * Choose the lowest link rate / lane count within (max_rate, max_lanes) that
 * cleanly carries `timing` at `bpc` RGB, or select a specific rate/lane pair
 * when `prefer_max` is true (matching Linux BSP full-rate preference with
 * optional fallback). Returns false if bandwidth is insufficient.
 */
bool DpComputeStreamConfig(
    const DOD_TIMING *timing,
    uint32_t max_rate_mbps,
    uint32_t max_lanes,
    uint32_t bpc,
    uint32_t pclk_limit_khz,
    bool usb_dp_concurrent,
    DP_STREAM_CONFIG *out);

/* Recompute stream config for an explicit (link_rate_mbps, lane_count) pair. */
bool DpComputeStreamForLink(
    const DOD_TIMING *timing,
    uint32_t link_rate_mbps,
    uint32_t lane_count,
    uint32_t bpc,
    uint32_t pclk_limit_khz,
    DP_STREAM_CONFIG *out);

/* Link training status & adjustment helpers (6-byte DPCD 0x0202..0x0207). */
bool DpCheckCrDone(const uint8_t link_status[6], uint32_t lane_count);
bool DpCheckEqDone(const uint8_t link_status[6], uint32_t lane_count);
bool DpExtractAdjust(
    const uint8_t link_status[6],
    uint32_t lane_count,
    uint8_t sw[4],
    uint8_t pre[4]);
uint8_t DpEncodeTrainingLane(uint8_t sw, uint8_t pre);

/* USB-C DP-Alt mode decoding & Cadence ComboPHY0 helpers. */
DP_ALT_MODE_DECODED DpAltDecode(uint32_t pin_assignment, uint32_t orientation);
uint32_t DpCombo0BuildLaneRemapReg(const uint32_t lane_remap[4], bool reverse);
uint32_t DpCombo0PhysicalLane(
    uint32_t logical_lane,
    bool usb_dp_concurrent,
    bool reverse,
    const uint32_t typec_remap[4]);
bool DpCombo0GetDriveParams(
    uint32_t link_rate_mbps,
    uint32_t logical_lane,
    uint8_t sw,
    uint8_t pre,
    DP_PHY_DRIVE_PARAMS *out);

#ifdef __cplusplus
}
#endif

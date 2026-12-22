#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef SUNXI_WDM
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef signed int int32_t;
typedef unsigned long long uint64_t;
#ifndef _SIZE_T_DEFINED
typedef unsigned long long size_t;
#define _SIZE_T_DEFINED
#endif
#ifndef __cplusplus
typedef unsigned char bool;
#define true 1
#define false 0
#endif
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#define DOD_MAX_MODES 32u

#define DOD_TIMING_HSYNC_POS 1u
#define DOD_TIMING_VSYNC_POS 2u

typedef struct {
    uint32_t hz;
    uint32_t width;
    uint32_t hfront;
    uint32_t hsync;
    uint32_t hback;
    uint32_t height;
    uint32_t vfront;
    uint32_t vsync;
    uint32_t vback;
    uint32_t flags;
    uint32_t vic;
} DOD_TIMING;

typedef struct {
    bool bt2020_rgb;
    bool bt2020_ycc;
    bool dci_p3;
    bool hdr_sdr;
    bool hdr_st2084;
    bool hdr_hlg;
    bool deep_color_10b;
    bool deep_color_12b;
    uint8_t hdr_max_lum;
    uint8_t hdr_max_fall;
    uint8_t hdr_min_lum;
    /* 10-bit CIE 1931 chromaticity coordinates from EDID bytes 0x19..0x22 (0..1023). */
    uint16_t rx, ry;
    uint16_t gx, gy;
    uint16_t bx, by;
    uint16_t wx, wy;
} DOD_EDID_COLOR_CAPS;

typedef struct {
    bool vrr_capable;
    bool hdmi21_vrr;
    bool freesync;
    uint16_t min_vfreq;
    uint16_t max_vfreq;
} DOD_EDID_VRR_CAPS;

typedef struct {
    bool valid;
    bool is_hdmi;
    uint32_t mode_count;
    DOD_TIMING modes[DOD_MAX_MODES];
    DOD_EDID_COLOR_CAPS color;
    DOD_EDID_VRR_CAPS vrr;
} DOD_EDID_INFO;

#ifdef __cplusplus
extern "C" {
#endif

bool DodEdidChecksumOk(const uint8_t *block128);
bool DodEdidParse(const uint8_t *edid, size_t length, DOD_EDID_INFO *out);
bool DodTimingEqual(const DOD_TIMING *a, const DOD_TIMING *b);

#ifdef __cplusplus
}
#endif

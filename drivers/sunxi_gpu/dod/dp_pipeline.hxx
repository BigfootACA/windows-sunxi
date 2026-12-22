#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
extern "C" {
#include "edid.h"
#include "dp_calc.h"
}

struct SUNXI_DP_HW {
    PUCHAR De;          /* DE352 0x05000000 */
    PUCHAR Vo1;         /* VO1 TCON-TOP1 0x05510000 */
    PUCHAR Tv1;         /* TCON-TV1 0x05731000 */
    PUCHAR Edp;         /* Trilinear DP 1.4 0x05740000 */
    PUCHAR EdpTop;      /* eDP top/pad 0x05760000 */
    PUCHAR SerdesTop1;  /* SerDes top1 0x06C00000 */
    PUCHAR SerdesTop2;  /* SerDes top2 0x06C06000 */
    PUCHAR Combo0Top;   /* ComboPHY0 top 0x06C01000 */
    PUCHAR Combo0Pma;   /* ComboPHY0 PMA 0x06C80000 */
    PUCHAR AuxHpd;      /* AUX/HPD PHY 0x06C01E00 */

    bool Mapped;
    bool IsEdp;         /* true = eDP (ASSR allowed), false = external DP */
    bool AltMode;       /* true = USB-C DP-Alt mode */
    bool UsbDpState;    /* true = Pin Assignment D/F (2-lane DP + USB3) */
    bool Reverse;       /* true = flipped Type-C orientation */
    bool SscEnable;
    bool Initialized;
    bool LinkTrained;

    ULONG MaxLanes;         /* 1 / 2 / 4 */
    ULONG MaxLinkRateMbps;  /* 1620 / 2700 / 5400 */
    ULONG PclkLimitKhz;     /* default 200000 */
    ULONG CurrentLinkRateMbps;
    uint32_t LaneRemap[4];
    uint32_t TypecRemap[4];
    uint32_t LaneInvert[4];

    DP_SINK_CAPS SinkCaps;
    bool SinkCapsValid;
    KMUTEX AuxLock;
};

VOID DpHwInitStruct(SUNXI_DP_HW *dp);
NTSTATUS DpHwInitController(SUNXI_DP_HW *dp);

/* Native DPCD AUX read/write (16-byte chunked with CTS retry). */
NTSTATUS DpHwAuxRead(SUNXI_DP_HW *dp, ULONG addr, ULONG len, UCHAR *buf);
NTSTATUS DpHwAuxWrite(SUNXI_DP_HW *dp, ULONG addr, ULONG len, const UCHAR *buf);

/* I2C-over-AUX multi-block E-DDC EDID reader (up to 4 blocks / 512 bytes). */
NTSTATUS DpHwReadEdid(SUNXI_DP_HW *dp, UCHAR *edid, SIZE_T cap, SIZE_T *outLen);

/* Read & parse sink DPCD capabilities (0x0000..0x000E). */
NTSTATUS DpHwProbeSink(SUNXI_DP_HW *dp);

/* Query raw Trilinear HPD input state. */
bool DpHwGetHpdState(SUNXI_DP_HW *dp);

/* Update USB-C DP-Alt mode orientation and pin assignment (C/D/E/F or None). */
NTSTATUS DpHwApplyAltMode(SUNXI_DP_HW *dp, ULONG pinAssignment, ULONG orientation);

/* Full DP modeset: DE352 (dispIndex 0 or 1) -> TCON-TV1 -> ComboPHY0 + Trilinear DP 1.4. */
NTSTATUS DpHwApplyMode(
    SUNXI_DP_HW *dp,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch,
    DP_STREAM_CONFIG *outStream);

/* DPMS off/on via DPCD 0x0600 + Trilinear video stream gate. */
NTSTATUS DpHwSetDpms(
    SUNXI_DP_HW *dp,
    bool on,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch);

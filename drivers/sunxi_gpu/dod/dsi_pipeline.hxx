#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
extern "C" {
#include "edid.h"
#include "dsi_calc.h"
}

#define DSI_MAX_INIT_SEQ_BYTES 512u

struct SUNXI_DSI_HW {
    PUCHAR De;        /* DE352 0x05000000 */
    PUCHAR Vo0;       /* VO0 TCON-TOP0 0x05500000 */
    PUCHAR TconLcd0;  /* TCON-LCD0 0x05501000 */
    PUCHAR Dsi0;      /* DSI0 v1 0x05506000 */
    PUCHAR Dsi0Phy;   /* DSI0 ComboPHY 0x05507000 */

    bool Mapped;
    bool Running;
    ULONG Lanes;                  /* 1..4 */
    DSI_PIXEL_FORMAT Format;      /* RGB888 / RGB666 / RGB666P / RGB565 */
    DSI_VIDEO_MODE Mode;          /* Burst / SyncPulse / SyncEvent / Command */
    DOD_TIMING PanelTiming;
    bool HasPanelTiming;
    UCHAR InitSeq[DSI_MAX_INIT_SEQ_BYTES];
    ULONG InitSeqBytes;
};

VOID DsiHwInitStruct(SUNXI_DSI_HW *dsi);

/* Send a single LP DCS or Generic packet via Allwinner DSI v1 command TX FIFO. */
NTSTATUS DsiHwSendLpPacket(SUNXI_DSI_HW *dsi, UCHAR vc, UCHAR dt, const UCHAR *payload, ULONG len);

/* Program VO0 + TCON-LCD0 + DSI0 ComboPHY (DISPLL) + DSI0 v1 + panel init sequence + HS start. */
NTSTATUS DsiHwApplyMode(
    SUNXI_DSI_HW *dsi,
    ULONG dispIndex,
    ULONG refHz,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch,
    bool sendPanelInit);

/* DPMS off/on for MIPI DSI panel & host. */
NTSTATUS DsiHwSetDpms(
    SUNXI_DSI_HW *dsi,
    bool on,
    ULONG dispIndex,
    ULONG refHz,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch);

/* Dual-Channel LVDS & Parallel RGB TCON-LCD0 output programmers (#40). */
NTSTATUS DsiHwApplyLvdsMode(
    SUNXI_DSI_HW *dsi,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    const TCON_LVDS_CONFIG *lvds,
    ULONGLONG fbPhys,
    ULONG pitch);

NTSTATUS DsiHwApplyRgbMode(
    SUNXI_DSI_HW *dsi,
    ULONG dispIndex,
    const DOD_TIMING *mode,
    const TCON_RGB_CONFIG *rgb,
    ULONGLONG fbPhys,
    ULONG pitch);

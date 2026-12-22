#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "edid.h"
#include "dp_pipeline.hxx"
#include "dsi_pipeline.hxx"

#define SUNXI_PIPE_MAX_EXTRA_MAPS 16u

struct SUNXI_MMIO_MAP {
    PUCHAR Base;
    ULONG Length;
};

struct SUNXI_PIPELINE {
    PUCHAR De;
    PUCHAR Top;
    PUCHAR Tv;
    PUCHAR Hdmi;
    ULONG Lengths[4];
    bool MappedAll;
    bool MappedHdmi;

    SUNXI_DP_HW Dp;
    SUNXI_DSI_HW Dsi;
    SUNXI_MMIO_MAP ExtraMaps[SUNXI_PIPE_MAX_EXTRA_MAPS];
    ULONG ExtraMapCount;
};

struct SUNXI_FB_ALLOC {
    UCHAR *Pixels;
    PHYSICAL_ADDRESS Phys;
    SIZE_T Bytes;
    ULONG Pitch;
};

NTSTATUS PipelineMap(
    SUNXI_PIPELINE *pipe,
    PCM_RESOURCE_LIST translated,
    bool mapAll,
    bool mapHdmi,
    bool mapDp,
    bool mapDsi);

VOID PipelineUnmap(SUNXI_PIPELINE *pipe);

/*
 * Program DE352 dual-mixer (dispIndex 0 = RTMX0/UI0/BLD0, dispIndex 1 = RTMX1/UI3/BLD1).
 * tconMux: 0 = TCON-LCD0 (DSI0), 4 = TCON-TV0 (HDMI0), 5 = TCON-TV1 (DP/eDP0).
 * pixelMode: 1 (HDMI/DSI/DP<=pclk_limit), 2 or 4 (DP high pixel clock).
 */
VOID PipelineProgramDeMixer(
    PUCHAR de,
    ULONG dispIndex,
    ULONG tconMux,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch,
    ULONG pixelMode);

VOID PipelineDisableDeMixer(PUCHAR de, ULONG dispIndex);

NTSTATUS PipelineApplyMode(
    SUNXI_PIPELINE *pipe,
    ULONG dispIndex,
    ULONG refHz,
    const DOD_TIMING *mode,
    bool isHdmi,
    ULONGLONG fbPhys,
    ULONG pitch,
    ULONG *outPllReg);

NTSTATUS PipelineSetDpms(
    SUNXI_PIPELINE *pipe,
    ULONG dispIndex,
    bool on,
    ULONG refHz,
    const DOD_TIMING *mode,
    bool isHdmi,
    ULONGLONG fbPhys,
    ULONG pitch);

struct DOD_HDMI_COLOR_STATE {
    bool Bt2020;
    bool Hdr10;
    bool Hlg;
    bool DeepColor10;
    ULONG SdrWhiteNits;
    ULONG MaxLuminanceNits;      /* integer nits (e.g. 1000) */
    ULONG MinLuminanceTenThous;  /* 0.0001 nit units */
    ULONG MaxFallNits;
    USHORT Rx, Ry, Gx, Gy, Bx, By, Wx, Wy; /* CTA-861.3 0.00002 units (0..50000) */
};

VOID PipelineProgramHdmiColorimetry(
    SUNXI_PIPELINE *pipe,
    bool isHdmi,
    const DOD_HDMI_COLOR_STATE *cs);

/*
 * Glitch-free VRR refresh rate adjustment via TCON-TV0 & DW-HDMI Vtotal
 * front-porch extension (no PLL/PHY reset). Returns STATUS_SUCCESS and writes
 * the active Vtotal to *outVtotal when targetRefreshMilliHz is valid within
 * vrrCaps (or base refresh when restoring).
 */
NTSTATUS PipelineSetVrrRefresh(
    SUNXI_PIPELINE *pipe,
    const DOD_TIMING *baseMode,
    const DOD_EDID_VRR_CAPS *vrrCaps,
    ULONG targetRefreshMilliHz,
    ULONG *outVtotal);

/* Read-only DW HDMI HDCP 1.4 hardware controller + DDC 0x74 sink status (#41). */
struct DOD_HDCP_STATUS {
    UCHAR DwDesignId;
    UCHAR DwConfig1Id;
    UCHAR DwConfig3Id;
    bool  DwHdcpPresent;
    UCHAR HdcpCfg0;
    UCHAR HdcpCfg1;
    UCHAR HdcpObs0;
    UCHAR HdcpIntStat;
    bool  SinkDdcOk;
    UCHAR SinkBksv[5];
    bool  SinkBksvValid; /* HDCP 1.4 spec: exactly 20 ones & 20 zeros */
    UCHAR SinkBcaps;
    USHORT SinkBstatus;
    UCHAR SinkHdcp2Ver;
};

NTSTATUS PipelineProbeHdmiHdcp(
    SUNXI_PIPELINE *pipe,
    DOD_HDCP_STATUS *outStatus);

NTSTATUS PipelineAllocFb(ULONG width, ULONG height, ULONG pitch, SUNXI_FB_ALLOC *out);
VOID PipelineFreeFb(SUNXI_FB_ALLOC *fb);

#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * de352_wb.hxx - Allwinner A733 (sun60iw2) DE352 Hardware Write-Back (RTWB)
 *
 * Captures the live DE352 blended display frame (primary + MPO overlays +
 * hardware cursor) straight from Disp0/Disp1 BLD output into physical memory
 * with optional hardware crop, coarse/fine Lanczos2 downscale (output width
 * up to DE352's 2048-pixel line buffer), and BT.709 RGB->YUV CSC (NV12/NV21).
 */
#include <ntddk.h>

typedef enum _DE352_WB_FORMAT {
    De352WbFmtRgb888   = 0x0,
    De352WbFmtBgr888   = 0x1,
    De352WbFmtArgb8888 = 0x4,
    De352WbFmtAbgr8888 = 0x5,
    De352WbFmtBgra8888 = 0x6,
    De352WbFmtRgba8888 = 0x7,
    De352WbFmtYuv420P  = 0x8,
    De352WbFmtNv21     = 0xC,
    De352WbFmtNv12     = 0xD,
} DE352_WB_FORMAT;

typedef struct _DE352_WB_REQUEST {
    ULONG DispIndex;        /* 0 (primary HDMI) or 1 */
    ULONG InWidth;          /* active display width (pixels) */
    ULONG InHeight;         /* active display height (pixels) */
    ULONG CropX;            /* source crop X (0 = full) */
    ULONG CropY;            /* source crop Y (0 = full) */
    ULONG CropWidth;        /* source crop width (0 = InWidth - CropX) */
    ULONG CropHeight;       /* source crop height (0 = InHeight - CropY) */
    ULONG OutWidth;         /* destination width (1..2048, <= CropWidth) */
    ULONG OutHeight;        /* destination height (1..2160, <= CropHeight) */
    DE352_WB_FORMAT Format; /* output pixel format */
    ULONGLONG OutPhys[3];   /* 40-bit physical addresses (plane 0 / Y, plane 1 / UV, plane 2 / V) */
    ULONG OutPitch[2];      /* byte stride for plane 0 and chroma plane 1/2 */
    ULONG TimeoutMs;        /* 0 = default 120 ms */
    BOOLEAN FromDisp;       /* FALSE = FROM_BLENDER (default), TRUE = FROM_DISP */
    ULONG Flags;            /* Bitmask: 0x01=FromDisp, 0x02=RtwbStart, 0x04=SelfTiming, 0x08=NoAutoGate, 0x10=Urgency, 0x20=NoVblankWait */
} DE352_WB_REQUEST;

typedef struct _DE352_WB_RESULT {
    ULONG RawStatus;
    ULONG ElapsedUs;
} DE352_WB_RESULT;

/*
 * Performs one synchronous DE352 hardware write-back capture on the active
 * display pipeline, leaving WB stopped and clock-gated afterward so live
 * scanout is completely undisturbed.
 */
NTSTATUS De352WritebackCapture(
    PUCHAR deBase,
    const DE352_WB_REQUEST *req,
    DE352_WB_RESULT *outResult);

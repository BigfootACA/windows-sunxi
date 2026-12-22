#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */

#define DOD_MAX_DSI_INIT_SEQ_BYTES 512u
#define DOD_MAX_TYPEC_PATH_BYTES   64u

typedef enum {
    DodOutputHdmi = 0,
    DodOutputDp   = 1,
    DodOutputEdp  = 2,
    DodOutputDsi  = 3
} DOD_OUTPUT_KIND;

typedef struct {
    ULONGLONG Base, Bytes;
    ULONG Pitch, Width, Height, ReferenceClockHz;
    ULONG Timing[11];
    BOOLEAN DdcGrant, ModeGrant;

    /* Feature masks derived from firmware ACPI _DSD */
    ULONG FirmwareMask;     /* Bits granted by firmware _DSD properties */
    ULONG AcpiFeatureMask;  /* Optional "sunxi,feature-mask" (default 0xFFFFFFFF) */

    /* r3 multi-output extensions (default to HDMI-only when absent) */
    DOD_OUTPUT_KIND GopOutput;

    /* Optional DP / eDP / USB-C DP-Alt Mode */
    BOOLEAN DpGrant;
    BOOLEAN DpIsEdp;
    BOOLEAN DpAltMode;
    ULONG DpMaxLanes;
    ULONG DpMaxLinkRateMbps;
    ULONG DpPclkLimitKhz;
    ULONG DpLaneRemap[4];
    ULONG DpTypecRemap[4];
    ULONG DpLaneInvert[4];
    CHAR DpTypecPath[DOD_MAX_TYPEC_PATH_BYTES];

    /* Optional MIPI DSI0 */
    BOOLEAN DsiGrant;
    ULONG DsiLanes;
    ULONG DsiFormat;
    ULONG DsiMode;
    BOOLEAN DsiHasTiming;
    ULONG DsiTiming[11];
    UCHAR DsiInitSeq[DOD_MAX_DSI_INIT_SEQ_BYTES];
    ULONG DsiInitSeqBytes;

    /* Optional 3D GPU core (PowerVR / Mali) */
    BOOLEAN GpuGrant;
    ULONG GpuArch;          /* 0 = None, 1 = PowerVR, 2 = Mali */
} DOD_HANDOFF;

#ifdef __cplusplus
extern "C" {
#endif
NTSTATUS DodReadHandoff(PDEVICE_OBJECT pdo, DOD_HANDOFF *result);
#ifdef __cplusplus
}
#endif

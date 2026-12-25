/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <string.h>
#include "../../../lib/sunxi_common/sunxi_common.h"
#include "../sunxi_gpu_features.h"
#include "handoff.h"
#include "dsi_calc.h"

static NTSTATUS Field(SUNXI_ARG pkg, ULONG n, ULONGLONG *v)
{
    SUNXI_ARG item;
    NTSTATUS status = SunxiElement(pkg, n, &item);
    return NT_SUCCESS(status) ? SunxiInteger(item, v) : status;
}

static BOOLEAN Equals(SUNXI_DSD d, PCSTR key, ULONGLONG value)
{
    SUNXI_ARG a;
    ULONGLONG n;
    return NT_SUCCESS(SunxiProperty(d, key, &a)) && NT_SUCCESS(SunxiInteger(a, &n)) && n == value;
}

static BOOLEAN ReadTimingPackage(SUNXI_ARG pkg, ULONG out[11])
{
    SUNXI_ARG arg;
    ULONGLONG v = 0;
    for (ULONG i = 0; i < 11u; i++) {
        if (!NT_SUCCESS(Field(pkg, i, &v)) || v > MAXULONG || (i < 9u && !v)) return FALSE;
        out[i] = (ULONG)v;
    }
    if (SunxiElement(pkg, 11u, &arg) != STATUS_NO_MORE_ENTRIES || (out[9] & ~3u)) return FALSE;
    ULONGLONG h = (ULONGLONG)out[1] + out[2] + out[3] + out[4];
    ULONGLONG vt = (ULONGLONG)out[5] + out[6] + out[7] + out[8];
    if (h > MAXULONG || vt > MAXULONG || h * vt > MAXULONG) return FALSE;
    return TRUE;
}

static VOID ReadU32Quad(SUNXI_DSD d, PCSTR key, ULONG maxVal, ULONG out[4])
{
    SUNXI_ARG pkg, extra;
    ULONGLONG tmp[4];
    if (!NT_SUCCESS(SunxiProperty(d, key, &pkg))) return;
    for (ULONG i = 0; i < 4u; i++) {
        if (!NT_SUCCESS(Field(pkg, i, &tmp[i])) || tmp[i] > maxVal) return;
    }
    if (SunxiElement(pkg, 4u, &extra) != STATUS_NO_MORE_ENTRIES) return;
    for (ULONG i = 0; i < 4u; i++) out[i] = (ULONG)tmp[i];
}

NTSTATUS DodReadHandoff(PDEVICE_OBJECT pdo, DOD_HANDOFF *result)
{
    static const SUNXI_VARIANT variants[] = { { "allwinner,display-engine-v352", NULL } };
    const SUNXI_VARIANT *matched;
    SUNXI_DSD d;
    SUNXI_ARG arg, fb, t;
    ULONGLONG v = 0;
    PCSTR text = NULL;

    if (!pdo || !result) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(result, sizeof(*result));
    result->AcpiFeatureMask = 0xFFFFFFFFu;

    NTSTATUS status = SunxiEvaluateDsd(pdo, &d);
    if (!NT_SUCCESS(status)) return status;

    status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!NT_SUCCESS(SunxiCheckInterface(d)) ||
        !NT_SUCCESS(SunxiMatchCompatible(d, variants, 1, &matched)) ||
        !NT_SUCCESS(SunxiProperty(d, "sunxi,soc", &arg)) || !NT_SUCCESS(SunxiString(arg, &text)) ||
        strcmp(text, "sun60iw2") != 0 ||
        !NT_SUCCESS(SunxiProperty(d, "sunxi,display-gop-handoff", &arg)) ||
        !NT_SUCCESS(SunxiInteger(arg, &v)) || v != 1 ||
        !NT_SUCCESS(SunxiProperty(d, "sunxi,gop-framebuffer", &fb)) ||
        !NT_SUCCESS(Field(fb, 0, &result->Base)) || !result->Base || result->Base >= 0x100000000ULL ||
        !NT_SUCCESS(Field(fb, 1, &result->Bytes)) || !result->Bytes || result->Bytes > 0x100000000ULL - result->Base ||
        !NT_SUCCESS(Field(fb, 2, &v)) || v > MAXULONG || !v || (v % 4u) != 0u ||
        !NT_SUCCESS(SunxiElement(fb, 3, &arg)) || !NT_SUCCESS(SunxiString(arg, &text)) ||
        strcmp(text, "xrgb8888") != 0 ||
        SunxiElement(fb, 4, &arg) != STATUS_NO_MORE_ENTRIES ||
        !NT_SUCCESS(SunxiProperty(d, "sunxi,gop-timing", &t)) ||
        !ReadTimingPackage(t, result->Timing)) {
        goto done;
    }

    result->Pitch = (ULONG)v;
    result->Width = result->Timing[1];
    result->Height = result->Timing[5];
    if (result->Width > result->Pitch / 4u ||
        result->Height > MAXULONG / result->Pitch ||
        (ULONGLONG)result->Pitch * result->Height > result->Bytes) {
        goto done;
    }

    result->FirmwareMask = SUNXI_GPU_FEAT_GOP_SCANOUT | SUNXI_GPU_FEAT_DUAL_DISPLAY;

    result->DdcGrant = Equals(d, "sunxi,display-ddc-handoff", 1);
    if (result->DdcGrant) result->FirmwareMask |= SUNXI_GPU_FEAT_HDMI_DDC_HPD;

    result->ReferenceClockHz = 0;
    if (NT_SUCCESS(SunxiProperty(d, "sunxi,display-reference-clock-hz", &arg)) &&
        NT_SUCCESS(SunxiInteger(arg, &v)) &&
        (v == 26000000ULL || v == 24000000ULL)) {
        result->ReferenceClockHz = (ULONG)v;
    }
    result->ModeGrant = Equals(d, "sunxi,display-modeset-handoff", 1) && result->ReferenceClockHz != 0;
    if (result->ModeGrant) result->FirmwareMask |= SUNXI_GPU_FEAT_HDMI_MODESET;

    /* Optional explicit ACPI feature mask override */
    if (NT_SUCCESS(SunxiProperty(d, "sunxi,feature-mask", &arg)) &&
        NT_SUCCESS(SunxiInteger(arg, &v)) && v <= MAXULONG) {
        result->AcpiFeatureMask = (ULONG)v;
    }

    /* r3 optional GOP output kind (default HDMI) */
    result->GopOutput = DodOutputHdmi;
    if (NT_SUCCESS(SunxiProperty(d, "sunxi,gop-output", &arg)) && NT_SUCCESS(SunxiString(arg, &text))) {
        if (strcmp(text, "dp") == 0) result->GopOutput = DodOutputDp;
        else if (strcmp(text, "edp") == 0) result->GopOutput = DodOutputEdp;
        else if (strcmp(text, "dsi") == 0) result->GopOutput = DodOutputDsi;
    }

    /* r3 optional DP / eDP / USB-C DP-Alt properties */
    result->DpMaxLanes = 4u;
    result->DpMaxLinkRateMbps = 5400u;
    result->DpPclkLimitKhz = 200000u;
    for (ULONG i = 0; i < 4u; i++) {
        result->DpLaneRemap[i] = i;
        result->DpTypecRemap[i] = i;
        result->DpLaneInvert[i] = 0u;
    }
    if (Equals(d, "sunxi,display-dp-handoff", 1)) {
        result->DpGrant = TRUE;
        result->FirmwareMask |= SUNXI_GPU_FEAT_DP;

        result->DpIsEdp = Equals(d, "sunxi,dp-edp", 1);
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dp-type", &arg)) && NT_SUCCESS(SunxiString(arg, &text))) {
            if (strcmp(text, "edp") == 0) result->DpIsEdp = TRUE;
            else if (strcmp(text, "dp") == 0) result->DpIsEdp = FALSE;
        }
        result->DpAltMode = Equals(d, "sunxi,dp-alt-mode", 1);
        if (result->DpAltMode) result->FirmwareMask |= SUNXI_GPU_FEAT_DP_ALT;

        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dp-max-lanes", &arg)) && NT_SUCCESS(SunxiInteger(arg, &v)) &&
            (v == 1ULL || v == 2ULL || v == 4ULL)) {
            result->DpMaxLanes = (ULONG)v;
        }
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dp-max-link-rate-mbps", &arg)) && NT_SUCCESS(SunxiInteger(arg, &v)) &&
            (v == 1620ULL || v == 2700ULL || v == 5400ULL)) {
            result->DpMaxLinkRateMbps = (ULONG)v;
        }
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dp-pclk-limit-khz", &arg)) && NT_SUCCESS(SunxiInteger(arg, &v)) &&
            v >= 25000ULL && v <= 600000ULL) {
            result->DpPclkLimitKhz = (ULONG)v;
        }
        ReadU32Quad(d, "sunxi,dp-lane-remap", 3u, result->DpLaneRemap);
        ReadU32Quad(d, "sunxi,dp-typec-remap", 3u, result->DpTypecRemap);
        ReadU32Quad(d, "sunxi,dp-lane-invert", 1u, result->DpLaneInvert);

        if ((NT_SUCCESS(SunxiProperty(d, "sunxi,dp-typec-controller", &arg)) ||
             NT_SUCCESS(SunxiProperty(d, "sunxi,dp-typec", &arg))) &&
            NT_SUCCESS(SunxiReference(arg, &text))) {
            SIZE_T len = strlen(text);
            if (len < sizeof(result->DpTypecPath)) {
                RtlCopyMemory(result->DpTypecPath, text, len + 1u);
            }
        }
    }

    /* r3 optional MIPI DSI0 properties */
    result->DsiLanes = 4u;
    result->DsiFormat = DSI_FMT_RGB888;
    result->DsiMode = DSI_MODE_VIDEO_BURST;
    if (Equals(d, "sunxi,display-dsi-handoff", 1)) {
        result->DsiGrant = TRUE;
        result->FirmwareMask |= SUNXI_GPU_FEAT_DSI;

        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dsi-lanes", &arg)) && NT_SUCCESS(SunxiInteger(arg, &v)) &&
            v >= 1ULL && v <= 4ULL) {
            result->DsiLanes = (ULONG)v;
        }
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dsi-format", &arg)) && NT_SUCCESS(SunxiString(arg, &text))) {
            if (strcmp(text, "rgb888") == 0) result->DsiFormat = DSI_FMT_RGB888;
            else if (strcmp(text, "rgb666") == 0) result->DsiFormat = DSI_FMT_RGB666;
            else if (strcmp(text, "rgb666p") == 0) result->DsiFormat = DSI_FMT_RGB666P;
            else if (strcmp(text, "rgb565") == 0) result->DsiFormat = DSI_FMT_RGB565;
        }
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dsi-mode", &arg)) && NT_SUCCESS(SunxiString(arg, &text))) {
            if (strcmp(text, "burst") == 0 || strcmp(text, "video-burst") == 0)
                result->DsiMode = DSI_MODE_VIDEO_BURST;
            else if (strcmp(text, "non-burst") == 0 || strcmp(text, "sync-pulse") == 0 || strcmp(text, "video-sync-pulse") == 0)
                result->DsiMode = DSI_MODE_VIDEO_SYNC_PULSE;
            else if (strcmp(text, "sync-event") == 0 || strcmp(text, "video-sync-event") == 0)
                result->DsiMode = DSI_MODE_VIDEO_SYNC_EVENT;
            else if (strcmp(text, "command") == 0)
                result->DsiMode = DSI_MODE_COMMAND;
        }
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dsi-timing", &t)) && ReadTimingPackage(t, result->DsiTiming)) {
            result->DsiHasTiming = TRUE;
        }
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,dsi-init-seq", &arg))) {
            if (arg->Type == ACPI_METHOD_ARGUMENT_PACKAGE) {
                UCHAR seqBuf[DOD_MAX_DSI_INIT_SEQ_BYTES];
                ULONG seqLen = 0u;
                BOOLEAN ok = TRUE;
                for (ULONG i = 0u; i < DOD_MAX_DSI_INIT_SEQ_BYTES; ++i) {
                    ULONGLONG byteVal = 0;
                    NTSTATUS elemSt = Field(arg, i, &byteVal);
                    if (elemSt == STATUS_NO_MORE_ENTRIES) break;
                    if (!NT_SUCCESS(elemSt) || byteVal > 0xFFULL) {
                        ok = FALSE;
                        break;
                    }
                    seqBuf[seqLen++] = (UCHAR)byteVal;
                }
                if (ok && seqLen > 0u) {
                    SUNXI_ARG extra;
                    if (SunxiElement(arg, seqLen, &extra) == STATUS_NO_MORE_ENTRIES &&
                        DsiValidateInitSeq(seqBuf, seqLen, NULL)) {
                        RtlCopyMemory(result->DsiInitSeq, seqBuf, seqLen);
                        result->DsiInitSeqBytes = seqLen;
                    }
                }
            } else if (arg->Type == ACPI_METHOD_ARGUMENT_BUFFER &&
                       arg->DataLength > 0u &&
                       arg->DataLength <= DOD_MAX_DSI_INIT_SEQ_BYTES &&
                       DsiValidateInitSeq(arg->Data, arg->DataLength, NULL)) {
                RtlCopyMemory(result->DsiInitSeq, arg->Data, arg->DataLength);
                result->DsiInitSeqBytes = arg->DataLength;
            }
        }
    }

    /* Optional 3D GPU core grant (dormant unless also enabled in build & registry feature mask) */
    if (Equals(d, "sunxi,gpu-handoff", 1)) {
        result->GpuGrant = TRUE;
        result->GpuArch = 1u; /* PowerVR BXM-4-64 default for sun60iw2 */
        if (NT_SUCCESS(SunxiProperty(d, "sunxi,gpu-type", &arg)) && NT_SUCCESS(SunxiString(arg, &text))) {
            if (strcmp(text, "powervr") == 0) result->GpuArch = 1u;
            else if (strcmp(text, "mali") == 0) result->GpuArch = 2u;
        }
        result->FirmwareMask |= SUNXI_GPU_FEAT_GPU_CORE;
    }

    /* Hardware cursor and multi-plane overlays are available whenever DE352 MMIO is granted. */
    if ((result->FirmwareMask & (SUNXI_GPU_FEAT_HDMI_MODESET | SUNXI_GPU_FEAT_DP | SUNXI_GPU_FEAT_DSI)) != 0u) {
        result->FirmwareMask |= (SUNXI_GPU_FEAT_HW_CURSOR | SUNXI_GPU_FEAT_HW_PLANES);
    }

    status = STATUS_SUCCESS;
done:
    ExFreePool(d);
    return status;
}

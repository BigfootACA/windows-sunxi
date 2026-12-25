/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * AVStream KS property handlers and BasicSupport range/default descriptors for
 * PROPSETID_VIDCAP_CAMERACONTROL and PROPSETID_VIDCAP_VIDEOPROCAMP.
 */
#include "cam_avs_internal.h"

#ifndef VT_I4
#define VT_I4 3u
#endif

/* Convert EV [-11..-1] (shutter = 2^EV seconds) to sensor exposure lines. */
static ULONG AvsEvToExpLines(
    _In_ LONG Ev,
    _In_ ULONG LineTimeNs,
    _In_ ULONG MinLines,
    _In_ ULONG MaxLines)
{
    if (Ev < -11) Ev = -11;
    if (Ev > -1) Ev = -1;
    if (LineTimeNs == 0u) LineTimeNs = 15650u;
    if (MinLines < 4u) MinLines = 4u;
    if (MaxLines < MinLines) MaxLines = MinLines;

    const ULONGLONG expNs = 1000000000ULL >> (ULONG)(-Ev);
    ULONG lines = (ULONG)((expNs + (LineTimeNs / 2u)) / LineTimeNs);
    if (lines < MinLines) lines = MinLines;
    if (lines > MaxLines) lines = MaxLines;
    return lines;
}

/* Convert sensor exposure lines back to nearest EV [-11..-1]. */
static LONG AvsExpLinesToEv(_In_ ULONG Lines, _In_ ULONG LineTimeNs)
{
    if (LineTimeNs == 0u) LineTimeNs = 15650u;
    const ULONGLONG expNs = (ULONGLONG)Lines * (ULONGLONG)LineTimeNs;
    LONG bestEv = -5;
    ULONGLONG bestErr = ~0ULL;
    for (LONG ev = -11; ev <= -1; ++ev) {
        const ULONGLONG target = 1000000000ULL >> (ULONG)(-ev);
        const ULONGLONG err = (expNs > target) ? (expNs - target) : (target - expNs);
        if (err < bestErr) {
            bestErr = err;
            bestEv = ev;
        }
    }
    return bestEv;
}

/* ---- CameraControl handlers ---- */

static NTSTATUS AvsPropCameraControlGet(
    _In_ PIRP Irp,
    _In_ PKSIDENTIFIER Request,
    _Inout_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    AVS_DEVICE_CTX *d = filter ? (AVS_DEVICE_CTX *)KsFilterGetDevice(filter)->Context : NULL;
    if (!d) return STATUS_DEVICE_NOT_READY;
    PKSPROPERTY_CAMERACONTROL_S prop = (PKSPROPERTY_CAMERACONTROL_S)Data;

    if (Request->Id == KSPROPERTY_CAMERACONTROL_EXPOSURE) {
        KIRQL irql;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        prop->Value = d->Ae.ManualExposure
            ? d->ManualExposureEv
            : AvsExpLinesToEv(d->Ae.ExpLines, d->Ae.LineTimeNs);
        prop->Flags = d->Ae.ManualExposure
            ? KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL
            : KSPROPERTY_CAMERACONTROL_FLAGS_AUTO;
        prop->Capabilities = KSPROPERTY_CAMERACONTROL_FLAGS_AUTO | KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        KeReleaseSpinLock(&d->CtrlLock, irql);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS AvsPropCameraControlSet(
    _In_ PIRP Irp,
    _In_ PKSIDENTIFIER Request,
    _In_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    AVS_DEVICE_CTX *d = filter ? (AVS_DEVICE_CTX *)KsFilterGetDevice(filter)->Context : NULL;
    if (!d) return STATUS_DEVICE_NOT_READY;
    const KSPROPERTY_CAMERACONTROL_S *prop = (const KSPROPERTY_CAMERACONTROL_S *)Data;

    if (Request->Id == KSPROPERTY_CAMERACONTROL_EXPOSURE) {
        const BOOLEAN manual = (prop->Flags & KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL) != 0;
        LONG ev = prop->Value;
        if (ev < -11) ev = -11;
        if (ev > -1) ev = -1;

        ULONG lines = 0u, gain16 = 16u;
        KIRQL irql;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Ae.ManualExposure = manual ? true : false;
        if (manual) {
            d->ManualExposureEv = ev;
            lines = AvsEvToExpLines(ev, d->Ae.LineTimeNs, d->Ae.MinExpLines, d->Ae.MaxExpLines);
            d->Ae.ExpLines = lines;
        }
        gain16 = d->Ae.Gain16;
        KeReleaseSpinLock(&d->CtrlLock, irql);

        if (manual) {
            AvsQueueExposureGain(d, lines, gain16);
        }
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

/* ---- VideoProcAmp handlers ---- */

static NTSTATUS AvsPropVideoProcGet(
    _In_ PIRP Irp,
    _In_ PKSIDENTIFIER Request,
    _Inout_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    AVS_DEVICE_CTX *d = filter ? (AVS_DEVICE_CTX *)KsFilterGetDevice(filter)->Context : NULL;
    if (!d) return STATUS_DEVICE_NOT_READY;
    PKSPROPERTY_VIDEOPROCAMP_S prop = (PKSPROPERTY_VIDEOPROCAMP_S)Data;

    NTSTATUS status = STATUS_SUCCESS;
    KIRQL irql;
    KeAcquireSpinLock(&d->CtrlLock, &irql);
    switch (Request->Id) {
    case KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS:
        prop->Value = (LONG)d->Isp.Brightness;
        prop->Flags = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_CONTRAST:
        prop->Value = (LONG)d->Isp.Contrast;
        prop->Flags = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_SATURATION:
        prop->Value = (LONG)d->Isp.Saturation;
        prop->Flags = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_WHITEBALANCE:
        prop->Value = (LONG)(d->Ae.WbKelvin ? d->Ae.WbKelvin : 5000u);
        prop->Flags = d->Ae.ManualWb
            ? KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL
            : KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO;
        prop->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO | KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_GAIN:
        prop->Value = (LONG)d->Ae.Gain16;
        prop->Flags = d->Ae.ManualGain
            ? KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL
            : KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO;
        prop->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO | KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY:
        prop->Value = (d->Ae.PowerLineHz == 50u) ? 1 : ((d->Ae.PowerLineHz == 60u) ? 2 : 0);
        prop->Flags = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    KeReleaseSpinLock(&d->CtrlLock, irql);
    return status;
}

static NTSTATUS AvsPropVideoProcSet(
    _In_ PIRP Irp,
    _In_ PKSIDENTIFIER Request,
    _In_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    AVS_DEVICE_CTX *d = filter ? (AVS_DEVICE_CTX *)KsFilterGetDevice(filter)->Context : NULL;
    if (!d) return STATUS_DEVICE_NOT_READY;
    const KSPROPERTY_VIDEOPROCAMP_S *prop = (const KSPROPERTY_VIDEOPROCAMP_S *)Data;

    KIRQL irql;
    switch (Request->Id) {
    case KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS: {
        LONG v = prop->Value;
        if (v < -100) v = -100;
        if (v > 100) v = 100;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Isp.Brightness = (int32_t)v;
        KeReleaseSpinLock(&d->CtrlLock, irql);
        return STATUS_SUCCESS;
    }
    case KSPROPERTY_VIDEOPROCAMP_CONTRAST: {
        LONG v = prop->Value;
        if (v < 0) v = 0;
        if (v > 200) v = 200;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Isp.Contrast = (uint32_t)v;
        KeReleaseSpinLock(&d->CtrlLock, irql);
        return STATUS_SUCCESS;
    }
    case KSPROPERTY_VIDEOPROCAMP_SATURATION: {
        LONG v = prop->Value;
        if (v < 0) v = 0;
        if (v > 200) v = 200;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Isp.Saturation = (uint32_t)v;
        KeReleaseSpinLock(&d->CtrlLock, irql);
        return STATUS_SUCCESS;
    }
    case KSPROPERTY_VIDEOPROCAMP_WHITEBALANCE: {
        const BOOLEAN manual = (prop->Flags & KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL) != 0;
        LONG k = prop->Value;
        if (k < 2800) k = 2800;
        if (k > 7500) k = 7500;
        uint32_t gR = 256u, gG = 256u, gB = 256u;
        if (manual) {
            SunxiIspKelvinToGains((uint32_t)k, &gR, &gG, &gB);
        }
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Ae.ManualWb = manual ? true : false;
        if (manual) {
            d->Ae.WbKelvin = (uint32_t)k;
            d->Ae.AwbGainR = gR;
            d->Ae.AwbGainG = gG;
            d->Ae.AwbGainB = gB;
            d->Isp.GainR = gR;
            d->Isp.GainG = gG;
            d->Isp.GainB = gB;
        }
        KeReleaseSpinLock(&d->CtrlLock, irql);
        return STATUS_SUCCESS;
    }
    case KSPROPERTY_VIDEOPROCAMP_GAIN: {
        const BOOLEAN manual = (prop->Flags & KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL) != 0;
        ULONG g16 = (prop->Value < 16) ? 16u : ((prop->Value > 256) ? 256u : (ULONG)prop->Value);
        ULONG expL = 1000u;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Ae.ManualGain = manual ? true : false;
        if (manual) {
            d->Ae.Gain16 = g16;
            d->Isp.AnalogGain16 = g16;
        }
        expL = d->Ae.ExpLines;
        KeReleaseSpinLock(&d->CtrlLock, irql);
        if (manual) {
            AvsQueueExposureGain(d, expL, g16);
        }
        return STATUS_SUCCESS;
    }
    case KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY: {
        if (prop->Value < 0 || prop->Value > 2) return STATUS_INVALID_PARAMETER;
        const uint32_t hz = (prop->Value == 1) ? 50u : ((prop->Value == 2) ? 60u : 0u);
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Ae.PowerLineHz = hz;
        KeReleaseSpinLock(&d->CtrlLock, irql);
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ---- BasicSupport range + default descriptors ---- */

#define DEFINE_AVS_PROP_VALUES(prefix, minVal, maxVal, stepVal, defVal) \
static const KSPROPERTY_STEPPING_LONG prefix##Range[] = { \
    { (ULONG)(stepVal), 0u, { { (LONG)(minVal), (LONG)(maxVal) } } } \
}; \
static const LONG prefix##Default = (LONG)(defVal); \
static const KSPROPERTY_MEMBERSLIST prefix##Members[] = { \
    { \
        { KSPROPERTY_MEMBER_STEPPEDRANGES, sizeof(prefix##Range), RTL_NUMBER_OF(prefix##Range), 0u }, \
        (const VOID *)prefix##Range \
    }, \
    { \
        { KSPROPERTY_MEMBER_VALUES, sizeof(prefix##Default), 1u, KSPROPERTY_MEMBER_FLAG_DEFAULT }, \
        (const VOID *)&prefix##Default \
    } \
}; \
static const KSPROPERTY_VALUES prefix##Values = { \
    { { { { STATIC_KSPROPTYPESETID_General }, VT_I4, 0u } } }, \
    RTL_NUMBER_OF(prefix##Members), \
    prefix##Members \
}

DEFINE_AVS_PROP_VALUES(g_Exposure,   -11,   -1,   1,   -5);
DEFINE_AVS_PROP_VALUES(g_Brightness,-100,  100,   1,    0);
DEFINE_AVS_PROP_VALUES(g_Contrast,     0,  200,   1,  100);
DEFINE_AVS_PROP_VALUES(g_Saturation,   0,  200,   1,  100);
DEFINE_AVS_PROP_VALUES(g_WhiteBal,  2800, 7500, 100, 5000);
DEFINE_AVS_PROP_VALUES(g_Gain,        16,  256,   1,   16);
DEFINE_AVS_PROP_VALUES(g_PowerLine,    0,    2,   1,    1);

static const GUID g_PropSetCameraControl = { STATIC_PROPSETID_VIDCAP_CAMERACONTROL };
static const GUID g_PropSetVideoProcAmp  = { STATIC_PROPSETID_VIDCAP_VIDEOPROCAMP };

static const KSPROPERTY_ITEM g_CamCtrlItems[] = {
    { KSPROPERTY_CAMERACONTROL_EXPOSURE, AvsPropCameraControlGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_CAMERACONTROL_S), AvsPropCameraControlSet, &g_ExposureValues, 0u, NULL, NULL, 0u }
};

static const KSPROPERTY_ITEM g_VideoProcItems[] = {
    { KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS, AvsPropVideoProcGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_VIDEOPROCAMP_S), AvsPropVideoProcSet, &g_BrightnessValues, 0u, NULL, NULL, 0u },
    { KSPROPERTY_VIDEOPROCAMP_CONTRAST, AvsPropVideoProcGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_VIDEOPROCAMP_S), AvsPropVideoProcSet, &g_ContrastValues, 0u, NULL, NULL, 0u },
    { KSPROPERTY_VIDEOPROCAMP_SATURATION, AvsPropVideoProcGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_VIDEOPROCAMP_S), AvsPropVideoProcSet, &g_SaturationValues, 0u, NULL, NULL, 0u },
    { KSPROPERTY_VIDEOPROCAMP_WHITEBALANCE, AvsPropVideoProcGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_VIDEOPROCAMP_S), AvsPropVideoProcSet, &g_WhiteBalValues, 0u, NULL, NULL, 0u },
    { KSPROPERTY_VIDEOPROCAMP_GAIN, AvsPropVideoProcGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_VIDEOPROCAMP_S), AvsPropVideoProcSet, &g_GainValues, 0u, NULL, NULL, 0u },
    { KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY, AvsPropVideoProcGet, sizeof(KSPROPERTY),
      sizeof(KSPROPERTY_VIDEOPROCAMP_S), AvsPropVideoProcSet, &g_PowerLineValues, 0u, NULL, NULL, 0u }
};

const KSPROPERTY_SET g_AvsFilterPropSets[2] = {
    { &g_PropSetCameraControl, RTL_NUMBER_OF(g_CamCtrlItems), g_CamCtrlItems, 0u, NULL },
    { &g_PropSetVideoProcAmp,  RTL_NUMBER_OF(g_VideoProcItems), g_VideoProcItems, 0u, NULL }
};

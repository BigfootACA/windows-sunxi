/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include <wdf.h>

/*
 * Sony IMX214 13MP MIPI CSI-2 sensor control over SpbCx (I2C) and GpioClx.
 * Register tables from radxa/allwinner-bsp (65cfe558),
 * drivers/vin/modules/sensor/imx214/imx214.c.
 */

#define IMX214_CHIP_ID          0x0214u
#define IMX214_REG_MODEL_ID_HI  0x0016u
#define IMX214_REG_MODEL_ID_LO  0x0017u
#define IMX214_REG_MODE_SELECT  0x0100u

typedef struct _IMX214_MODE_TIMING {
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG Vts;
    ULONG Hts;
    ULONG LineTimeNs;
} IMX214_MODE_TIMING;

typedef struct _IMX214_SENSOR {
    WDFIOTARGET I2c;        /* SpbCx I2C target (TWI3 @ 0x10) */
    WDFIOTARGET PwdnGpio;   /* GpioClx output (PE8, active-high) */
    WDFIOTARGET ResetGpio;  /* GpioClx output (PE9, active-low: 1=release, 0=reset) */
    USHORT ChipId;
    ULONG CurrentWidth;
    ULONG CurrentHeight;
    ULONG CurrentFps;
    ULONG CurrentVts;
    ULONG CurrentLineTimeNs;
    BOOLEAN Powered;
    BOOLEAN Streaming;
} IMX214_SENSOR;

/* Open I2C (SPB) and GPIO (PWDN, RESET) connection resources from Translated list. */
NTSTATUS Imx214OpenResources(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST Translated,
    _Inout_ IMX214_SENSOR *Sensor);

/* Close SPB / GPIO targets. */
VOID Imx214CloseResources(_Inout_ IMX214_SENSOR *Sensor);

/* 16-bit big-endian register address, 8-bit value I2C read/write. */
NTSTATUS Imx214ReadReg(_In_ const IMX214_SENSOR *Sensor, _In_ USHORT Reg, _Out_ PUCHAR Value);
NTSTATUS Imx214WriteReg(_In_ const IMX214_SENSOR *Sensor, _In_ USHORT Reg, _In_ UCHAR Value);

/* Probe chip ID (0x0214); powers sensor GPIOs on if needed. */
NTSTATUS Imx214Probe(_Inout_ IMX214_SENSOR *Sensor, _Out_opt_ PUSHORT ChipIdOut);

/* Put sensor in standby (0x0100 = 0x00, MIPI lanes enter LP-11). */
NTSTATUS Imx214Standby(_Inout_ IMX214_SENSOR *Sensor);

/* Query sensor mode VTS/HTS/LineTimeNs for a given resolution and target FPS (0 = default 30fps). */
BOOLEAN Imx214GetModeTiming(
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Fps,
    _Out_ IMX214_MODE_TIMING *TimingOut);

/* Program mode registers (1920x1080@30/60, 3840x2160@30, or 4208x3120 RAW10 4-lane) and start streaming. */
NTSTATUS Imx214StartStreamEx(
    _Inout_ IMX214_SENSOR *Sensor,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Fps);

/* Legacy 30fps wrapper around Imx214StartStreamEx. */
NTSTATUS Imx214StartStream(_Inout_ IMX214_SENSOR *Sensor, _In_ ULONG Width, _In_ ULONG Height);

/* Update coarse integration time (lines) and analog gain (16 = 1x .. 256 = 16x). */
NTSTATUS Imx214SetExposureGain(_Inout_ IMX214_SENSOR *Sensor, _In_ ULONG ExposureLines, _In_ ULONG Gain16);

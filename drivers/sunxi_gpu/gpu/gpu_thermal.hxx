/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>

/*
 * GPU thermal cap for the DVFS governor (task 38).
 *
 * Source: the GPU channel (THS channel 4 on the A733) of sunxi_thermal_sensor's
 * owner device (RADXA510), read through its kernel-only interface
 * GUID_SUNXI_THS_CHANNELS (drivers/sunxi_thermal_sensor/sunxi_ths_interface.h).
 *
 * Policy, from the vendor sun60iw2p1 DT gpu_thermal_zone (power allocator):
 *  - below 90 C (gpu_target) no cap;
 *  - at or above 90 C the cap drops one level per second, at most three
 *    levels below the top (cooling states 0..3 of map1);
 *  - at or above 110 C (gpu_crit, cooling state 3) the cap is the lowest level;
 *  - below 85 C the cap rises one level per second (5 C hysteresis; the DT
 *    gives 0, which would oscillate at 1 s steps).
 * No reading (sensor absent, stale, or the owner not started) means no cap:
 * the hardware's autonomous overheat shutdown stays the safety net.
 * Parameters\GpuThermalCap = 0 disables it.
 */

extern ULONG g_SunxiGpuThermalCap;

/* PASSIVE_LEVEL, governor thread only. Returns want limited by the current cap. */
ULONG SunxiGpuThermalLimit(ULONG want, ULONG top);

/* PASSIVE_LEVEL: drop the sensor handle (governor stop / adapter stop). */
VOID SunxiGpuThermalClose();
/* The last GPU channel reading of the governor, tenths of kelvin (0 = none). */
ULONG SunxiGpuThermalLastDeciK();
/* Read the GPU channel in tenths of kelvin (cached <= 1 s, or on-demand at PASSIVE_LEVEL). */
ULONG SunxiGpuThermalReadDeciK();

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// User-mode recovery control of the board's USB Wi-Fi module power.
//
// Open an instance of GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER (power.h)
// for write access; the INF limits the device to SYSTEM and Administrators.
// IOCTL_SUNXI_WLAN_POWER_CYCLE takes no input or output buffer. It drops
// CHIP_EN and the module rail, then restores them, so the USB functions
// disconnect and the chip enumerates again through its firmware loader.
// It is the V1 (legacy) PowerCycle: refused with STATUS_DEVICE_BUSY once a
// V2 function driver has enrolled, because then both functions must agree.
// Synchronous; the caller should expect the Wi-Fi and Bluetooth devices to
// disappear and come back.
#define IOCTL_SUNXI_WLAN_POWER_CYCLE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_WRITE_ACCESS)

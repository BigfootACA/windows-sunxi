/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
// V1 proposed provider ABI. Query only on the controller referenced by the
// port's firmware sunxi,usb-role-switch path. Hold an interface reference
// through each call. Calls at PASSIVE_LEVEL, serialized by the provider.
DEFINE_GUID(GUID_SUNXI_USB_ROLE_INTERFACE,0x5b558c3c,0xf62a,0x471c,0x84,0x0e,0x29,0x2c,0x01,0x68,0xb5,0x33);
typedef enum { SunxiUsbDetached, SunxiUsbDevice, SunxiUsbHost } SUNXI_USB_DATA_ROLE;
typedef struct {
    INTERFACE Header;
    // Provider quiesces outgoing stack, reconfigures PHY and starts incoming stack.
    // On failure retain previous role or expose actual detached state via GetRole.
    NTSTATUS (*SetRole)(PVOID Context, SUNXI_USB_DATA_ROLE Role);
    NTSTATUS (*GetRole)(PVOID Context, SUNXI_USB_DATA_ROLE *Role);
} SUNXI_USB_ROLE_INTERFACE;

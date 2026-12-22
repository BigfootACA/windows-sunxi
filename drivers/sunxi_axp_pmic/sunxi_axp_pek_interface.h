/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <devioctl.h>
// Include initguid.h before this file in one translation unit per driver.
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER, 0x25d389bb,0xfe93,0x4a7c,0x83,0xbe,0x25,0x33,0x98,0x06,0xe7,0x2f);
#define IOCTL_SUNXI_PEK_SUBSCRIBE CTL_CODE(FILE_DEVICE_UNKNOWN,0x800,METHOD_BUFFERED,FILE_ANY_ACCESS)
#define IOCTL_SUNXI_PEK_UNSUBSCRIBE CTL_CODE(FILE_DEVICE_UNKNOWN,0x801,METHOD_BUFFERED,FILE_ANY_ACCESS)
// IRP_MJ_INTERNAL_DEVICE_CONTROL at PASSIVE_LEVEL. Callback runs at PASSIVE_LEVEL,
// must not block or unsubscribe. Context remains valid until unsubscribe completes.
// Subscribe output and unsubscribe input are SUNXI_PEK_TOKEN, scoped to the open file.
// Closing the file also drains callbacks.
typedef VOID (*SUNXI_PEK_CALLBACK)(PVOID Context, BOOLEAN Pressed);
typedef struct { SUNXI_PEK_CALLBACK Callback; PVOID Context; } SUNXI_PEK_SUBSCRIPTION;
typedef struct { ULONGLONG Value; } SUNXI_PEK_TOKEN;

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Include Windows.h and winioctl.h in user mode, or ntddk.h in kernel mode.
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_LEDS,0x17cd5b62,0x9ac0,0x45cd,0x96,0x97,0x78,0x20,0x32,0x9a,0x06,0x20);
#define IOCTL_SUNXI_LED_QUERY CTL_CODE(FILE_DEVICE_UNKNOWN,0x800,METHOD_BUFFERED,FILE_READ_ACCESS)
#define IOCTL_SUNXI_LED_SET CTL_CODE(FILE_DEVICE_UNKNOWN,0x801,METHOD_BUFFERED,FILE_WRITE_ACCESS)
#define SUNXI_LED_OFF 0
#define SUNXI_LED_ON 1
#define SUNXI_LED_HEARTBEAT 2
#define SUNXI_LED_KEEP 3
#define SUNXI_LED_UNKNOWN 2
typedef struct { ULONG Version, Index; } SUNXI_LED_QUERY;
typedef struct { ULONG Version, Index, Mode; } SUNXI_LED_SET;
typedef struct { ULONG Version, Index, Count, Mode, LogicalState; LONG LastStatus; CHAR Label[64]; } SUNXI_LED_INFO;

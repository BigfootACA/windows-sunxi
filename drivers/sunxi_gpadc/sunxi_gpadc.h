/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Include after ntddk.h or windows.h and winioctl.h. All fields are 32-bit.
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_GPADC,
    0x784dac4a,0x3b46,0x455f,0xa1,0xe7,0x31,0x62,0xb9,0x56,0x88,0x15);

#define SUNXI_GPADC_VERSION 1u
#define IOCTL_SUNXI_GPADC_QUERY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x881, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_GPADC_READ  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x882, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _SUNXI_GPADC_CAPS {
    ULONG Version;
    ULONG ChannelCount;
    ULONG ChannelMask;
    ULONG ResolutionBits;
    ULONG ReferenceMicrovolts;
    ULONG ClockHz;
} SUNXI_GPADC_CAPS;

typedef struct _SUNXI_GPADC_READ {
    ULONG Version;
    ULONG Channel;
} SUNXI_GPADC_READ;

typedef struct _SUNXI_GPADC_SAMPLE {
    ULONG Version;
    ULONG Channel;
    ULONG Raw;
    ULONG Microvolts;
} SUNXI_GPADC_SAMPLE;

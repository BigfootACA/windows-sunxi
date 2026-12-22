/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ir_request.h"

/* Private IOCTLs and the WDK irclass_ioctl.h transmit subset share this interface. */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_IR_TX,
    0xa611c102, 0x6110, 0x4e12, 0x8b, 0x11, 0x55, 0x72, 0x00, 0x00, 0x06, 0x11);

#define FILE_DEVICE_SUNXI_IR_TX      0x8028u
#define IOCTL_SUNXI_IR_TX_SEND       CTL_CODE(FILE_DEVICE_SUNXI_IR_TX, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_IR_TX_SEND_NEC   CTL_CODE(FILE_DEVICE_SUNXI_IR_TX, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _SUNXI_IR_TX_REQ {
    ULONG CarrierHz;
    ULONG DutyPermille;
    ULONG SegmentCount; /* followed by SegmentCount IR_SEGMENTs */
} SUNXI_IR_TX_REQ;

typedef struct _SUNXI_IR_TX_NEC_REQ {
    UCHAR Address;
    UCHAR Command;
    USHORT Reserved;
} SUNXI_IR_TX_NEC_REQ;

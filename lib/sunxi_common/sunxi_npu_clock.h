/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/* The miniport reports activity only while DMA and the FE are idle.
 * The callback is synchronous, nonpageable and callable at DISPATCH_LEVEL. */
DEFINE_GUID(GUID_SUNXI_NPU_CLOCK, 0x5bd3d200,0x4e9d,0x4a90,0x8a,0xd8,0x64,0xd3,0xb4,0xd3,0xfe,0x44);
#define SUNXI_NPU_CLOCK_VERSION 1u
typedef struct {
    INTERFACE Header;
    ULONG BootHz;
    NTSTATUS (*Activity)(PVOID context, BOOLEAN busy, ULONG *confirmedHz);
} SUNXI_NPU_CLOCK_INTERFACE;

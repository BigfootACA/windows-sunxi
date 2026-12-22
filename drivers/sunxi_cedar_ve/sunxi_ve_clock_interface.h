/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/* Kernel interface. Each engine announces work under its own submission lock.
 * Only the PEP selects a level and touches the clock. No register or rate
 * arguments are accepted. All callbacks run at PASSIVE_LEVEL. */
DEFINE_GUID(GUID_SUNXI_VE_CLOCK_INTERFACE,
    0xb73747d8,0x1ef5,0x4f39,0x88,0x17,0x24,0x47,0xc7,0xa1,0x56,0xad);
/* An older PEP never exposes the decoder GUID. Keep the VE2 ABI intact. */
DEFINE_GUID(GUID_SUNXI_VE_DEC_CLOCK_INTERFACE,
    0x3947f9cd,0x8cb5,0x44fb,0x80,0x0e,0xd7,0xa1,0x07,0x86,0xfa,0x1c);
#define SUNXI_VE_CLOCK_VERSION 1u
typedef enum {
    VeClockQuery, VeClockBegin, VeClockDone, VeClockIdle
} SUNXI_VE_CLOCK_EVENT;
typedef struct {
    ULONG CurrentMHz, LastFrameMHz, MaxMHz, IdleMs;
    ULONG Changes, Errors, Frames200, Frames300, Frames600, Enabled;
} SUNXI_VE_CLOCK_STATE;
typedef struct {
    INTERFACE Header;
    NTSTATUS (*Report)(PVOID context, SUNXI_VE_CLOCK_EVENT event, ULONG width,
                       ULONG height, ULONG elapsedUs, SUNXI_VE_CLOCK_STATE *state);
} SUNXI_VE_CLOCK_INTERFACE;

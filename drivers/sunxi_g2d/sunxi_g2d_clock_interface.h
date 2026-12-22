/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * G2D clock levels, offered by sunxi_pep (drivers/sunxi_pep/g2d_clock.c)
 * to sunxi_g2d: the PEP owns G2D_CLK (CCU +0xA40, in PEP0's _CRS when the
 * firmware has PcdSunxiPepG2dClock); the G2D driver asks for a level, and only
 * while its engine is idle (no job between asking and the answer). Clocks
 * belong to the PEP, the load is only known to the G2D driver.
 *
 * Levels (PERI0 outputs, glitch-free at idle): 0 = 150 MHz (300 / 2),
 * 1 = 300 MHz (the firmware's boot clock), 2 = 400 MHz. G2D has no rail of
 * its own (VDD_SYS): frequency only. Callers: PASSIVE_LEVEL.
 */
#pragma once

#include <wdm.h>

/* {247DA608-5E2A-49BC-928C-E8598139FC87} */
DEFINE_GUID(GUID_SUNXI_G2D_CLOCK_INTERFACE,
    0x247da608, 0x5e2a, 0x49bc, 0x92, 0x8c, 0xe8, 0x59, 0x81, 0x39, 0xfc, 0x87);

#define SUNXI_G2D_CLOCK_INTERFACE_VERSION 1u
#define SUNXI_G2D_CLOCK_LEVELS            3u

/* Sets level (clamped to the PEP's G2dMaxMHz); *OutHz: the clock now. The
 * engine must be idle. STATUS_DEVICE_NOT_READY: the PEP has no G2D_CLK. */
typedef NTSTATUS (*PFN_SUNXI_G2D_CLOCK_SET_LEVEL)(
    _In_ PVOID Context,
    _In_ ULONG Level,
    _Out_opt_ ULONG *OutHz);

typedef struct _SUNXI_G2D_CLOCK_INTERFACE {
    INTERFACE Header;
    ULONG Levels;                               /* usable levels (G2dMaxMHz) */
    ULONG LevelHz[SUNXI_G2D_CLOCK_LEVELS];
    PFN_SUNXI_G2D_CLOCK_SET_LEVEL SetLevel;
} SUNXI_G2D_CLOCK_INTERFACE;

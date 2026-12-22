/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../../lib/sunxi_common/sunxi_common.h"
#include "../../lib/sunxi_common/sunxi_pep_features.h"

_IRQL_requires_(PASSIVE_LEVEL)
VOID PepInitializeFeaturePolicy(_In_ PDRIVER_OBJECT Driver);

_IRQL_requires_(PASSIVE_LEVEL)
ULONGLONG PepReadFeatureMask(_In_ SUNXI_DSD Dsd);

/* GPU0_CLK divider from Parameters\GpuClkDivider (REG_DWORD): 4 gives
   PLL_GPU0 / 4, anything else (or no value) the default / 2. Read once in
   DriverEntry; a change needs a reboot. */
ULONG PepGpuClockDivider(VOID);

/* GPU0_CLK parent from Parameters\GpuClkParent (REG_DWORD): 0 = pll-gpu
   (with GpuClkDivider), 1..5 = PLL_PERI0 800M/600M/400M/300M/200M after
   power-up; no value or an invalid one = 2 (PERI0 600M). Read once in
   DriverEntry. */
ULONG PepGpuClockParent(VOID);

/* PLL_GPU0 output frequency in MHz from Parameters\GpuPllMHz (REG_DWORD,
   200..800; 0 or no value = keep the firmware's PLL). When set, the PLL is
   reprogrammed (N, P0 for the fastest clock not above it on the DCXO) and
   the GPU0_CLK cycle mask is 0, so the core runs at a true clock; use with
   GpuClkParent = 0. Read once in DriverEntry. */
ULONG PepGpuPllMHz(VOID);

/* GPU OPP cap in MHz from Parameters\GpuOppMHz (REG_DWORD): the fastest OPP
   of the firmware GPU DVFS table not above it is the top level sunxi_gpu
   may ask for (and the one a lease powers up at). 0 or no value = no cap.
   Read once in DriverEntry. */
ULONG PepGpuOppMHz(VOID);

/* FALSE when Parameters\GpuDvfs = 0 (GPU DVFS off). Read once in DriverEntry. */
BOOLEAN PepGpuDvfsEnabled(VOID);

/* G2D clock levels (g2d_clock.c): FALSE when Parameters\G2dDvfs = 0; the
   fastest level in MHz from Parameters\G2dMaxMHz (150..400, default 400). */
BOOLEAN PepG2dDvfsEnabled(VOID);
ULONG PepG2dMaxMHz(VOID);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <pepfx.h>
#include "../../lib/sunxi_common/sunxi_common.h"

/*
 * Processor performance (PPM) for the A733 CPU clusters.
 *
 * Firmware publishes the per-cluster OPP tables in PEP0 _DSD
 * (sunxi,dvfs-*) and pins both CPU rails at the voltage of the top OPP of
 * each cluster, so every OPP is reachable by changing the PLL alone.
 * PERF_SET is one bounded MMIO write (N | UPDATE in a single store); the
 * hardware LFM ramps to the new frequency. A request that arrives while
 * the PLL is still ramping is held and applied by a timer once it locks.
 *
 * Without a mapped PLL aperture (no PEP0 _CRS entry) the module runs in
 * probe mode: it answers Windows and records requests but writes nothing.
 */

#define PPM_DOMAINS 2           /* cpu-l, cpu-b */
#define PPM_MAX_OPPS 16
#define PPM_MAX_CPUS 8

/* Parse sunxi,dvfs-* from PEP0 _DSD. STATUS_NOT_FOUND when absent. */
NTSTATUS PpmParse(SUNXI_DSD Dsd);

/* Claim the CPU PLL aperture (raw 0x08870000) from the start resources, if present. */
VOID PpmAttachResources(PCM_RESOURCE_LIST Raw, PCM_RESOURCE_LIST Translated);
VOID PpmDetachResources(VOID);
VOID PpmReset(VOID);

BOOLEAN PpmReady(VOID);

/* DPM hooks for processor devices; return TRUE when the id belongs to PPM. */
BOOLEAN PpmPrepareDevice(PEP_PREPARE_DEVICE *Prepare);
BOOLEAN PpmAbandonDevice(PEP_ABANDON_DEVICE *Abandon);
BOOLEAN PpmRegisterDevice(PEP_REGISTER_DEVICE_V2 *Register);
BOOLEAN PpmUnregisterDevice(PEP_UNREGISTER_DEVICE *Unregister);

PEPCALLBACKNOTIFYPPM PpmNotify;

/* The ACPI PDO (\_SB.PEP0) that claims the CPU rails on the PMIC; before PpmAttachResources. */
VOID PpmSetConsumer(PDEVICE_OBJECT Pdo);
/* DriverEntry: owner of the PMIC removal notification (the image never unloads). */
VOID PpmSetDriver(PDRIVER_OBJECT Driver);
/* System shutdown: CPU rails back to the firmware boot voltage. PASSIVE_LEVEL. */
VOID PpmShutdown(VOID);
VOID PpmTraceDsu(VOID);

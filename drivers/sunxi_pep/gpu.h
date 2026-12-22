/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>

/*
 * GPU power lease provider (GUID_SUNXI_GPU_POWER_INTERFACE v1, see
 * drivers/sunxi_gpu/gpu/sunxi_gpu_power_interface.h) for sunxi_gpu.
 *
 * PEP0 _CRS carries three exact apertures when firmware enables the GPU row
 * (PcdSunxiPepGpu): PLL_GPU0_CTRL (4 bytes), GPU0_CLK + GPU0_BGR (8 bytes) and
 * the PCK-600 GPU domains 5 + 6 (0x2000 bytes). Without all three the
 * interface is never enabled and sunxi_gpu fails closed.
 *
 * Nothing here reads GPU MMIO (0x01800000).
 */

VOID GpuInitialize(VOID);

/* START: claim the apertures and enable the device interface on the PEP0 PDO. */
VOID GpuAttachResources(PDEVICE_OBJECT Fdo, PDEVICE_OBJECT Pdo, PCM_RESOURCE_LIST Raw, PCM_RESOURCE_LIST Translated);

/* STOP / REMOVE / shutdown: revoke a held lease (callback first), power the GPU
   down, disable the interface and unmap. */
VOID GpuDetachResources(BOOLEAN Surprise);

/* STATUS_DEVICE_BUSY while a lease is held (refuses QUERY_STOP / QUERY_REMOVE). */
NTSTATUS GpuCanQuiesce(VOID);

/* IRP_MN_QUERY_INTERFACE: STATUS_SUCCESS when the request was ours and filled,
   STATUS_NOT_SUPPORTED when it is for another interface (forward it). */
NTSTATUS GpuQueryInterface(PIO_STACK_LOCATION Stack);

/*
 * GPU DVFS (docs/acpi-interface.md 4.2). The firmware publishes the GPU OPP
 * table (sunxi,gpu-dvfs-*) and authorizes PEP0 on the GPU rail; the vreg
 * worker (vreg.inc) votes that rail for the OPP gpu.c wants and grants it
 * back. A lease powers up at the wanted level (initially the top one,
 * capped by GpuOppMHz) as far as the rail grants; sunxi_gpu then moves it
 * with SetPerformance (interface v2) and tells the GPU firmware the clock.
 */
#include "../../lib/sunxi_common/sunxi_common.h"

/* PEP0 START, before PpmParse: read sunxi,gpu-dvfs-*; nothing when absent. */
VOID GpuParseDvfs(SUNXI_DSD Dsd);

/* vreg.inc hooks, PASSIVE_LEVEL. GpuDvfsRail: TRUE with the rail name and its
   boot voltage when GPU DVFS is active. */
BOOLEAN GpuDvfsRail(PCSTR *Name, ULONG *BootUv);
ULONG GpuDvfsWantUv(VOID);                 /* voltage of the wanted OPP */
VOID GpuDvfsSetGrant(ULONG Uv);            /* the rail now covers Uv (or no more than Uv) */
BOOLEAN GpuDvfsSettled(ULONG Uv);          /* nothing running needs more than Uv */
VOID GpuDvfsReapply(VOID);                 /* the grant changed */
VOID GpuDvfsKickVreg(VOID);                /* vreg.inc: the wanted level changed */

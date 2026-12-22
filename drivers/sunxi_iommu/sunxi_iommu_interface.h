/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_iommu kernel interface (ACPI\RADXA030, the A733 IOMMU).
 *
 * One page table serves every master. A master is bypassed (works on
 * physical addresses, as at hand-off) until its driver asks for
 * translation; the display engine is never switched.
 *
 * Address space (32-bit, what the masters can emit):
 *   [SUNXI_IOMMU_IOVA_BASE, SUNXI_IOMMU_IOVA_LIMIT)  mappings made by MapPages
 *   [0x40000000, 4 GiB)                               identity mappings (DRAM)
 * so a master under translation can still be handed physical addresses
 * (MapIdentity) next to scattered buffers (MapPages).
 *
 * Callers: PASSIVE_LEVEL. Map functions are safe against each other.
 */
#pragma once

#include <wdm.h>

/* {554E5849-494F-4D01-9A10-53554E584901} */
DEFINE_GUID(GUID_SUNXI_IOMMU_INTERFACE,
    0x554e5849, 0x494f, 0x4d01, 0x9a, 0x10, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x01);

#define SUNXI_IOMMU_INTERFACE_VERSION 1u

/* Master ids (device tree "masters"; instance = id / 6). */
/*
 * Camera (PCK_VI power domain, instance 0): CSI = the VIN capture writers
 * (vinc / scaler nodes, iommus = <&mmu_aw 1 0>); ISP = ISP and TDM
 * (iommus = <&mmu_aw 2 0>). TRM V0.91 p.407: iommu0 serves USB0_USB1, CSI,
 * ISP, VE_ENC. Their micro TLB registers may be touched only while PCK_VI
 * is on.
 */
#define SUNXI_IOMMU_MASTER_USB      0u
#define SUNXI_IOMMU_MASTER_CSI      1u
#define SUNXI_IOMMU_MASTER_ISP      2u
#define SUNXI_IOMMU_MASTER_VE_ENC   3u
#define SUNXI_IOMMU_MASTER_VE_DEC0  6u
#define SUNXI_IOMMU_MASTER_VE_DEC1  7u
#define SUNXI_IOMMU_MASTER_DE0      8u
#define SUNXI_IOMMU_MASTER_DI       9u      /* de-interlacer (DE_SYS, instance 1): iommus = <&mmu_aw 9 1> */
#define SUNXI_IOMMU_MASTER_G2D      10u
#define SUNXI_IOMMU_MASTERS         12u

#define SUNXI_IOMMU_IOVA_BASE       0x00100000u
#define SUNXI_IOMMU_IOVA_LIMIT      0x40000000u
#define SUNXI_IOMMU_IDENTITY_BASE   0x40000000ull
#define SUNXI_IOMMU_IDENTITY_LIMIT  0x100000000ull

#define SUNXI_IOMMU_READ            0x1u
#define SUNXI_IOMMU_WRITE           0x2u

/*
 * Maps PageCount pages (physical frame numbers, any order, anywhere in the
 * 34-bit physical space) at a fresh IOVA range, returned in *Iova.
 */
typedef NTSTATUS (*PFN_SUNXI_IOMMU_MAP_PAGES)(
    _In_ PVOID Context,
    _In_reads_(PageCount) const PFN_NUMBER *Pages,
    _In_ ULONG PageCount,
    _In_ ULONG Access,
    _Out_ ULONG *Iova);

/* Undoes one MapPages (the IOVA and byte count it covered). */
typedef VOID (*PFN_SUNXI_IOMMU_UNMAP)(
    _In_ PVOID Context,
    _In_ ULONG Iova,
    _In_ ULONG PageCount);

/*
 * Makes [Phys, Phys + Bytes) reachable at IOVA = Phys (DRAM below 4 GiB
 * only). Identity entries are never taken down: they grant nothing a
 * bypassed master does not have.
 */
typedef NTSTATUS (*PFN_SUNXI_IOMMU_MAP_IDENTITY)(
    _In_ PVOID Context,
    _In_ ULONGLONG Phys,
    _In_ ULONGLONG Bytes);

/* Translation on or off for one master. The master must be idle. */
typedef NTSTATUS (*PFN_SUNXI_IOMMU_SET_TRANSLATION)(
    _In_ PVOID Context,
    _In_ ULONG Master,
    _In_ BOOLEAN Translate);

typedef struct _SUNXI_IOMMU_INTERFACE {
    INTERFACE Header;
    PFN_SUNXI_IOMMU_MAP_PAGES MapPages;
    PFN_SUNXI_IOMMU_UNMAP Unmap;
    PFN_SUNXI_IOMMU_MAP_IDENTITY MapIdentity;
    PFN_SUNXI_IOMMU_SET_TRANSLATION SetTranslation;
} SUNXI_IOMMU_INTERFACE;

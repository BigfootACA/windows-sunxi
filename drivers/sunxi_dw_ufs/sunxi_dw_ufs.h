/*
 * sunxi_dw_ufs: Storport miniport for the DesignWare UFS host on
 * Allwinner SoCs (non-coherent DMA).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "ufshci.h"

#define UFS_LOG(fmt, ...) \
    StorPortDebugPrint(0, "sunxi_dw_ufs: " fmt "\n", __VA_ARGS__)

#define UFS_MAX_SLOTS          32
#define UFS_MAX_LUNS           8
#define UFS_MAX_TRANSFER       ((UFS_MAX_PRDT - 1) * PAGE_SIZE)
#define UFS_DEFAULT_MAX_GEAR   4

/*
 * Uncached (DMA common buffer) layout:
 *   0x0000  transfer request list (32 x 32 bytes, 1 KiB aligned)
 *   0x0400  task management request list (8 x 80 bytes, 1 KiB aligned)
 *   0x1000  command descriptors (UFS_MAX_SLOTS x UCD_SIZE, 128-byte aligned)
 *   then    per-slot bounce buffers (UFS_MAX_SLOTS x UFS_BOUNCE_SIZE, page
 *           aligned) for the data of commands other than READ / WRITE.
 *
 * Those buffers (REPORT LUNS, INQUIRY, MODE SENSE, UNMAP lists, ...) come
 * from pool allocations that share cache lines with other data and have
 * lengths that are not whole dwords. With non-coherent DMA a CPU write to
 * the rest of a shared line can be written back over what the device
 * stored, and PRDT byte counts must be dword multiples, so such data goes
 * through an uncached bounce buffer instead. READ / WRITE buffers are
 * mapped for DMA by Storport / the HAL directly.
 */
#define UFS_BOUNCE_SIZE        0x1000
#define UNCACHED_UTRL_OFFSET   0x0000
#define UNCACHED_UTMRL_OFFSET  0x0400
#define UNCACHED_UCD_OFFSET    0x1000
#define UNCACHED_BOUNCE_OFFSET_FOR(slots) \
    ((UNCACHED_UCD_OFFSET + (slots) * UCD_SIZE + (UFS_BOUNCE_SIZE - 1)) & ~(UFS_BOUNCE_SIZE - 1))
#define UNCACHED_BOUNCE_OFFSET UNCACHED_BOUNCE_OFFSET_FOR(UFS_MAX_SLOTS)
#define UNCACHED_SIZE          (UNCACHED_BOUNCE_OFFSET + UFS_MAX_SLOTS * UFS_BOUNCE_SIZE)

/*
 * Crash dump / hibernation (dump mode): the dump copy of the driver gets no
 * pool and no new common buffer. Its memory is the dump region that the
 * live driver asked Storport to set aside at boot
 * (PORT_CONFIGURATION_INFORMATION.RequestedDumpBufferSize), handed over in
 * ci->DumpRegion: a common buffer of the same DMA adapter, so uncached like
 * the live lists. Layout there: the lists, one command descriptor (one
 * slot; the dump port sends one request at a time) and one bounce buffer
 * that ALL data goes through, READ / WRITE included, so nothing depends on
 * cache maintenance of the dump port's buffers. The largest transfer is
 * the bounce size.
 */
#define UFS_DUMP_BOUNCE_SIZE   0x10000
#define UFS_DUMP_BUFFER_SIZE   (UNCACHED_BOUNCE_OFFSET_FOR(1) + UFS_DUMP_BOUNCE_SIZE)

typedef struct _UFS_ADAPTER {
    PUCHAR                  Regs;
    ULONG                   Cap;
    ULONG                   Version;
    ULONG                   Slots;          /* min(NUTRS, UFS_MAX_SLOTS) */
    BOOLEAN                 Addr64;
    BOOLEAN                 Ready;
    BOOLEAN                 DumpMode;       /* any DUMP_MODE_* */
    UCHAR                   DumpKind;       /* ci->DumpMode */
    ULONG                   MaxGear;

    PUCHAR                  Uncached;
    PHYSICAL_ADDRESS        UncachedPa;
    ULONG                   BounceOffset;   /* from Uncached */
    ULONG                   BounceSize;     /* per slot */

    ULONG                   DumpIo;         /* dump mode: requests sent */
    ULONG                   DumpErrors;     /* dump mode: requests failed */

    PSCSI_REQUEST_BLOCK     Srb[UFS_MAX_SLOTS];
    ULONG                   Outstanding;    /* slots rung and not completed */
    ULONG                   Bounced;        /* slots whose data uses the bounce buffer */

    ULONG                   FatalCount;
    ULONG                   UicErrorCount;
} UFS_ADAPTER, *PUFS_ADAPTER;

static __forceinline ULONG UfsRead(PUFS_ADAPTER a, ULONG off)
{
    return StorPortReadRegisterUlong(a, (PULONG)(a->Regs + off));
}

static __forceinline void UfsWrite(PUFS_ADAPTER a, ULONG off, ULONG v)
{
    StorPortWriteRegisterUlong(a, (PULONG)(a->Regs + off), v);
}

static __forceinline PUTP_TRD UfsTrd(PUFS_ADAPTER a, ULONG slot)
{
    return (PUTP_TRD)(a->Uncached + UNCACHED_UTRL_OFFSET) + slot;
}

static __forceinline PUCHAR UfsUcd(PUFS_ADAPTER a, ULONG slot)
{
    return a->Uncached + UNCACHED_UCD_OFFSET + (SIZE_T)slot * UCD_SIZE;
}

static __forceinline ULONG64 UfsUcdPa(PUFS_ADAPTER a, ULONG slot)
{
    return (ULONG64)a->UncachedPa.QuadPart + UNCACHED_UCD_OFFSET + (ULONG64)slot * UCD_SIZE;
}

static __forceinline PUCHAR UfsBounce(PUFS_ADAPTER a, ULONG slot)
{
    return a->Uncached + a->BounceOffset + (SIZE_T)slot * a->BounceSize;
}

static __forceinline ULONG64 UfsBouncePa(PUFS_ADAPTER a, ULONG slot)
{
    return (ULONG64)a->UncachedPa.QuadPart + a->BounceOffset + (ULONG64)slot * a->BounceSize;
}

/*
 * Order writes to the uncached descriptors before the doorbell write, and
 * the doorbell / status reads before descriptor reads.
 */
static __forceinline void UfsBarrier(void)
{
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

/* ufshci.c */
BOOLEAN UfsInitController(PUFS_ADAPTER a, BOOLEAN AllowReuse);
void    UfsStopController(PUFS_ADAPTER a);
void    UfsBuildTrd(PUFS_ADAPTER a, ULONG slot, ULONG dd, ULONG prdtEntries);

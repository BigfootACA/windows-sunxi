/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include "deinterlacer_validate.h"

/*
 * Direct kernel-mode zero-copy interface exposed by sunxi_deinterlacer (ACPI\RADXA940,
 * the A733 de-interlacer) for sunxi_gpu (D3D11 video processor
 * de-interlacing / TNR, DXVA-HD) via IRP_MN_QUERY_INTERFACE, found the same
 * way as the G2D and VE interfaces: a device interface of this GUID, opened,
 * then queried with the same GUID.
 *
 * {554E5849-4449-4401-9A10-53554E584901}
 *
 * Model: a stream holds the history the engine needs between frames (the
 * motion-flag buffers it reads and writes, the TNR gain, the film-mode VOF
 * line buffers); a process call names the frames by device address and
 * returns when the engine is done (synchronous, PASSIVE_LEVEL). One engine:
 * calls of every stream are serialized.
 *
 * Addresses (SUNXI_DEINTERLACER_PLANE.Addr) are in one of two spaces, as with the G2D:
 *  - physical DRAM addresses (at or above SUNXI_IOMMU_IDENTITY_BASE);
 *  - IOVAs (below it): pages the caller mapped with sunxi_iommu's MapPages.
 * When sunxi_iommu is there (SUNXI_DEINTERLACER_CAP_IOVA), the DI (IOMMU master 9)
 * translates and every physical address of a job is mapped at itself
 * first, so the two may be mixed; physical addresses must then be below
 * 4 GiB. Without it IOVAs are refused. Each plane also says how many bytes
 * the caller owns behind its address (SUNXI_DEINTERLACER_PLANE.Bytes): the call is
 * refused (Result.Check != 0, nothing started) unless every plane fits.
 * The caller keeps the memory in place until the call returns.
 */
DEFINE_GUID(GUID_SUNXI_DEINTERLACER_INTERFACE,
    0x554e5849, 0x4449, 0x4401, 0x9a, 0x10, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x01);

#define SUNXI_DEINTERLACER_INTERFACE_VERSION 1u

/* SUNXI_DEINTERLACER_CAPS.Flags */
#define SUNXI_DEINTERLACER_CAP_TNR            0x1u    /* temporal noise reduction */
#define SUNXI_DEINTERLACER_CAP_FILM_STATS     0x2u    /* film mode detection statistics (Result.Stats) */
#define SUNXI_DEINTERLACER_CAP_FILM_LOCK      0x4u    /* the driver detects cadences and weaves itself (phase B; 0 now) */
#define SUNXI_DEINTERLACER_CAP_IOVA           0x8u    /* IOVAs accepted: sunxi_iommu translates for the DI */

typedef struct _SUNXI_DEINTERLACER_CAPS {
    ULONG Size;
    ULONG Version;          /* SUNXI_DEINTERLACER_INTERFACE_VERSION */
    ULONG IpVersion;        /* DI IP_VERSION register (0x1C) */
    ULONG Functions;        /* DI FUNC_VSN register (0x0C): which blocks exist */
    ULONG MinWidth, MinHeight;
    ULONG MaxWidth, MaxHeight;
    ULONG SizeAlign;        /* width and height multiple of this */
    ULONG Modes;            /* bit (1 << SUNXI_DEINTERLACER_MODE) */
    ULONG Formats;          /* bit (1 << SUNXI_DEINTERLACER_FORMAT) */
    ULONG Flags;            /* SUNXI_DEINTERLACER_CAP_* */
} SUNXI_DEINTERLACER_CAPS;

/* SUNXI_DEINTERLACER_STREAM_DESC.Flags: none defined yet. */
typedef struct _SUNXI_DEINTERLACER_STREAM_DESC {
    ULONG Size;             /* sizeof(SUNXI_DEINTERLACER_STREAM_DESC) */
    ULONG Width;            /* every process call of the stream uses this size */
    ULONG Height;
    ULONG Flags;
} SUNXI_DEINTERLACER_STREAM_DESC;

typedef struct _SUNXI_DEINTERLACER_PROCESS_RESULT {
    ULONG Size;             /* sizeof(SUNXI_DEINTERLACER_PROCESS_RESULT), set by the caller */
    ULONG Check;            /* SUNXI_DEINTERLACER_CHECK: != 0 refused, nothing started */
    ULONG IrqStatus;        /* DI STATUS register when the job ended */
    ULONG TnrGain;          /* TNR strength the job used (0: TNR off) */
    ULONG ElapsedUs;        /* start to finish interrupt */
    ULONG FilmLocked;       /* phase A: always 0 (no cadence detector yet) */
    ULONGLONG Sequence;     /* jobs of this stream so far, this one included */
    SUNXI_DEINTERLACER_HW_STATS Stats;/* what the engine measured (film mode, interlace detection, TNR) */
} SUNXI_DEINTERLACER_PROCESS_RESULT;

typedef NTSTATUS (*PFN_SUNXI_DEINTERLACER_QUERY_CAPS)(
    _In_ PVOID Context,
    _Out_ SUNXI_DEINTERLACER_CAPS *Caps);

/*
 * PASSIVE_LEVEL. Allocates the stream's motion-flag buffers (two of
 * max(pitch, width) x height bytes, physically contiguous, below 4 GiB) and
 * returns an opaque handle. STATUS_INSUFFICIENT_RESOURCES if they cannot be
 * had; nothing is reserved in advance.
 */
typedef NTSTATUS (*PFN_SUNXI_DEINTERLACER_OPEN_STREAM)(
    _In_ PVOID Context,
    _In_ const SUNXI_DEINTERLACER_STREAM_DESC *Desc,
    _Out_ ULONG_PTR *Stream);

/* PASSIVE_LEVEL. Waits for a job of the stream that is running, then frees it. */
typedef VOID (*PFN_SUNXI_DEINTERLACER_CLOSE_STREAM)(
    _In_ PVOID Context,
    _In_ ULONG_PTR Stream);

/*
 * PASSIVE_LEVEL; returns when the engine is done or timed out (1 s).
 *   STATUS_SUCCESS, Result->Check == 0: done, outputs written.
 *   STATUS_SUCCESS, Result->Check != 0: refused by the checks.
 *   STATUS_INVALID_HANDLE: unknown or closed stream.
 *   STATUS_NOT_SUPPORTED: IOVAs without translation, or a physical
 *     address the IOMMU cannot map at itself.
 *   STATUS_IO_TIMEOUT: the engine did not finish; it was reset.
 *   STATUS_DEVICE_NOT_READY: the device is stopped or faulted.
 * A change of mode, of TNR on/off, film mode on/off or the output count
 * restarts the stream's history (as SUNXI_DEINTERLACER_FLAG_RESET_HISTORY does).
 */
typedef NTSTATUS (*PFN_SUNXI_DEINTERLACER_PROCESS)(
    _In_ PVOID Context,
    _In_ ULONG_PTR Stream,
    _In_ const SUNXI_DEINTERLACER_PROCESS_DESC *Desc,
    _Out_ SUNXI_DEINTERLACER_PROCESS_RESULT *Result);

typedef struct _SUNXI_DEINTERLACER_INTERFACE {
    INTERFACE Header;
    PFN_SUNXI_DEINTERLACER_QUERY_CAPS QueryCaps;
    PFN_SUNXI_DEINTERLACER_OPEN_STREAM OpenStream;
    PFN_SUNXI_DEINTERLACER_CLOSE_STREAM CloseStream;
    PFN_SUNXI_DEINTERLACER_PROCESS Process;
} SUNXI_DEINTERLACER_INTERFACE;

#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>

/*
 * Versioned PASSIVE_LEVEL kernel ABI between the platform power owner
 * (RADXA001 / sunxi_pep or partner power provider) and sunxi_gpu (RADXA801)
 * for exclusive, fail-closed PowerVR/Mali GPU_CORE power-domain leases.
 *
 * Contract (docs/acpi-interface.md & docs/bringup/sunxi-gpu-plan.md):
 *  - Acquire() succeeds ONLY after rails, PCK TOP+CORE domains, isolation,
 *    resets, core/AHB/MBUS clocks and bus readiness are verified without
 *    reading GPU MMIO.
 *  - Any missing provider, timeout, or revoked lease forces sunxi_gpu to
 *    fail closed: no GPU MMIO access and no GPU DMA.
 */
DEFINE_GUID(
    GUID_SUNXI_GPU_POWER_INTERFACE,
    0x4e19b7a2, 0x8c31, 0x4b5d, 0xa4, 0x73, 0x2f, 0x91, 0x5c, 0x6e, 0x08, 0x31);

#define SUNXI_GPU_POWER_INTERFACE_VERSION 1u

typedef enum _SUNXI_GPU_POWER_STATE {
    SunxiGpuPowerOff      = 0,
    SunxiGpuPowerReady    = 1,
    SunxiGpuPowerFaulted  = 2,
    SunxiGpuPowerRevoked  = 3,
} SUNXI_GPU_POWER_STATE;

typedef struct _SUNXI_GPU_POWER_LEASE {
    ULONG Size;
    ULONG Version;
    ULONG State;            /* SUNXI_GPU_POWER_STATE */
    ULONG CoreClockHz;      /* Actual verified GPU core clock in Hz */
    ULONG PhysAddrBits;     /* Verified DMA physical address width (e.g. 40) */
    BOOLEAN CacheCoherent;  /* FALSE on A733 (non-coherent UMA) */
    BOOLEAN IommuEnabled;   /* FALSE on A733 (direct physical DMA) */
    UCHAR Reserved[2];
    ULONGLONG LeaseToken;   /* Opaque non-zero token returned by Acquire */
} SUNXI_GPU_POWER_LEASE;

typedef VOID (*PFN_SUNXI_GPU_POWER_NOTIFY)(
    _In_ PVOID CallbackContext,
    _In_ SUNXI_GPU_POWER_STATE NewState);

typedef struct _SUNXI_GPU_POWER_INTERFACE {
    INTERFACE Header;
    NTSTATUS (*Acquire)(
        _In_ PVOID Context,
        _Out_ SUNXI_GPU_POWER_LEASE *Lease);
    VOID (*Release)(
        _In_ PVOID Context,
        _In_ ULONGLONG LeaseToken);
    NTSTATUS (*QueryStatus)(
        _In_ PVOID Context,
        _Out_ SUNXI_GPU_POWER_LEASE *Status);
    NTSTATUS (*RegisterNotify)(
        _In_ PVOID Context,
        _In_ PFN_SUNXI_GPU_POWER_NOTIFY Callback,
        _In_ PVOID CallbackContext);
    VOID (*UnregisterNotify)(
        _In_ PVOID Context,
        _In_ PFN_SUNXI_GPU_POWER_NOTIFY Callback,
        _In_ PVOID CallbackContext);
} SUNXI_GPU_POWER_INTERFACE;

/*
 * Version 2 (same GUID; QueryInterface with Version 2 and the v2 Size) adds
 * GPU performance levels (GPU DVFS, docs/acpi-interface.md 4.2). The first
 * member is the whole v1 interface, so a v2 provider also answers v1.
 *
 *  - QueryPerformance: the provider's levels (ascending core clock) and which
 *    one runs; LevelCount 0 = no performance control.
 *  - SetPerformance: run Level under the held lease. Slower levels take
 *    effect at once; a faster one only as far as the GPU rail already
 *    grants (the provider raises the rail in the background, ask again).
 *    Returns the core clock now running. The caller tells the GPU firmware
 *    about a changed clock. PASSIVE_LEVEL; never while the GPU is reset.
 */
#define SUNXI_GPU_POWER_INTERFACE_VERSION_2 2u
#define SUNXI_GPU_PERF_MAX_LEVELS 16u

typedef struct _SUNXI_GPU_PERF_INFO {
    ULONG Size;
    ULONG LevelCount;
    ULONG LevelKhz[SUNXI_GPU_PERF_MAX_LEVELS];
    ULONG CurrentLevel;     /* level running under the lease (0 without one) */
    ULONG GrantedLevel;     /* fastest level the GPU rail covers now */
    ULONG CoreClockHz;      /* actual core clock, 0 without a lease */
} SUNXI_GPU_PERF_INFO;

typedef struct _SUNXI_GPU_POWER_INTERFACE_V2 {
    SUNXI_GPU_POWER_INTERFACE V1;
    NTSTATUS (*QueryPerformance)(
        _In_ PVOID Context,
        _Out_ SUNXI_GPU_PERF_INFO *Info);
    NTSTATUS (*SetPerformance)(
        _In_ PVOID Context,
        _In_ ULONGLONG LeaseToken,
        _In_ ULONG Level,
        _Out_ ULONG *CoreClockHz);
} SUNXI_GPU_POWER_INTERFACE_V2;

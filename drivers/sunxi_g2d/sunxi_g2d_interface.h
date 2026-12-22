/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include "g2d_hw.h"

/*
 * Direct kernel-mode zero-copy interface exposed by sunxi_g2d (ACPI\RADXA910)
 * for sunxi_gpu (WDDM Copy / Present Blt / Blend / YUV CSC acceleration)
 * via IRP_MN_QUERY_INTERFACE.
 *
 * {554E5849-4732-4401-9A10-53554E584901}
 */
DEFINE_GUID(GUID_SUNXI_G2D_INTERFACE,
    0x554e5849, 0x4732, 0x4401, 0x9a, 0x10, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x01);

#define SUNXI_G2D_INTERFACE_VERSION 1u

typedef struct _SUNXI_G2D_CAPS {
    ULONG Size;
    ULONG Version;
    ULONG IpVersion;
    ULONG MaxWidth;
    ULONG MaxHeight;
    ULONG MaxRotDim;
    ULONG Capabilities; /* bit 0=fill, 1=blit, 2=rotate, 3=blend, 4=scale_csc */
} SUNXI_G2D_CAPS;

typedef NTSTATUS (*PFN_SUNXI_G2D_QUERY_CAPS)(
    _In_ PVOID Context,
    _Out_ SUNXI_G2D_CAPS *OutCaps);

typedef NTSTATUS (*PFN_SUNXI_G2D_SUBMIT_FILL_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_G2D_FILL_DESC *Desc);

typedef NTSTATUS (*PFN_SUNXI_G2D_SUBMIT_BLIT_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_G2D_BLIT_DESC *Desc);

typedef NTSTATUS (*PFN_SUNXI_G2D_SUBMIT_ROTATE_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_G2D_ROT_DESC *Desc);

typedef NTSTATUS (*PFN_SUNXI_G2D_SUBMIT_BLEND_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_G2D_BLEND_DESC *Desc);

typedef NTSTATUS (*PFN_SUNXI_G2D_SUBMIT_SCALE_CSC_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_G2D_SCALE_CSC_DESC *Desc);

typedef struct _SUNXI_G2D_INTERFACE {
    INTERFACE Header;
    PFN_SUNXI_G2D_QUERY_CAPS QueryCaps;
    PFN_SUNXI_G2D_SUBMIT_FILL_PHYS SubmitFillPhys;
    PFN_SUNXI_G2D_SUBMIT_BLIT_PHYS SubmitBlitPhys;
    PFN_SUNXI_G2D_SUBMIT_ROTATE_PHYS SubmitRotatePhys;
    PFN_SUNXI_G2D_SUBMIT_BLEND_PHYS SubmitBlendPhys;
    PFN_SUNXI_G2D_SUBMIT_SCALE_CSC_PHYS SubmitScaleCscPhys;
} SUNXI_G2D_INTERFACE;

/*
 * Interface 2: interface 1 plus the video path (planar / packed YUV in and
 * out, source and destination rectangles, BT.601/709/2020, full or limited
 * range). A separate GUID so interface-1 clients see no change.
 *
 * {554E5849-4732-4402-9A10-53554E584902}
 */
DEFINE_GUID(GUID_SUNXI_G2D_INTERFACE2,
    0x554e5849, 0x4732, 0x4402, 0x9a, 0x10, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x02);

#define SUNXI_G2D_INTERFACE2_VERSION 2u

typedef NTSTATUS (*PFN_SUNXI_G2D_SUBMIT_VIDEO_PHYS)(
    _In_ PVOID Context,
    _In_ const SUNXI_G2D_VIDEO_DESC *Desc);

typedef struct _SUNXI_G2D_INTERFACE2 {
    INTERFACE Header;
    PFN_SUNXI_G2D_QUERY_CAPS QueryCaps;
    PFN_SUNXI_G2D_SUBMIT_FILL_PHYS SubmitFillPhys;
    PFN_SUNXI_G2D_SUBMIT_BLIT_PHYS SubmitBlitPhys;
    PFN_SUNXI_G2D_SUBMIT_ROTATE_PHYS SubmitRotatePhys;
    PFN_SUNXI_G2D_SUBMIT_BLEND_PHYS SubmitBlendPhys;
    PFN_SUNXI_G2D_SUBMIT_SCALE_CSC_PHYS SubmitScaleCscPhys;
    PFN_SUNXI_G2D_SUBMIT_VIDEO_PHYS SubmitVideoPhys;
} SUNXI_G2D_INTERFACE2;

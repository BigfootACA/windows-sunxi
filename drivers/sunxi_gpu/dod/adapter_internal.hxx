#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "adapter.hxx"

namespace sunxi_dod_adapter {

/* Display, child, present, cursor, and bugcheck-display DDIs (adapter_display.cxx). */
NTSTATUS NTAPI Relations(PVOID context, DXGK_CHILD_DESCRIPTOR *children, ULONG bytes);
NTSTATUS NTAPI StatusChild(PVOID context, DXGK_CHILD_STATUS *child, BOOLEAN);
NTSTATUS NTAPI Descriptor(PVOID context, ULONG uid, DXGK_DEVICE_DESCRIPTOR *descriptor);
NTSTATUS APIENTRY Caps(HANDLE ctx, const DXGKARG_QUERYADAPTERINFO *q);
NTSTATUS APIENTRY Visibility(HANDLE ctx, const DXGKARG_SETVIDPNSOURCEVISIBILITY *v);
NTSTATUS APIENTRY Present(HANDLE ctx, const DXGKARG_PRESENT_DISPLAYONLY *p);
NTSTATUS APIENTRY Pointer(HANDLE ctx, const DXGKARG_SETPOINTERPOSITION *p);
NTSTATUS APIENTRY Shape(HANDLE ctx, const DXGKARG_SETPOINTERSHAPE *s);
NTSTATUS APIENTRY Recommend(HANDLE, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *);
NTSTATUS APIENTRY PathCaps(HANDLE ctx, DXGKARG_QUERYVIDPNHWCAPABILITY *p);
NTSTATUS SystemEnable(PVOID ctx, D3DDDI_VIDEO_PRESENT_TARGET_ID target,
    PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS, UINT *width, UINT *height, D3DDDIFORMAT *format);
VOID SystemWrite(PVOID ctx, PVOID source, UINT width, UINT height, UINT pitch, UINT x, UINT y);

/* Display and GPU escape DDI (adapter_escape.cxx). */
NTSTATUS APIENTRY Escape(HANDLE ctx, const DXGKARG_ESCAPE *e);

} // namespace sunxi_dod_adapter

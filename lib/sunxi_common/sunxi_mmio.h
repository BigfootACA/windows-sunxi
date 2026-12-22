/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
// Nonpaged, through DISPATCH_LEVEL. Caller owns the mapping and serializes RMW.
typedef struct { PUCHAR Base; SIZE_T Length; } SUNXI_MMIO;
NTSTATUS SunxiRead32(const SUNXI_MMIO *m, ULONG offset, ULONG *value);
NTSTATUS SunxiWrite32(const SUNXI_MMIO *m, ULONG offset, ULONG value);
NTSTATUS SunxiModify32(const SUNXI_MMIO *m, ULONG offset, ULONG mask, ULONG bits);
NTSTATUS SunxiPoll32(const SUNXI_MMIO *m, ULONG offset, ULONG mask, ULONG expected, ULONG timeoutUs);

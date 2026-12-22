/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
#pragma once
/* Private IRP_MJ_INTERNAL_DEVICE_CONTROL. The GPU holds a pin on this
 * allocation until synchronous completion. All addresses stay in kernel. */
#define IOCTL_SUNXI_VE_INPUT_GPU CTL_CODE(0x8023u, 0x820, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* A distinct request keeps an older VE driver from treating an IOVA as
 * physical memory. The context is an opaque identity, never dereferenced. */
#define IOCTL_SUNXI_VE_INPUT_GPU_IOVA CTL_CODE(0x8023u, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS)
typedef struct _SUNXI_VE_GPU_INPUT {
    PEPROCESS Owner;
    ULONGLONG Source;
    ULONGLONG MappingId;
    ULONG Width, Height, Stride, Bytes;
    ULONG Qp, Flags;
} SUNXI_VE_GPU_INPUT;
typedef struct _SUNXI_VE_GPU_IOVA_INPUT {
    SUNXI_VE_GPU_INPUT Frame;
    PVOID IommuContext;
} SUNXI_VE_GPU_IOVA_INPUT;
typedef struct _SUNXI_VE_GPU_RESULT {
    ULONG Bytes, Headers;
} SUNXI_VE_GPU_RESULT;

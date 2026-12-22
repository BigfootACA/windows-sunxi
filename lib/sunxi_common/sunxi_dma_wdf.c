/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_dma_wdf.h"

NTSTATUS SunxiWdfDmaAllocate(WDFDMAENABLER enabler, SIZE_T bytes, ULONG alignment,
    ULONG bits, SUNXI_WDF_DMA_ALLOCATION *owner)
{
    WDF_COMMON_BUFFER_CONFIG config;
    SUNXI_WDF_DMA_ALLOCATION result = {0};
    NTSTATUS status;
    if (!owner || !enabler || !bytes || bits == 0 || bits > 64 ||
        !alignment || (alignment & (alignment-1))) return STATUS_INVALID_PARAMETER;
    if (owner->Buffer) return STATUS_DEVICE_BUSY;
    WDF_COMMON_BUFFER_CONFIG_INIT(&config,alignment-1);
    status = WdfCommonBufferCreateWithConfig(enabler,bytes,&config,WDF_NO_OBJECT_ATTRIBUTES,&result.Buffer);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiDmaRingBind(&result.Ring,WdfCommonBufferGetAlignedVirtualAddress(result.Buffer),
        WdfCommonBufferGetAlignedLogicalAddress(result.Buffer),WdfCommonBufferGetLength(result.Buffer),
        bytes,alignment,bits);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(result.Buffer);
        return status;
    }
    *owner = result;
    return STATUS_SUCCESS;
}

VOID SunxiWdfDmaFree(SUNXI_WDF_DMA_ALLOCATION *owner)
{
    if (!owner || !owner->Buffer) return;
    WdfObjectDelete(owner->Buffer);
    RtlZeroMemory(owner,sizeof(*owner));
}

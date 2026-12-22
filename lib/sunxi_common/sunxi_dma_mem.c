/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_dma_mem.h"

static BOOLEAN ValidParameters(SIZE_T bytes, ULONG alignment, ULONG bits)
{
    return bytes != 0 && alignment != 0 && (alignment & (alignment - 1)) == 0 &&
        bits >= 1 && bits <= 64;
}

NTSTATUS SunxiDmaRingBind(SUNXI_DMA_RING *ring, PVOID cpu, PHYSICAL_ADDRESS logical,
    SIZE_T capacity, SIZE_T bytes, ULONG alignment, ULONG bits)
{
    ULONGLONG start = (ULONGLONG)logical.QuadPart;
    ULONGLONG last;
    if (!ring || !cpu || !ValidParameters(bytes,alignment,bits)) return STATUS_INVALID_PARAMETER;
    if (bytes > capacity) return STATUS_BUFFER_TOO_SMALL;
    if ((((ULONG_PTR)cpu | start) & (alignment-1)) != 0) return STATUS_DATATYPE_MISALIGNMENT_ERROR;
    last = MAXULONGLONG >> (64-bits);
    if (start > last || bytes-1 > last-start || bytes-1 > MAXULONG_PTR-(ULONG_PTR)cpu)
        return STATUS_INVALID_ADDRESS;
    ring->CpuAddress = cpu;
    ring->DeviceAddress = logical;
    ring->Length = bytes;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiDmaAllocate(PDMA_ADAPTER adapter, SIZE_T bytes, ULONG alignment,
    ULONG bits, SUNXI_DMA_ALLOCATION *owner)
{
    SUNXI_DMA_ALLOCATION result = {0};
    PHYSICAL_ADDRESS aligned;
    ULONG offset;
    NTSTATUS status;
    if (!owner || !adapter || !adapter->DmaOperations ||
        !adapter->DmaOperations->AllocateCommonBuffer || !adapter->DmaOperations->FreeCommonBuffer ||
        !ValidParameters(bytes,alignment,bits)) return STATUS_INVALID_PARAMETER;
    if (owner->Allocation) return STATUS_DEVICE_BUSY;
    if (bytes > MAXULONG-(alignment-1)) return STATUS_INTEGER_OVERFLOW;
    result.AllocationBytes = (ULONG)bytes+alignment-1;
    result.Adapter = adapter;
    result.Allocation = adapter->DmaOperations->AllocateCommonBuffer(adapter,result.AllocationBytes,
        &result.LogicalBase,FALSE);
    if (!result.Allocation) return STATUS_INSUFFICIENT_RESOURCES;
    offset = (ULONG)(0ull-(ULONGLONG)result.LogicalBase.QuadPart) & (alignment-1);
    if (offset > MAXULONGLONG-(ULONGLONG)result.LogicalBase.QuadPart ||
        offset > MAXULONG_PTR-(ULONG_PTR)result.Allocation) {
        status = STATUS_INTEGER_OVERFLOW;
    } else {
        aligned.QuadPart = (LONGLONG)((ULONGLONG)result.LogicalBase.QuadPart+offset);
        status = SunxiDmaRingBind(&result.Ring,(PUCHAR)result.Allocation+offset,aligned,
            result.AllocationBytes-offset,bytes,alignment,bits);
    }
    if (!NT_SUCCESS(status)) {
        SunxiDmaFree(&result);
        return status;
    }
    *owner = result;
    return STATUS_SUCCESS;
}

VOID SunxiDmaFree(SUNXI_DMA_ALLOCATION *owner)
{
    if (!owner || !owner->Allocation) return;
    owner->Adapter->DmaOperations->FreeCommonBuffer(owner->Adapter,owner->AllocationBytes,
        owner->LogicalBase,owner->Allocation,FALSE);
    RtlZeroMemory(owner,sizeof(*owner));
}

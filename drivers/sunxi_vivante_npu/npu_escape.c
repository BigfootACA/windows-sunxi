/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Escape dispatch, NBG graph/large-graph arena and cache management,
 * filter-bank / pointwise-bank execution, and escape fault repair. */
#include "npu_internal.h"

#ifdef _KERNEL_MODE
#include "npu_graph_cache.inl"
#include "npu_large_storage.inl"

// Graph executables are approved by SHA-256 in the device's protected
// driver key. Check exactly the immutable bytes passed to the decoder.
// Recheck on every request so revocation takes effect without restarting.
static NTSTATUS NpuAuthorizedDigest(NPU_ADAPTER *a, const UCHAR digest[32])
{
    HANDLE key;
    NTSTATUS st = IoOpenDeviceRegistryKey(a->Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_QUERY_VALUE, &key);
    if (!NT_SUCCESS(st)) return STATUS_ACCESS_DENIED;
    UNICODE_STRING value = RTL_CONSTANT_STRING(L"NbgSha256");
    ULONG storage[132], returned = 0;
    PKEY_VALUE_PARTIAL_INFORMATION entry = (PKEY_VALUE_PARTIAL_INFORMATION)storage;
    st = ZwQueryValueKey(key, &value, KeyValuePartialInformation, storage, sizeof(storage), &returned);
    ZwClose(key);
    if (!NT_SUCCESS(st) || entry->Type != REG_BINARY || entry->DataLength > 512 ||
        entry->DataLength % sizeof(a->GraphDigest)) return STATUS_ACCESS_DENIED;
    for (ULONG i = 0; i < entry->DataLength; i += sizeof(a->GraphDigest)) {
        if (RtlCompareMemory(entry->Data + i, digest, sizeof(a->GraphDigest)) == sizeof(a->GraphDigest))
            return STATUS_SUCCESS;
    }
    return STATUS_ACCESS_DENIED;
}

static NTSTATUS NpuAuthorizeGraph(NPU_ADAPTER *a, PUCHAR model, ULONG bytes, UCHAR digest[32])
{
    NTSTATUS st = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, model, bytes, digest, sizeof(a->GraphDigest));
    if (!NT_SUCCESS(st)) return st;
    return NpuAuthorizedDigest(a, digest);
}

static __inline VOID NpuGraphFlush(NPU_ADAPTER *a, ULONG offset, ULONG bytes)
{
    if (a->GraphCached && a->Graph && bytes) {
        KeInvalidateRangeAllCaches(a->Graph + offset, bytes);
    }
}

static NTSTATUS NpuEnsureGraphArena(NPU_ADAPTER *a)
{
    if (!a->BankCoeffCache) {
        a->BankCoeffCache = (VIP_BANK_COEFF_CACHE *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(VIP_BANK_COEFF_CACHE), NPU_POOL_TAG);
    }
    if (a->Graph) return STATUS_SUCCESS;
    PHYSICAL_ADDRESS bus = {0};
    PUCHAR memory = NULL;
    BOOLEAN cached = FALSE;
    // Prefer CPU-cached contiguous DMA memory when physical==bus (1:1) so staging
    // and output readbacks run at L1/L2 cached speed with explicit cache maintenance.
    if (a->Buffer && MmGetPhysicalAddress(a->Buffer).QuadPart == a->BusAddress.QuadPart) {
        PHYSICAL_ADDRESS low = {0}, high, boundary = {0};
        high.QuadPart = 0xFFFFFFFFLL;
        memory = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(
            VIP_NBG_GRAPH_BYTES, low, high, boundary, MmCached);
        if (memory) {
            bus = MmGetPhysicalAddress(memory);
            if (bus.QuadPart > 0 && !(bus.LowPart & (PAGE_SIZE - 1)) &&
                bus.QuadPart <= 0x100000000LL - VIP_NBG_GRAPH_BYTES) {
                cached = TRUE;
            } else {
                MmFreeContiguousMemorySpecifyCache(memory, VIP_NBG_GRAPH_BYTES, MmCached);
                memory = NULL;
                bus.QuadPart = 0;
            }
        }
    }
    if (!memory) {
        memory = a->Dma->DmaOperations->AllocateCommonBuffer(
            a->Dma, VIP_NBG_GRAPH_BYTES, &bus, FALSE);
        if (!memory) return STATUS_INSUFFICIENT_RESOURCES;
        if (bus.QuadPart <= 0 || (bus.LowPart & (PAGE_SIZE - 1)) ||
            bus.QuadPart > 0x100000000LL - VIP_NBG_GRAPH_BYTES) {
            a->Dma->DmaOperations->FreeCommonBuffer(a->Dma, VIP_NBG_GRAPH_BYTES, bus, memory, FALSE);
            return STATUS_CONFLICTING_ADDRESSES;
        }
    }
    RtlZeroMemory(memory, VIP_NBG_GRAPH_BYTES);
    a->GraphAddress = bus;
    a->Graph = memory;
    a->GraphCached = cached;
    NpuGraphFlush(a, 0, VIP_NBG_GRAPH_BYTES);
    // Install additional translations only with the command processor
    // stopped. Retain the common buffer until quiesced in StopDevice.
    return NpuRecover(a);
}

// Queue the complete validated graph. Finish replaces only the trailer
// in the reserved command page. NN and SP ordering comes from the graph.
static NTSTATUS NpuSubmitGraph(NPU_ADAPTER *a, const VIP_NBG_INFO *info,
                               SUNXI_NPU_ESCAPE_GRAPH *job, UCHAR poison)
{
    job->EventId = a->NextEventId;
    a->CommandAddress = VIP_NBG_GRAPH_VA;
    a->CommandBytes = Vip83FinishGraph(a->Graph, info->CommandBytes, job->EventId);
    NpuGraphFlush(a, 0, VIP_NBG_GRAPH_BYTES);
    NTSTATUS st = NpuSubmitPrepared(a, FALSE, NULL, poison, job->EventId, &job->IrqStatus);
    if (NT_SUCCESS(st)) NpuGraphFlush(a, VIP_NBG_OUTPUT, VIP_NBG_IO_MAX);
    if (!NT_SUCCESS(st)) {
        a->GraphInfo.CommandBytes = 0;
        TraceLoggingWrite(SunxiTrace, "NpuGraphFailed", TraceLoggingUInt32(info->Operations, "Operations"),
            TraceLoggingNTStatus(st, "Status"));
    }
    return st;
}

#include "npu_large_graph.inl"
#include "npu_graph.inl"
#include "npu_bank.inl"
#endif

// Legacy fixed-size requests also stage results in private memory. A
// timed-out or inconsistent second pass cannot expose the first pass
// through the output slots in the caller's original packet.
static NTSTATUS NpuFixedTiles(NPU_ADAPTER *a, SUNXI_NPU_ESCAPE_HEADER *hdr, UINT size)
{
    SUNXI_NPU_ESCAPE_BATCH *work = &a->Work.Tiles;
    if (!SunxiFixedCapture(hdr, size, work)) return STATUS_INVALID_PARAMETER;
    NTSTATUS st = NpuQConv(a, &work->First, work->Count == 1u ? NULL : work, size);
    if (!NT_SUCCESS(st)) return st;
    return SunxiFixedPublish(hdr, size, work) ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS NpuHandleEscape(NPU_ADAPTER *a, NPU_DEVICE_OBJ *device,
                                  SUNXI_NPU_ESCAPE_HEADER *hdr, UINT size)
{
#ifndef _KERNEL_MODE
    UNREFERENCED_PARAMETER(device);
#endif
    if (!a->Started || a->Removed) return STATUS_DEVICE_NOT_READY;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    switch (hdr->Op) {
#ifdef _KERNEL_MODE
    case SunxiNpuEscFilterBank:
        return NpuRunBank(a,(SUNXI_NPU_BANK *)hdr,size);
    case SunxiNpuEscFilterBankLarge:
        return NpuRunBankLarge(a,(SUNXI_NPU_BANK_LARGE *)hdr,size);
    case SunxiNpuEscPointwiseBank:
        return NpuRunPwBank(a,(SUNXI_NPU_PW_BANK *)hdr,size);
#endif
    case SunxiNpuEscQueryChip:
    case SunxiNpuEscQueryStats: {
        if (size != sizeof(SUNXI_NPU_ESCAPE_CHIP_INFO)) return STATUS_INVALID_PARAMETER;
        SUNXI_NPU_ESCAPE_CHIP_INFO *out = (SUNXI_NPU_ESCAPE_CHIP_INFO *)hdr;
        out->ChipId = a->ChipInfo.ChipId;
        out->ChipRev = a->ChipInfo.ChipRev;
        out->CustomerId = a->ChipInfo.CustomerId;
        out->ProductId = a->ChipInfo.ProductId;
        out->EcoId = a->ChipInfo.EcoId;
        out->ChipDate = a->ChipInfo.ChipDate;
        out->IsIdle = NpuAllIdle(a, &io);
        out->Capabilities = NpuCapabilities(a);
        out->JobsSubmitted = (uint64_t)InterlockedCompareExchange64(&a->JobsSubmitted, 0, 0);
        out->JobsCompleted = (uint64_t)InterlockedCompareExchange64(&a->JobsCompleted, 0, 0);
        out->FaultCount = (uint64_t)InterlockedCompareExchange64(&a->FaultCount, 0, 0);
        return STATUS_SUCCESS;
    }
    case SunxiNpuEscFaultDiag: {
        if (size != sizeof(SUNXI_NPU_ESCAPE_FAULT_DIAG)) return STATUS_INVALID_PARAMETER;
        SUNXI_NPU_ESCAPE_FAULT_DIAG *out = (SUNXI_NPU_ESCAPE_FAULT_DIAG *)hdr;
        SUNXI_NPU_FAULT_DIAG diag = {0};
        BOOLEAN captured = NpuReadSnapshot(a, &diag);
        if (!captured) SunxiNpuHwReadFaultDiag(&io, &diag);
        out->AxiStatus = diag.AxiStatus;
        out->MmuStatus = diag.MmuStatus;
        out->FeStatus = diag.FeStatus;
        out->LastIrqStatus = captured ? diag.IrqStatus : a->LastPingIrq;
        out->MmuExcepAddr = out->FeDmaAddress = 0;
        return STATUS_SUCCESS;
    }
#ifdef _KERNEL_MODE
    case SunxiNpuEscRunNbg:
    case SunxiNpuEscNbgTensors:
        return NpuRunGraph(a, NULL, (SUNXI_NPU_ESCAPE_GRAPH *)hdr, size);
    case SunxiNpuEscNbgReuse:
        if (!device || device->Adapter != a) return STATUS_INVALID_PARAMETER;
        return NpuRunGraph(a, &device->GraphGrant, (SUNXI_NPU_ESCAPE_GRAPH *)hdr, size);
#endif
    case SunxiNpuEscQConv3: {
        if (size != sizeof(SUNXI_NPU_ESCAPE_QCONV3)) return STATUS_INVALID_PARAMETER;
        SUNXI_NPU_ESCAPE_QCONV3 *legacy = (SUNXI_NPU_ESCAPE_QCONV3 *)hdr;
        if (SUNXI_QCONV_CHANNELS(&legacy->Conv) > SUNXI_QCONV_MAX_CHANNELS)
            return STATUS_INVALID_PARAMETER;
        // Serialized by HwLock. Translate the two fixed-size arrays
        // independently, since Input starts at different offsets.
        SUNXI_NPU_ESCAPE_WIDE *wide = &a->Work.Tiles.First;
        C_ASSERT(FIELD_OFFSET(SUNXI_QCONV_WIDE, Filter) == FIELD_OFFSET(SUNXI_QCONV3, Filter));
        RtlCopyMemory(&wide->Conv, &legacy->Conv, FIELD_OFFSET(SUNXI_QCONV3, Input));
        RtlCopyMemory(wide->Conv.Input, legacy->Conv.Input, sizeof(legacy->Conv.Input));
        NTSTATUS status = NpuQConv(a, wide, NULL, 0);
        legacy->BytesWritten = legacy->Sequence = 0;
        if (NT_SUCCESS(status)) {
            legacy->EventId = wide->EventId;
            legacy->IrqStatus = wide->IrqStatus;
            legacy->BytesWritten = wide->BytesWritten;
            legacy->Sequence = wide->Sequence;
            RtlCopyMemory(legacy->Output, wide->Output, wide->BytesWritten);
        }
        return status;
    }
    case SunxiNpuEscWide:
    case SunxiNpuEscTileBatch:
        return NpuFixedTiles(a, hdr, size);
    case SunxiNpuEscCompactTiles: {
        SUNXI_NPU_COMPACT *packet = (SUNXI_NPU_COMPACT *)hdr;
        SUNXI_NPU_ESCAPE_BATCH *work = &a->Work.Tiles;
        if (!SunxiCompactDecode(packet, size, work)) return STATUS_INVALID_PARAMETER;
        NTSTATUS status = NpuQConv(a, &work->First, work->Count == 1u ? NULL : work,
                                   SunxiBatchPacketBytes(work->Count));
        if (!NT_SUCCESS(status)) return status;
        return SunxiCompactComplete(packet, size, work) ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
    }
    case SunxiNpuEscPingFe: {
        if (!NpuReady(a)) return STATUS_DEVICE_NOT_READY;
        if (size != sizeof(SUNXI_NPU_ESCAPE_PING)) return STATUS_INVALID_PARAMETER;
        SUNXI_NPU_ESCAPE_PING *ping = (SUNXI_NPU_ESCAPE_PING *)hdr;
        ping->FeDmaAddress = 0;
        return NpuExecute(a, NULL, 0, &ping->EventId, &ping->IrqStatus);
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

#include "npu_health.inl"
#ifdef SUNXI_NPU_BOARD_VERIFY
#include "tests/board_verify.inl"
#endif

NTSTATUS APIENTRY NpuDdiEscape(HANDLE adapter, const DXGKARG_ESCAPE *p)
{
    NPU_ADAPTER *a = adapter;
    if (!a || !p || !p->pPrivateDriverData ||
        p->PrivateDriverDataSize < sizeof(SUNXI_NPU_ESCAPE_HEADER)) return STATUS_INVALID_PARAMETER;
    SUNXI_NPU_ESCAPE_HEADER *hdr = p->pPrivateDriverData;
    if (hdr->Magic != SUNXI_NPU_ESCAPE_MAGIC || hdr->Version != SUNXI_NPU_UAPI_VERSION ||
        hdr->PayloadBytes != p->PrivateDriverDataSize - sizeof(*hdr) || hdr->Reserved)
        return STATUS_INVALID_PARAMETER;
    if (hdr->Op == SunxiNpuEscMemory) {
        SUNXI_NPU_ESCAPE_MEMORY *reply = (SUNXI_NPU_ESCAPE_MEMORY *)hdr;
        if (p->PrivateDriverDataSize != sizeof(*reply) || reply->Info.Reserved)
            return STATUS_INVALID_PARAMETER;
        if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
        KeWaitForSingleObject(&a->HwLock,Executive,KernelMode,FALSE,NULL);
        reply->Info = a->Memory;
        KeReleaseMutex(&a->HwLock,FALSE);
        hdr->Status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }
    if (hdr->Op == SunxiNpuEscHealth) {
        NTSTATUS query = NpuHealthSnapshot(a,(SUNXI_NPU_ESCAPE_HEALTH *)hdr,p->PrivateDriverDataSize);
        hdr->Status = (uint32_t)query;
        return query;
    }
    if (hdr->Op == SunxiNpuEscClockStatus) {
        NTSTATUS query = NpuClockSnapshot(a,(SUNXI_NPU_ESCAPE_CLOCK *)hdr,p->PrivateDriverDataSize);
        hdr->Status = (uint32_t)query;
        return query;
    }
    if (!p->Flags.HardwareAccess) return STATUS_INVALID_PARAMETER;
    const BOOLEAN work = hdr->Op != SunxiNpuEscQueryChip && hdr->Op != SunxiNpuEscQueryStats &&
                         hdr->Op != SunxiNpuEscFaultDiag;
    const BOOLEAN active = work && a->Clock.Enabled && a->Clock.Registered;
    // Dxgkrnl can call the F-state DDI reentrantly. Take the power
    // reference outside both locks and pair it on all return paths.
    if (active) {
        if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
        a->Dxgk.DxgkCbSetPowerComponentActive(a->Dxgk.DeviceHandle,0);
    }
    KeWaitForSingleObject(&a->HwLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS st = work ? NpuClockHold(a,TRUE) : STATUS_SUCCESS;
    const LONG64 faults = a->FaultCount;
#ifdef SUNXI_NPU_BOARD_VERIFY
    a->TestCase = NT_SUCCESS(st) && work ? NpuBoardCase(a,hdr->Op) : 0;
#endif
    if (NT_SUCCESS(st)) st = NpuHandleEscape(a, p->hDevice, hdr, p->PrivateDriverDataSize);
#ifdef SUNXI_NPU_BOARD_VERIFY
    a->TestCase = 0;
#endif
    if (work && !NT_SUCCESS(st)) NpuRepairEscape(a,hdr->Op,st,a->FaultCount != faults);
    if (work) (void)NpuClockHold(a,FALSE);
    KeReleaseMutex(&a->HwLock, FALSE);
    if (active) a->Dxgk.DxgkCbSetPowerComponentIdle(a->Dxgk.DeviceHandle,0);
    hdr->Status = (uint32_t)st;
    return st;
}

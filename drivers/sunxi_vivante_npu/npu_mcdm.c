/* SPDX-License-Identifier: GPL-2.0-or-later */
/* MCDM/WDDM DDI handlers: adapter queries, devices, contexts, allocations,
 * VidMm GPUVA page tables, CPU paging, command scheduling, and TDR. */
#include "npu_internal.h"

/* ---------- MCDM QueryAdapterInfo / NodeMetadata ---------- */

static NTSTATUS NpuQueryAdapterInfo(
    _In_ HANDLE hAdapter,
    _In_ CONST DXGKARG_QUERYADAPTERINFO *pQuery)
{
    NPU_ADAPTER *a = (NPU_ADAPTER *)hAdapter;
    if (!a || !pQuery) return STATUS_INVALID_PARAMETER;

    switch (pQuery->Type) {
#if DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1
    case DXGKQAITYPE_64BITONLYCAPS:
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_64_BIT_ONLY_CAPS *)pQuery->pOutputData)->Value = 0;
        return STATUS_SUCCESS;
#endif
    case DXGKQAITYPE_WDDMDEVICECAPS: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGK_WDDMDEVICECAPS)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_WDDMDEVICECAPS *caps = (DXGK_WDDMDEVICECAPS *)pQuery->pOutputData;
        RtlZeroMemory(caps, sizeof(*caps));
        caps->WDDMVersion = NPU_WDDM_VERSION;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_DRIVERCAPS: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_DRIVERCAPS *caps = (DXGK_DRIVERCAPS *)pQuery->pOutputData;
        RtlZeroMemory(caps, sizeof(*caps));

        // System pages are CPU-copied via MDLs. Only the common buffer's
        // adapter-provided logical address has a 32-bit FE limit.
        caps->HighestAcceptableAddress = a->HighestSystemAddress;
        caps->MaxPointerWidth = 0u;
        caps->MaxPointerHeight = 0u;
        caps->InterruptMessageNumber = 0u;
        caps->WDDMVersion = NPU_WDDM_VERSION;

        caps->SchedulingCaps.MultiEngineAware = 1u;
        caps->SchedulingCaps.PreemptionAware = 1u;
        caps->SchedulingCaps.LowIrqlPreemptCommand = 1u;
        caps->MemoryManagementCaps.ParavirtualizationSupported = 1u;
        caps->MemoryManagementCaps.VirtualAddressingSupported = a->VidMmVa;
        caps->MemoryManagementCaps.GpuMmuSupported = a->VidMmVa;

        caps->GpuEngineTopology.NbAsymetricProcessingNodes = NPU_ENGINE_NODE_COUNT;

        caps->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_NONE;
        caps->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;

        caps->SupportPerEngineTDR = TRUE;
        caps->SupportRuntimePowerManagement = a->Clock.Enabled;
        caps->SupportSurpriseRemoval = TRUE;
        caps->MiscCaps.ComputeOnly = 1u;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_UMDRIVERPRIVATE: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(SUNXI_NPU_ADAPTER_PRIVATE_DATA)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        SUNXI_NPU_ADAPTER_PRIVATE_DATA *priv = (SUNXI_NPU_ADAPTER_PRIVATE_DATA *)pQuery->pOutputData;
        RtlZeroMemory(priv, sizeof(*priv));
        priv->Magic = SUNXI_NPU_UAPI_MAGIC;
        priv->Version = SUNXI_NPU_UAPI_VERSION;
        priv->ChipId = a->ChipInfo.ChipId;
        priv->ChipRev = a->ChipInfo.ChipRev;
        priv->CustomerId = a->ChipInfo.CustomerId;
        priv->ProductId = a->ChipInfo.ProductId;
        priv->EcoId = a->ChipInfo.EcoId;
        priv->ChipDate = a->ChipInfo.ChipDate;
        priv->Capabilities = NpuCapabilities(a);
        priv->VirtualAddressBits = a->VidMmVa ? 32 : 0;
        priv->NodeCount = NPU_ENGINE_NODE_COUNT;
        priv->SharedSysMemBytes = NPU_SEGMENT_BYTES;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_QUERYSEGMENT4: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_QUERYSEGMENTOUT4 *out = (DXGK_QUERYSEGMENTOUT4 *)pQuery->pOutputData;
        if (!a->Buffer) return STATUS_DEVICE_NOT_READY;
        out->PagingBufferSegmentId = NPU_APERTURE_ID;
        out->PagingBufferSize = NPU_PAGING_BUF_BYTES;
        out->PagingBufferPrivateDataSize = 1024u;
        if (!out->pSegmentDescriptor) {
            out->NbSegment = 2u;
            out->SegmentDescriptorStride = sizeof(DXGK_SEGMENTDESCRIPTOR4);
            return STATUS_SUCCESS;
        }
        if (out->NbSegment < 2u || out->SegmentDescriptorStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_SEGMENTDESCRIPTOR4 *seg = (DXGK_SEGMENTDESCRIPTOR4 *)out->pSegmentDescriptor;
        RtlZeroMemory(seg, sizeof(*seg));
        // Segment 1 backs page tables and private allocations only.
        seg->BaseAddress.QuadPart = a->BusAddress.QuadPart + VIP_ARENA_BYTES;
        seg->Size = NPU_SEGMENT_BYTES;
        if (a->VidMmVa) {
            seg->Flags.CpuVisible = 1;
            seg->CpuTranslatedAddress = a->CpuSegment;
        }
        seg->Flags.PopulatedFromSystemMemory = 1;
        seg->Flags.LocalBudgetGroup = 1;
        seg->CommitLimit = NPU_SEGMENT_BYTES;
        seg->SystemMemoryEndAddress = a->HighestSystemAddress.QuadPart;
        // VidMm allocates paging DMA buffers from an aperture. These are
        // CPU-only ordering packets, never passed to the VIP front end.
        seg = (DXGK_SEGMENTDESCRIPTOR4 *)(out->pSegmentDescriptor + out->SegmentDescriptorStride);
        RtlZeroMemory(seg, sizeof(*seg));
        seg->Flags.Aperture = 1;
        seg->Flags.CpuVisible = 1;
        seg->Flags.LocalBudgetGroup = 1;
        seg->Size = NPU_APERTURE_BYTES;
        seg->CommitLimit = NPU_APERTURE_BYTES;
        seg->SystemMemoryEndAddress = a->HighestSystemAddress.QuadPart;
        out->NbSegment = 2u;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_GPUMMUCAPS: {
        if (!a->VidMmVa) return STATUS_NOT_SUPPORTED;
        DXGK_GPUMMUCAPS *mmu = pQuery->pOutputData;
        if (!mmu || pQuery->OutputDataSize < sizeof(*mmu)) return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(mmu, sizeof(*mmu));
        mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
        mmu->PageTableUpdateRequireAddressSpaceIdle = 1;
        mmu->ReadOnlyMemorySupported = 1;
        mmu->VirtualAddressBitCount = 32;
        mmu->PageTableLevelCount = 2;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        if (!a->VidMmVa) return STATUS_NOT_SUPPORTED;
        const DXGK_QUERYPAGETABLELEVELDESCIN *in = pQuery->pInputData;
        DXGK_PAGE_TABLE_LEVEL_DESC *level = pQuery->pOutputData;
        if (!in || pQuery->InputDataSize < sizeof(*in) || in->LevelIndex > 1 ||
            in->PhysicalAdapterIndex) return STATUS_INVALID_PARAMETER;
        if (!level || pQuery->OutputDataSize < sizeof(*level)) return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(level, sizeof(*level));
        level->PageTableSegmentId = level->PagingProcessPageTableSegmentId = 1;
        level->PageTableIndexBitCount = in->LevelIndex ? 8 : 12;
        level->PageTableSizeInBytes = in->LevelIndex ? PAGE_SIZE : 16384;
        level->PageTableAlignmentInBytes = PAGE_SIZE;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(UINT))
            return STATUS_BUFFER_TOO_SMALL;
        *(UINT *)pQuery->pOutputData = a->Clock.Enabled ? 1u : 0u;
        return STATUS_SUCCESS;

    case DXGKQAITYPE_POWERCOMPONENTINFO:
        return NpuClockComponent(a, pQuery);

    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGKARG_HISTORYBUFFERPRECISION))
            return STATUS_BUFFER_TOO_SMALL;
        /* The history buffer format uses 64-bit timestamps even when empty. */
        ((DXGKARG_HISTORYBUFFERPRECISION *)pQuery->pOutputData)->PrecisionBits = 64;
        return STATUS_SUCCESS;

    case DXGKQAITYPE_NODEPERFDATA: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < RTL_SIZEOF_THROUGH_FIELD(DXGK_NODE_PERFDATA, VoltageMaxOC)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_NODE_PERFDATA *np = (DXGK_NODE_PERFDATA *)pQuery->pOutputData;
        RtlZeroMemory(np, pQuery->OutputDataSize);
        np->Frequency = a->Clock.CurrentHz ? a->Clock.CurrentHz : a->HandoffHz;
        np->MaxFrequency = a->HandoffHz;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < RTL_SIZEOF_THROUGH_FIELD(DXGK_ADAPTER_PERFDATA, Temperature)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_ADAPTER_PERFDATA *pd = (DXGK_ADAPTER_PERFDATA *)pQuery->pOutputData;
        RtlZeroMemory(pd, pQuery->OutputDataSize);
        const ULONG dk = NpuThermalReadDeciK(a);
        if (dk > 2732u) {
            pd->Temperature = dk - 2732u; /* tenths of deg C */
        }
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGK_ADAPTER_PERFDATACAPS)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_ADAPTER_PERFDATACAPS *pc = (DXGK_ADAPTER_PERFDATACAPS *)pQuery->pOutputData;
        RtlZeroMemory(pc, pQuery->OutputDataSize);
        pc->TemperatureWarning = 900u;  /* 90.0 C */
        pc->TemperatureMax     = 1100u; /* 110.0 C */
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        if (!pQuery->pOutputData || pQuery->OutputDataSize < sizeof(DXGK_PHYSICALADAPTERCAPS)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_PHYSICALADAPTERCAPS *pa = (DXGK_PHYSICALADAPTERCAPS *)pQuery->pOutputData;
        RtlZeroMemory(pa, sizeof(*pa));
        pa->Flags.GpuMmuSupported = a->VidMmVa;
        pa->NumExecutionNodes = NPU_ENGINE_NODE_COUNT;
        pa->PagingNodeIndex = 0u;
        pa->DxgkPhysicalAdapterHandle = a->Dxgk.DeviceHandle;
        return STATUS_SUCCESS;
    }

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

NTSTATUS APIENTRY NpuDdiQueryAdapterInfo(HANDLE adapter, CONST DXGKARG_QUERYADAPTERINFO *q)
{
    NTSTATUS st = NpuQueryAdapterInfo(adapter, q);
#ifdef _KERNEL_MODE
    if (q)
        TraceLoggingWrite(SunxiTrace, "NpuQuery", TraceLoggingUInt32(q->Type, "Type"),
            TraceLoggingUInt32(q->InputDataSize, "In"), TraceLoggingUInt32(q->OutputDataSize, "Out"),
            TraceLoggingNTStatus(st, "Status"));
#endif
    return st;
}

NTSTATUS APIENTRY NpuDdiGetNodeMetadata(
    _In_ CONST HANDLE hAdapter,
    _In_ UINT NodeOrdinal,
    _Out_ DXGKARG_GETNODEMETADATA *pNodeMetadata)
{
    if (!hAdapter || !pNodeMetadata || NodeOrdinal >= NPU_ENGINE_NODE_COUNT) return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(pNodeMetadata, sizeof(*pNodeMetadata));
    pNodeMetadata->GpuMmuSupported = ((NPU_ADAPTER *)hAdapter)->VidMmVa;
    pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_OTHER;
    const WCHAR name[] = L"NPU Compute";
    RtlCopyMemory(pNodeMetadata->FriendlyName, name, sizeof(name));
    return STATUS_SUCCESS;
}

/* ---------- Device / Context / Allocation DDIs ---------- */

NTSTATUS APIENTRY NpuDdiCreateDevice(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEDEVICE *pCreateDevice)
{
    NPU_ADAPTER *a = (NPU_ADAPTER *)hAdapter;
    if (!a || !pCreateDevice) return STATUS_INVALID_PARAMETER;

    NPU_DEVICE_OBJ *dev = (NPU_DEVICE_OBJ *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dev), NPU_POOL_TAG);
    if (!dev) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Process = pCreateDevice->hKmdProcess;
    dev->Adapter = a;
    dev->DxgkDevice = pCreateDevice->hDevice;
    dev->Flags = pCreateDevice->Flags.Value;
    pCreateDevice->hDevice = dev;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiDestroyDevice(_In_ CONST HANDLE hDevice)
{
    NPU_DEVICE_OBJ *dev = (NPU_DEVICE_OBJ *)hDevice;
    if (dev) ExFreePoolWithTag(dev, NPU_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiCreateContext(
    _In_ CONST HANDLE hDevice,
    _Inout_ DXGKARG_CREATECONTEXT *pCreateContext)
{
    NPU_DEVICE_OBJ *dev = (NPU_DEVICE_OBJ *)hDevice;
    if (!dev || !pCreateContext) return STATUS_INVALID_PARAMETER;
    if (pCreateContext->NodeOrdinal >= NPU_ENGINE_NODE_COUNT) return STATUS_INVALID_PARAMETER;

    NPU_CONTEXT_OBJ *ctx = (NPU_CONTEXT_OBJ *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), NPU_POOL_TAG);
    if (!ctx) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = dev;
    ctx->NodeOrdinal = pCreateContext->NodeOrdinal;
    ctx->EngineAffinity = pCreateContext->EngineAffinity;
    ctx->Flags = pCreateContext->Flags.Value;

    pCreateContext->hContext = ctx;
    pCreateContext->ContextInfo.DmaBufferSize = NPU_PAGING_BUF_BYTES;
    pCreateContext->ContextInfo.DmaBufferSegmentSet = 1u << (NPU_APERTURE_ID - 1);
    pCreateContext->ContextInfo.DmaBufferPrivateDataSize =
        pCreateContext->Flags.VirtualAddressing ? 0u : 1024u;
    pCreateContext->ContextInfo.AllocationListSize = 64u;
    pCreateContext->ContextInfo.PatchLocationListSize = 64u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiDestroyContext(_In_ CONST HANDLE hContext)
{
    NPU_CONTEXT_OBJ *ctx = (NPU_CONTEXT_OBJ *)hContext;
    if (ctx) ExFreePoolWithTag(ctx, NPU_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiGetStandardAllocationDriverData(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pData)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pData);
    // No display, GDI or standard shared surface allocations on this device.
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY NpuDdiCreateAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    if (!hAdapter || !pCreateAllocation || pCreateAllocation->NumAllocations == 0u || !pCreateAllocation->pAllocationInfo) {
        return STATUS_INVALID_PARAMETER;
    }

    // Validate the complete batch before publishing any allocation handles.
    for (UINT i = 0; i < pCreateAllocation->NumAllocations; ++i) {
        const DXGK_ALLOCATIONINFO *info = &pCreateAllocation->pAllocationInfo[i];
        const SUNXI_NPU_ALLOC_PRIVATE_DATA *priv = info->pPrivateDriverData;
        if (!priv || info->PrivateDriverDataSize != sizeof(*priv) ||
            priv->Magic != SUNXI_NPU_UAPI_MAGIC || priv->Version != SUNXI_NPU_UAPI_VERSION ||
            !priv->SizeBytes || priv->SizeBytes > NPU_SEGMENT_BYTES ||
            !priv->Alignment || (priv->Alignment & (priv->Alignment - 1u)) ||
            priv->Alignment > NPU_SEGMENT_BYTES || priv->Flags != SUNXI_NPU_ALLOC_FLAG_TENSOR) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    for (UINT i = 0; i < pCreateAllocation->NumAllocations; ++i) {
        DXGK_ALLOCATIONINFO *info = &pCreateAllocation->pAllocationInfo[i];
        const SUNXI_NPU_ALLOC_PRIVATE_DATA *priv = info->pPrivateDriverData;
        NPU_ALLOCATION *alloc = (NPU_ALLOCATION *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*alloc), NPU_POOL_TAG);
        if (!alloc) {
            for (UINT j = 0u; j < i; ++j) {
                if (pCreateAllocation->pAllocationInfo[j].hAllocation) {
                    ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[j].hAllocation, NPU_POOL_TAG);
                    pCreateAllocation->pAllocationInfo[j].hAllocation = NULL;
                }
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(alloc, sizeof(*alloc));
        alloc->Magic = NPU_ALLOC_MAGIC;
        alloc->SizeBytes = ROUND_TO_PAGES((SIZE_T)priv->SizeBytes);
        alloc->Alignment = max(priv->Alignment, PAGE_SIZE);

        info->hAllocation = alloc;
        info->Alignment = alloc->Alignment;
        info->Size = alloc->SizeBytes;
        info->PitchAlignedSize = 0u;
        // VidMm requires an aperture for CPU-visible allocations. Prefer
        // local storage for execution and keep system PTEs non-executable.
        info->SupportedReadSegmentSet = 1u | (1u << (NPU_APERTURE_ID - 1u));
        info->SupportedWriteSegmentSet = info->SupportedReadSegmentSet;
        info->EvictionSegmentSet = 0u;
        info->PreferredSegment.Value = 0u;
        info->PreferredSegment.SegmentId0 = 1u;
        info->PreferredSegment.Direction0 = 0u;
        info->Flags.Value = 0u;
        info->Flags.CpuVisible = ((NPU_ADAPTER *)hAdapter)->VidMmVa;
        info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    }

    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiDestroyAllocation(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_DESTROYALLOCATION *pDestroy)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pDestroy || (pDestroy->NumAllocations && !pDestroy->pAllocationList))
        return STATUS_INVALID_PARAMETER;
    // Finish consuming the entire DXGK list before retiring any handle.
    // Marking the batch also prevents freeing duplicate handles twice.
    NPU_ALLOCATION *pending = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    for (UINT i = 0; i < pDestroy->NumAllocations; ++i) {
        NPU_ALLOCATION *allocation = pDestroy->pAllocationList[i];
        if (!allocation) continue;
        if (allocation->Magic != NPU_ALLOC_MAGIC) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        allocation->Magic = 0;
        allocation->NextRelease = pending;
        pending = allocation;
    }
    while (pending) {
        NPU_ALLOCATION *allocation = pending;
        pending = allocation->NextRelease;
        if (NT_SUCCESS(status)) ExFreePoolWithTag(allocation, NPU_POOL_TAG);
        else {
            allocation->NextRelease = NULL;
            allocation->Magic = NPU_ALLOC_MAGIC;
        }
    }
    return status;
}

NTSTATUS APIENTRY NpuDdiDescribeAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_DESCRIBEALLOCATION *pDesc)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pDesc || !pDesc->hAllocation) return STATUS_INVALID_PARAMETER;
    NPU_ALLOCATION *alloc = (NPU_ALLOCATION *)pDesc->hAllocation;
    pDesc->Width = (UINT)alloc->SizeBytes;
    pDesc->Height = 1u;
    pDesc->Format = D3DDDIFMT_UNKNOWN;
    pDesc->MultisampleMethod.NumSamples = 1u;
    pDesc->MultisampleMethod.NumQualityLevels = 0u;
    pDesc->RefreshRate.Numerator = 0u;
    pDesc->RefreshRate.Denominator = 0u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiOpenAllocation(
    _In_ CONST HANDLE hDevice,
    _In_ CONST DXGKARG_OPENALLOCATION *pOpen)
{
    UNREFERENCED_PARAMETER(hDevice);
    if (!pOpen) return STATUS_INVALID_PARAMETER;
    for (UINT i = 0u; i < pOpen->NumAllocations; ++i) {
        pOpen->pOpenAllocation[i].hDeviceSpecificAllocation =
            (HANDLE)(ULONG_PTR)pOpen->pOpenAllocation[i].hAllocation;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiCloseAllocation(
    _In_ CONST HANDLE hDevice,
    _In_ CONST DXGKARG_CLOSEALLOCATION *pClose)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pClose);
    return STATUS_SUCCESS;
}

// The scheduler supplies a per-context root. Translate a VidMm allocation
// into the driver's private NN transaction only while it is resident. Never
// install a client root into the FE address space containing privileged state.
NTSTATUS APIENTRY NpuDdiCreateProcess(HANDLE adapter, DXGKARG_CREATEPROCESS *args)
{
    NPU_ADAPTER *a = adapter;
    if (!a || !args || !a->VidMmVa) return STATUS_NOT_SUPPORTED;
    NPU_PROCESS *process = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*process), NPU_POOL_TAG);
    if (!process) return STATUS_INSUFFICIENT_RESOURCES;
    process->Adapter = a;
    process->Owner = args->hDxgkProcess;
    args->hKmdProcess = process;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiDestroyProcess(HANDLE adapter, HANDLE process)
{
    NPU_PROCESS *p = process;
    if (!p || p->Adapter != adapter) return STATUS_INVALID_PARAMETER;
    ExFreePoolWithTag(p, NPU_POOL_TAG);
    return STATUS_SUCCESS;
}

SIZE_T APIENTRY NpuDdiGetRootPageTableSize(HANDLE adapter, DXGKARG_GETROOTPAGETABLESIZE *args)
{
    if (!adapter || !args || args->PhysicalAdapterIndex || args->NumberOfPte > 256u) return 0;
    args->NumberOfPte = 256;
    return PAGE_SIZE;
}

void APIENTRY NpuDdiSetRootPageTable(HANDLE adapter, const DXGKARG_SETROOTPAGETABLE *args)
{
    if (!args || !args->hContext) return;
    NPU_CONTEXT_OBJ *ctx = args->hContext;
    ctx->RootEntries = 0;
    if (!ctx->Device || ctx->Device->Adapter != adapter || !ctx->Device->Process ||
        ctx->Device->Process->Adapter != adapter || args->Address.SegmentId != 1 ||
        args->Address.SegmentOffset > NPU_SEGMENT_BYTES - PAGE_SIZE ||
        (args->Address.SegmentOffset & (PAGE_SIZE - 1)) || args->NumEntries > 256) return;
    ctx->RootOffset = (ULONG)args->Address.SegmentOffset;
    ctx->RootEntries = args->NumEntries;
}

static NTSTATUS NpuUpdateTable(NPU_ADAPTER *a, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u)
{
    if (!a->VidMmVa || u->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        u->PageTableLevel > 1 || u->Flags.Use64KBPages) return STATUS_NOT_SUPPORTED;
    const UINT count = u->PageTableLevel ? 256 : 4096;
    if (!u->PageTableAddress.CpuVirtual || !u->pPageTableEntries ||
        u->StartIndex > count || u->NumPageTableEntries > count - u->StartIndex)
        return STATUS_INVALID_PARAMETER;
    const UINT32 base = a->BusAddress.LowPart + VIP_ARENA_BYTES;
    const UINT limit = (NPU_SEGMENT_BYTES - (u->PageTableLevel ? 16384u : PAGE_SIZE)) / PAGE_SIZE;
    // Validate the entire update before touching the live table.
    for (UINT i = 0; i < u->NumPageTableEntries; ++i) {
        const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0 : i);
        if (!src->Valid) continue;
        if (src->Zero || src->LargePage || src->PhysicalAdapterIndex) return STATUS_NOT_SUPPORTED;
        if (!u->PageTableLevel && src->Segment == 0) {
            // VidMm maps system pages for its own paging process. The CPU
            // shadow format reserves four flag bits and preserves the PFN.
            if (src->PageAddress > (MAXULONG >> 4)) return STATUS_NOT_SUPPORTED;
        } else if (src->Segment != 1 || src->PageAddress > limit) {
            return STATUS_NOT_SUPPORTED;
        }
    }
    UINT32 *dst = (UINT32 *)u->PageTableAddress.CpuVirtual + u->StartIndex;
    for (UINT i = 0; i < u->NumPageTableEntries; ++i) {
        const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0 : i);
        if (!src->Valid) {
            dst[i] = 2;
            continue;
        }
        if (src->Segment == 0) {
            // An aperture PTE must never alias a segment-1 command or tensor.
            dst[i] = ((UINT32)src->PageAddress << 4) | NPU_PTE_SYSTEM |
                     (src->ReadOnly ? 1u : 5u);
            continue;
        }
        UINT32 flags = u->PageTableLevel ? 1u : (src->ReadOnly ? 3u : 7u);
        dst[i] = (base + ((UINT32)src->PageAddress << PAGE_SHIFT)) | flags;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static PUCHAR NpuVaPage(NPU_CONTEXT_OBJ *ctx, UINT64 address, SIZE_T bytes, BOOLEAN write)
{
    if (!ctx || !ctx->Device || !ctx->Device->Process || !bytes ||
        address >> 32 || bytes > PAGE_SIZE - (address & (PAGE_SIZE - 1)) ||
        (address >> 24) >= ctx->RootEntries) return NULL;
    NPU_ADAPTER *a = ctx->Device->Adapter;
    if (!a || !a->VidMmVa || !a->Buffer || ctx->Device->Process->Adapter != a) return NULL;
    PUCHAR segment = (PUCHAR)a->Buffer + VIP_ARENA_BYTES;
    UINT32 base = a->BusAddress.LowPart + VIP_ARENA_BYTES;
    const UINT32 *root = (const UINT32 *)(segment + ctx->RootOffset);
    UINT32 parent = root[address >> 24];
    UINT32 table = (parent & 0xfffff000u) - base;
    if ((parent & 0xfffu) != 1 || table > NPU_SEGMENT_BYTES - 16384u) return NULL;
    const UINT32 *leaf = (const UINT32 *)(segment + table);
    UINT32 pte = leaf[(address >> PAGE_SHIFT) & 4095u];
    UINT32 offset = (pte & 0xfffff000u) - base;
    if ((pte & NPU_PTE_SYSTEM) || (pte & 3u) != 3u || (write && !(pte & 4u)) ||
        offset > NPU_SEGMENT_BYTES - PAGE_SIZE)
        return NULL;
    return segment + offset + (address & (PAGE_SIZE - 1));
}

#include "sunxi_npu_gpuva_io.inl"

// Dxgkrnl supplies segment addresses including BaseAddress, and MDL offsets
// in pages. TransferOffset applies only to the segment side of a transfer.
static PUCHAR NpuSegmentRange(NPU_ADAPTER *a, LARGE_INTEGER address, UINT transferOffset,
    SIZE_T bytes)
{
    uint64_t offset;
    if (!a->Buffer || !SunxiNpuSegmentOffset((uint64_t)a->BusAddress.QuadPart + VIP_ARENA_BYTES,
        NPU_SEGMENT_BYTES, (uint64_t)address.QuadPart, transferOffset, bytes, &offset)) return NULL;
    return (PUCHAR)a->Buffer + VIP_ARENA_BYTES + offset;
}

static PUCHAR NpuMappedPages(PMDL mdl, ULONG pageOffset, SIZE_T bytes)
{
    if (!mdl || MmGetMdlByteOffset(mdl) != 0) return NULL;
    SIZE_T offset = (SIZE_T)pageOffset * PAGE_SIZE;
    SIZE_T available = MmGetMdlByteCount(mdl);
    if (offset > available || bytes > available - offset) return NULL;
    ULONG priority = NormalPagePriority | MdlMappingNoExecute;
    PUCHAR mapping = MmGetSystemAddressForMdlSafe(mdl, priority);
    return mapping ? mapping + offset : NULL;
}

// VidMm clears new segment allocations through the paging process GPUVA.
// Validate the full range before the first store. The CPU page table update
// contract keeps this context's translations stable during the paging call.
static NTSTATUS NpuFillVirtual(NPU_ADAPTER *a, NPU_CONTEXT_OBJ *ctx,
                               const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *fill)
{
    const UINT64 va = fill->DestinationVirtualAddress;
    const UINT64 size = fill->FillSizeInBytes;
    if (!ctx || !ctx->Device || ctx->Device->Adapter != a || !size ||
        size > NPU_SEGMENT_BYTES || va > 0x100000000ULL - size ||
        ((va | size) & 3u)) return STATUS_INVALID_PARAMETER;

    for (unsigned pass = 0; pass < 2; ++pass) {
        for (UINT64 addr = va; addr < va + size; ) {
            const SIZE_T chunk = (SIZE_T)min(va + size - addr, PAGE_SIZE - (addr & (PAGE_SIZE - 1)));
            PULONG dst = (PULONG)NpuVaPage(ctx, addr, chunk, TRUE);
            if (!dst) return STATUS_INVALID_PARAMETER;
            if (pass) {
                for (SIZE_T i = 0; i < chunk / sizeof(*dst); ++i) dst[i] = fill->FillPattern;
            }
            addr += chunk;
        }
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiBuildPagingBuffer(HANDLE adapter, DXGKARG_BUILDPAGINGBUFFER *p)
{
    NPU_ADAPTER *a = adapter;
    if (!p || !NpuReady(a)) return STATUS_DEVICE_NOT_READY;
    switch (p->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        // There is no hardware GART to modify. VidMm owns the mapping.
        if (p->MapApertureSegment.SegmentId != NPU_APERTURE_ID ||
            p->MapApertureSegment.OffsetInPages >= NPU_APERTURE_BYTES / PAGE_SIZE ||
            p->MapApertureSegment.NumberOfPages >
                NPU_APERTURE_BYTES / PAGE_SIZE - p->MapApertureSegment.OffsetInPages)
            return STATUS_INVALID_PARAMETER;
        return STATUS_SUCCESS;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
        return NpuUpdateTable(a, &p->UpdatePageTable);
    case DXGK_OPERATION_FLUSH_TLB:
        if (!a->VidMmVa) return STATUS_NOT_SUPPORTED;
        // CPU walks uncached client PTEs. The independent FE root is flushed
        // at the head of every NN command before it can read any tensor.
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    case DXGK_OPERATION_TRANSFER: {
        SIZE_T bytes = p->Transfer.TransferSize;
        ULONG src = p->Transfer.Source.SegmentId;
        ULONG dst = p->Transfer.Destination.SegmentId;
        if (p->Transfer.Flags.Swizzle || p->Transfer.Flags.Unswizzle ||
            src > 1 || dst > 1 || (!src && !dst)) return STATUS_NOT_SUPPORTED;
        if (!bytes || bytes > NPU_SEGMENT_BYTES) return STATUS_INVALID_PARAMETER;
        PUCHAR from = src ? NpuSegmentRange(a, p->Transfer.Source.SegmentAddress, p->Transfer.TransferOffset, bytes)
            : NpuMappedPages(p->Transfer.Source.pMdl, p->Transfer.MdlOffset, bytes);
        PUCHAR to = dst ? NpuSegmentRange(a, p->Transfer.Destination.SegmentAddress, p->Transfer.TransferOffset, bytes)
            : NpuMappedPages(p->Transfer.Destination.pMdl, p->Transfer.MdlOffset, bytes);
        if (!from || !to) return STATUS_INVALID_PARAMETER;
        RtlMoveMemory(to, from, bytes);
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }
    case DXGK_OPERATION_VIRTUAL_FILL:
        return NpuFillVirtual(a, p->hSystemContext, &p->FillVirtual);
    case DXGK_OPERATION_FILL: {
        if (p->Fill.Destination.SegmentId != 1 || (p->Fill.FillSize & 3) ||
            (p->Fill.Destination.SegmentAddress.LowPart & 3)) return STATUS_INVALID_PARAMETER;
        PUCHAR dst = NpuSegmentRange(a, p->Fill.Destination.SegmentAddress, 0, p->Fill.FillSize);
        if (!dst) return STATUS_INVALID_PARAMETER;
        PULONG words = (PULONG)dst;
        for (SIZE_T i = 0; i < p->Fill.FillSize / sizeof(*words); ++i)
            words[i] = p->Fill.FillPattern;
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }
    case DXGK_OPERATION_DISCARD_CONTENT:
        // No private dirty state is cached for linear allocations.
        return p->DiscardContent.SegmentId == 1 ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

// Only empty ordering packets can reach the prototype scheduler. All useful
// paging work is synchronous. Real DMA buffers require an execution backend.
NTSTATUS APIENTRY NpuDdiRender(HANDLE context, DXGKARG_RENDER *render)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(render);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY NpuDdiPatch(HANDLE adapter, const DXGKARG_PATCH *p)
{
    if (!NpuReady(adapter) || !p) return STATUS_DEVICE_NOT_READY;
    if (p->DmaBufferSubmissionStartOffset != p->DmaBufferSubmissionEndOffset ||
        p->DmaBufferPrivateDataSubmissionStartOffset != p->DmaBufferPrivateDataSubmissionEndOffset)
        return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

typedef struct _NPU_NOTICE {
    NPU_ADAPTER *Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    BOOLEAN RetirePacket;
} NPU_NOTICE;

// These state transitions run under the same interrupt synchronization
// as the completion and preemption callbacks.
static BOOLEAN NpuBeginPacket(PVOID context)
{
    NPU_NOTICE *n = context;
    NPU_ADAPTER *a = n->Adapter;
    if (!NpuReady(a) || a->PacketActive) return FALSE;
    a->LastSubmittedFence = n->Data.DmaCompleted.SubmissionFenceId;
    a->PacketActive = TRUE;
    n->RetirePacket = TRUE;
    return TRUE;
}

static BOOLEAN NpuNotifyScheduler(PVOID context)
{
    NPU_NOTICE *notice = context;
    NPU_ADAPTER *a = notice->Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA *data = &notice->Data;
    if (data->InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED) {
        if (a->PacketActive) {
            if (a->PreemptPending) return FALSE;
            a->PreemptPending = TRUE;
            a->DeferredPreemption = data->DmaPreempted.PreemptionFenceId;
            return TRUE;
        }
        data->DmaPreempted.LastCompletedFenceId = a->LastCompletedFence;
    } else if (data->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED) {
        a->LastCompletedFence = data->DmaCompleted.SubmissionFenceId;
    }
    a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, data);
    if (notice->RetirePacket) {
        a->PacketActive = FALSE;
        if (a->PreemptPending) {
            DXGKARGCB_NOTIFY_INTERRUPT_DATA preempt = {0};
            preempt.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
            preempt.DmaPreempted.LastCompletedFenceId = a->LastCompletedFence;
            preempt.DmaPreempted.PreemptionFenceId = a->DeferredPreemption;
            a->PreemptPending = FALSE;
            a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &preempt);
        }
    }
    a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    return TRUE;
}

NTSTATUS APIENTRY NpuDdiSubmitCommand(HANDLE adapter, const DXGKARG_SUBMITCOMMAND *p)
{
    NPU_ADAPTER *a = adapter;
    NPU_NOTICE notice = {0};
    notice.Adapter = a;
    a->LastSubmittedFence = p->SubmissionFenceId;
    if (NpuReady(a) && !p->NodeOrdinal && !p->EngineOrdinal &&
        p->DmaBufferSubmissionStartOffset == p->DmaBufferSubmissionEndOffset &&
        p->DmaBufferPrivateDataSubmissionStartOffset == p->DmaBufferPrivateDataSubmissionEndOffset) {
        notice.Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        notice.Data.DmaCompleted.SubmissionFenceId = p->SubmissionFenceId;
    } else {
        notice.Data.InterruptType = DXGK_INTERRUPT_DMA_FAULTED;
        notice.Data.DmaFaulted.FaultedFenceId = p->SubmissionFenceId;
        notice.Data.DmaFaulted.Status = NpuReady(a) ? STATUS_NOT_SUPPORTED : STATUS_DEVICE_NOT_READY;
        notice.Data.DmaFaulted.NodeOrdinal = p->NodeOrdinal;
        notice.Data.DmaFaulted.EngineOrdinal = p->EngineOrdinal;
        InterlockedIncrement64(&a->FaultCount);
    }
    // The physical SubmitCommand DDI must return success. Report errors via
    // DMA_FAULTED, or leave the fence outstanding for TDR if synchronization fails.
    if (!NT_SUCCESS(NpuSynchronize(a, NpuNotifyScheduler, &notice)))
        InterlockedExchange(&a->Faulted, 1);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiSubmitCommandVirtual(HANDLE adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *p)
{
    NPU_ADAPTER *a = adapter;
    if (!p || !NpuReady(a) || !a->VidMmVa || p->NodeOrdinal || p->EngineOrdinal)
        return STATUS_INVALID_PARAMETER;
    NPU_NOTICE notice = {0};
    notice.Adapter = a;
    NTSTATUS st = STATUS_SUCCESS;
    if (p->DmaBufferSize || p->DmaBufferPrivateDataSize) {
        NPU_CONTEXT_OBJ *ctx = p->hContext;
        if (p->Flags.Paging || !ctx || !ctx->Device || ctx->Device->Adapter != a ||
            p->DmaBufferSize != sizeof(SUNXI_NPU_CMD_PACKET) || p->DmaBufferPrivateDataSize)
            return STATUS_INVALID_PARAMETER;
        KeWaitForSingleObject(&a->HwLock, Executive, KernelMode, FALSE, NULL);
        SUNXI_NPU_CMD_PACKET cmd;
        NPU_VA_OUTPUT *output = &a->Work.Va.Dest;
        SUNXI_NPU_ESCAPE_WIDE *job = &a->Work.Va.Job;
        if (!NpuVaRead(ctx, p->DmaBufferVirtualAddress, sizeof(cmd), &cmd)) {
            KeReleaseMutex(&a->HwLock, FALSE);
            return STATUS_INVALID_PARAMETER;
        }
        const BOOLEAN transfer = cmd.Op == SunxiNpuCmdCopyBuffer || cmd.Op == SunxiNpuCmdFillBuffer;
        if (cmd.Op == SunxiNpuCmdFillBuffer) {
            st = a->V83 ? NpuCaptureVaFill(ctx, &cmd, &a->Work.Copy) : STATUS_NOT_SUPPORTED;
        } else if (cmd.Op == SunxiNpuCmdCopyBuffer) {
            st = a->V83 ? NpuCaptureVaCopy(ctx, &cmd, &a->Work.Copy) : STATUS_NOT_SUPPORTED;
        } else {
            RtlZeroMemory(job, sizeof(*job));
            st = NpuPrepareVaJob(ctx, &cmd, job, output);
        }
        if (!NT_SUCCESS(st)) {
            KeReleaseMutex(&a->HwLock, FALSE);
            return STATUS_INVALID_PARAMETER;
        }
        notice.Data.DmaCompleted.SubmissionFenceId = p->SubmissionFenceId;
        st = NpuClockHold(a,TRUE);
        if (NT_SUCCESS(st)) st = NpuSynchronize(a, NpuBeginPacket, &notice);
        if (!NT_SUCCESS(st)) {
            (void)NpuClockHold(a,FALSE);
            KeReleaseMutex(&a->HwLock, FALSE);
            return st;
        }
        if (transfer) {
            NpuWriteSpan(&a->Work.Copy.Dest, a->Work.Copy.Data);
        } else {
            st = NpuQConv(a, job, NULL, 0);
            if (NT_SUCCESS(st)) st = NpuPublishVaJob(output, job);
        }
        KeMemoryBarrier();
    } else {
        a->LastSubmittedFence = p->SubmissionFenceId;
    }
    if (NT_SUCCESS(st)) {
        notice.Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        notice.Data.DmaCompleted.SubmissionFenceId = p->SubmissionFenceId;
    } else {
        notice.Data.InterruptType = DXGK_INTERRUPT_DMA_FAULTED;
        notice.Data.DmaFaulted.FaultedFenceId = p->SubmissionFenceId;
        notice.Data.DmaFaulted.Status = st;
    }
    if (!NT_SUCCESS(NpuSynchronize(a, NpuNotifyScheduler, &notice)))
        InterlockedExchange(&a->Faulted, 1);
    if (notice.RetirePacket) {
        (void)NpuClockHold(a,FALSE);
        KeReleaseMutex(&a->HwLock, FALSE);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiPreemptCommand(HANDLE adapter, const DXGKARG_PREEMPTCOMMAND *p)
{
    NPU_ADAPTER *a = adapter;
    if (!p || p->NodeOrdinal || p->EngineOrdinal) return STATUS_INVALID_PARAMETER;
    if (!NpuReady(a)) return STATUS_DEVICE_NOT_READY;
    NPU_NOTICE notice = {0};
    notice.Adapter = a;
    notice.Data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    notice.Data.DmaPreempted.PreemptionFenceId = p->PreemptionFenceId;
    return NpuSynchronize(a, NpuNotifyScheduler, &notice);
}

NTSTATUS APIENTRY NpuDdiQueryDependentEngineGroup(HANDLE adapter,
    DXGKARG_QUERYDEPENDENTENGINEGROUP *p)
{
    if (!adapter || !p || p->NodeOrdinal) return STATUS_INVALID_PARAMETER;
    p->DependentNodeOrdinalMask = 1;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiQueryEngineStatus(HANDLE adapter, DXGKARG_QUERYENGINESTATUS *p)
{
    NPU_ADAPTER *a = adapter;
    if (!a || !p || p->NodeOrdinal || p->EngineOrdinal) return STATUS_INVALID_PARAMETER;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    p->EngineStatus.Value = 0;
    if (NpuReady(a) && NpuAllIdle(a, &io)) p->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiResetFromTimeout(HANDLE adapter)
{
    NPU_ADAPTER *a = adapter;
    if (!a || !a->Started || a->Removed) return STATUS_DEVICE_NOT_READY;
    InterlockedIncrement(&a->TdrActive);
    InterlockedIncrement64(&a->FaultCount);
    InterlockedExchange(&a->Faulted, 1);
    KeSetEvent(&a->IrqEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(&a->HwLock, Executive, KernelMode, FALSE, NULL);
    a->PacketActive = a->PreemptPending = FALSE;
    (void)NpuClockHold(a,TRUE);
    NTSTATUS st = a->Started ? NpuRecover(a) : STATUS_DEVICE_NOT_READY;
    InterlockedDecrement(&a->TdrActive);
    (void)NpuClockHold(a,FALSE);
    KeReleaseMutex(&a->HwLock, FALSE);
    return st;
}

NTSTATUS APIENTRY NpuDdiRestartFromTimeout(HANDLE adapter)
{
    return NpuReady(adapter) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

NTSTATUS APIENTRY NpuDdiResetEngine(HANDLE adapter, DXGKARG_RESETENGINE *p)
{
    NPU_ADAPTER *a = adapter;
    if (!p || p->NodeOrdinal || p->EngineOrdinal) return STATUS_INVALID_PARAMETER;
    NTSTATUS st = NpuDdiResetFromTimeout(a);
    if (NT_SUCCESS(st)) p->LastAbortedFenceId = a->LastSubmittedFence;
    return st;
}

NTSTATUS APIENTRY NpuDdiCollectDbgInfo(HANDLE adapter, const DXGKARG_COLLECTDBGINFO *p)
{
    NPU_ADAPTER *a = adapter;
    if (!a || !a->Started || a->Removed) return STATUS_DEVICE_NOT_READY;
    if (!p || !p->pBuffer || p->BufferSize < sizeof(SUNXI_NPU_FAULT_DIAG))
        return STATUS_BUFFER_TOO_SMALL;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    SUNXI_NPU_FAULT_DIAG diag = {0};
    if (!NpuReadSnapshot(a, &diag)) SunxiNpuHwReadFaultDiag(&io, &diag);
    RtlCopyMemory(p->pBuffer, &diag, sizeof(diag));
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiQueryChildRelations(PVOID context,
    PDXGK_CHILD_DESCRIPTOR children, ULONG size)
{
    UNREFERENCED_PARAMETER(context);
    if (size && !children) return STATUS_INVALID_PARAMETER;
    if (size) RtlZeroMemory(children, size);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiQueryChildStatus(PVOID context,
    PDXGK_CHILD_STATUS status, BOOLEAN nonDestructive)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(status);
    UNREFERENCED_PARAMETER(nonDestructive);
    return STATUS_INVALID_PARAMETER; // No child UID exists.
}

NTSTATUS APIENTRY NpuDdiQueryDeviceDescriptor(PVOID context, ULONG uid,
    PDXGK_DEVICE_DESCRIPTOR descriptor)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(uid);
    UNREFERENCED_PARAMETER(descriptor);
    return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
}

NTSTATUS APIENTRY NpuDdiFormatHistoryBuffer(HANDLE context, DXGKARG_FORMATHISTORYBUFFER *p)
{
    UNREFERENCED_PARAMETER(context);
    if (!p) return STATUS_INVALID_PARAMETER;
    p->NumTimestamps = 0;
    p->FormattedBufferSize = 0;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDdiCalibrateGpuClock(HANDLE adapter, UINT32 node, UINT32 engine,
    DXGK_GPUCLOCKDATA *clock)
{
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(node);
    UNREFERENCED_PARAMETER(engine);
    UNREFERENCED_PARAMETER(clock);
    // The CPU counter is not a measurement of the NPU clock.
    return STATUS_NOT_SUPPORTED;
}

VOID APIENTRY NpuDdiSetStablePowerState(HANDLE adapter, const DXGKARG_SETSTABLEPOWERSTATE *p)
{
    NPU_ADAPTER *a = adapter;
    if (a && p && a->Clock.Enabled) NpuClockStable(a,p->Enabled != FALSE);
}

NTSTATUS APIENTRY NpuDdiSetVirtualMachineData(HANDLE adapter,
    const DXGKARG_SETVIRTUALMACHINEDATA *p)
{
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;
}

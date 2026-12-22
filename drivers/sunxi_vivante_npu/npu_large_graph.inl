/* SPDX-License-Identifier: GPL-2.0-or-later */
// The hash of the reviewed 400-byte, 20x20x256 pooling kernel is
// independent of the owner's per-file authorization in the driver key.
static bool NpuCheckPoolProgram(const uint8_t *program, uint32_t bytes)
{
    static const UCHAR approved[32] = {
        0xe7,0xab,0x27,0x8e,0x5e,0x15,0xd0,0x7e,0xb6,0xbd,0x2e,0xe5,0x75,0x41,0xc7,0xc6,
        0xf3,0x17,0x13,0xf2,0xc1,0xe0,0x1c,0x9a,0x51,0x12,0x8c,0x0b,0x4d,0x8b,0xe0,0x84
    };
    UCHAR actual[32];
    return bytes == 400 && NT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE,NULL,0,
        (PUCHAR)program,bytes,actual,sizeof(actual))) &&
        RtlCompareMemory(approved,actual,sizeof(actual)) == sizeof(actual);
}

static NTSTATUS NpuEnsureLarge(NPU_ADAPTER *a)
{
    if (a->LargeGraph) return STATUS_SUCCESS;
    NTSTATUS st = NpuAllocLargeMap(a);
    if (!NT_SUCCESS(st)) return st;
    return NpuRecover(a);
}

static BOOLEAN NpuPublishLargeImage(NPU_ADAPTER *a, PUCHAR image, ULONG length)
{
    return length >= VIP_NBG_COEFF && length <= VIP_LARGE_INPUT &&
        NpuLargeTransfer(a->LargeGraph,NpuLargeWrite,0,image,length,0) &&
        NpuLargeTransfer(a->LargeGraph,NpuLargeFill,length,NULL,VIP_LARGE_OUTPUT-length,0);
}

static NTSTATUS NpuLoadLarge(NPU_ADAPTER *a, PUCHAR data, ULONG bytes, ULONG op,
                             ULONG input, ULONG output)
{
    PUCHAR model = ExAllocatePool2(POOL_FLAG_PAGED,bytes,NPU_POOL_TAG);
    ++a->Memory.Uploads;
    if (!model) {
        ++a->Memory.ModelFailures;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(model,data,bytes);
    UCHAR hash[32];
    NTSTATUS st = NpuAuthorizeGraph(a,model,bytes,hash);
    VIP_NBG_INFO info = {0};
    if (NT_SUCCESS(st) &&
        (!VipNbgPrepareLarge(model,bytes,a->ChipInfo.CustomerId,NULL,&info,NpuCheckPoolProgram) ||
         !NpuGraphPortsFit(&info,op,input,output))) st = STATUS_INVALID_PARAMETER;
    // Prepare in ordinary CPU memory before touching any active DMA
    // range. Only the first 64 KiB command block needs a linear CPU VA.
    PUCHAR image = NULL;
    if (NT_SUCCESS(st)) {
        const ULONG size = info.ImmutableBytes;
        if (size < VIP_NBG_COEFF || size > VIP_LARGE_INPUT) st = STATUS_INVALID_PARAMETER;
        else {
            image = ExAllocatePool2(POOL_FLAG_PAGED,size,NPU_POOL_TAG);
            if (!image) {
                ++a->Memory.ModelFailures;
                st = STATUS_INSUFFICIENT_RESOURCES;
            } else if (!VipNbgPrepareLarge(model,bytes,a->ChipInfo.CustomerId,image,
                                           &info,NpuCheckPoolProgram) || info.ImmutableBytes != size)
                st = STATUS_INVALID_PARAMETER;
        }
    }
    if (NT_SUCCESS(st)) st = NpuEnsureLarge(a);
    if (NT_SUCCESS(st)) {
        a->LargeGeneration = 0;
        a->LargeResume = FALSE;
        if (!NpuPublishLargeImage(a,image,info.ImmutableBytes)) st = STATUS_INVALID_PARAMETER;
        else {
            if (a->LargeImage) ExFreePoolWithTag(a->LargeImage,NPU_POOL_TAG);
            a->LargeImage = image;
            image = NULL;
            a->LargeInfo = info;
            RtlCopyMemory(a->LargeDigest,hash,sizeof(hash));
            if (a->GraphGeneration != ~(uint64_t)0) ++a->GraphGeneration;
            if (a->GraphGeneration != ~(uint64_t)0) a->LargeGeneration = a->GraphGeneration;
        }
    }
    if (image) ExFreePoolWithTag(image,NPU_POOL_TAG);
    ExFreePoolWithTag(model,NPU_POOL_TAG);
    return st;
}

// Validate every pool output once per uploaded model, while its live
// inputs still occupy the scratch pool. No CPU result feeds inference.
// The prefix gets an independent trailer outside the graph command list.
static NTSTATUS NpuCheckLargePool(NPU_ADAPTER *a)
{
    const VIP_NBG_INFO *info = &a->LargeInfo;
    const ULONG offset = 0x9000u;
    if (!info->PoolSteps) return STATUS_SUCCESS;
    if (!info->PoolPrefixBytes || info->PoolPrefixBytes > VIP_NBG_DESC-offset-128u ||
        info->PoolStart + (info->PoolSteps+1u)*102400u > info->PoolBytes)
        return STATUS_INVALID_PARAMETER;
    PUCHAR graph = a->LargeGraph->Blocks[0].Cpu;
    RtlCopyMemory(graph+offset,graph,info->PoolPrefixBytes);
    if (!NpuLargeTransfer(a->LargeGraph,NpuLargeFill,VIP_LARGE_POOL,NULL,info->PoolBytes,0) ||
        !NpuLargeTransfer(a->LargeGraph,NpuLargeFill,VIP_LARGE_TENSORS,NULL,info->SramBytes,0))
        return STATUS_INVALID_PARAMETER;
    const uint32_t id = a->NextEventId;
    uint32_t irq;
    a->CommandAddress = VIP_LARGE_VA+offset;
    a->CommandBytes = Vip83FinishGraph(graph+offset,info->PoolPrefixBytes,id);
    NTSTATUS st = NpuSubmitPrepared(a,FALSE,NULL,0,id,&irq);
    if (!NT_SUCCESS(st)) return st;
    KeMemoryBarrier();
    PUCHAR tile = a->Work.Tiles.First.Conv.Input;
    PUCHAR actual = a->Work.Tiles.First.Output;
    const ULONG start = VIP_LARGE_POOL+info->PoolStart;
    for (unsigned layer = 0; layer < info->PoolSteps; ++layer) {
        for (unsigned channel = 0; channel < 256; ++channel) {
            const ULONG input = start + layer*102400u + channel*400u;
            if (!NpuLargeTransfer(a->LargeGraph,NpuLargeRead,input,tile,400u,0) ||
                !NpuLargeTransfer(a->LargeGraph,NpuLargeRead,input+102400u,actual,400u,0))
                return STATUS_INVALID_PARAMETER;
            for (unsigned y = 0; y < 20; ++y) {
                for (unsigned x = 0; x < 20; ++x) {
                    UCHAR best = 0;
                    for (unsigned yy = y < 2 ? 0 : y-2; yy <= y+2 && yy < 20; ++yy)
                        for (unsigned xx = x < 2 ? 0 : x-2; xx <= x+2 && xx < 20; ++xx)
                            if (best < tile[20*yy+xx]) best = tile[20*yy+xx];
                    if (best != actual[20*y+x]) {
                        TraceLoggingWrite(SunxiTrace,"NpuPoolMismatch",
                            TraceLoggingUInt32(layer,"Layer"),TraceLoggingUInt32(channel,"Channel"),
                            TraceLoggingUInt32(20*y+x,"Pixel"),TraceLoggingUInt32(best,"Expected"),
                            TraceLoggingUInt32(actual[20*y+x],"Observed"));
                        InterlockedIncrement64(&a->FaultCount);
                        return STATUS_DEVICE_DATA_ERROR;
                    }
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

// The large writeback snapshot is pageable CPU memory, outside every
// VIP mapping. Only the validated dense port bytes are ever published.
static NTSTATUS NpuIssueLarge(NPU_ADAPTER *a, PUCHAR data, PUCHAR saved,
                             SUNXI_NPU_ESCAPE_GRAPH *job, BOOLEAN checkPrefix)
{
    const VIP_NBG_INFO *info = &a->LargeInfo;
    if (!a->NnInitialized) {
        uint32_t id, irq;
        NTSTATUS st = NpuRunTransaction(a,TRUE,NULL,0,&id,&irq);
        if (!NT_SUCCESS(st)) return st;
        a->NnInitialized = TRUE;
    }
    const VIP_LARGE_MAP *map = a->LargeGraph;
    if (!VipLargeLayout(map) || !map->Blocks[0].Cpu) return STATUS_DEVICE_NOT_READY;
    PUCHAR graph = map->Blocks[0].Cpu;
    for (unsigned i = 0; i < info->Inputs; ++i) {
        const VIP_NBG_PORT *port = &info->In[i];
        const ULONG dst = VIP_LARGE_INPUT+port->Offset;
        if (!NpuLargeTransfer(map,NpuLargeWrite,dst,data,port->Bytes,0) ||
            !NpuLargeTransfer(map,NpuLargeFill,dst+port->Bytes,NULL,
                              VipNbgSlotBytes(port->Bytes)-port->Bytes,0)) return STATUS_INVALID_PARAMETER;
        data += port->Bytes;
    }
    uint32_t event = 0, irq = 0;
    if (checkPrefix && info->PoolSteps) {
        NTSTATUS check = NpuCheckLargePool(a);
        if (!NT_SUCCESS(check)) return check;
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (!NpuReady(a) || a->DmaOutstanding) return STATUS_DEVICE_NOT_READY;
        const UCHAR poison = pass ? 0x5a : 0xa5;
        if (!NpuLargeTransfer(map,NpuLargeFill,VIP_LARGE_OUTPUT,NULL,VIP_LARGE_OUT_MAX,poison) ||
            !NpuLargeTransfer(map,NpuLargeFill,VIP_LARGE_POOL,NULL,info->PoolBytes,0) ||
            !NpuLargeTransfer(map,NpuLargeFill,VIP_LARGE_TENSORS,NULL,info->SramBytes,0))
            return STATUS_INVALID_PARAMETER;
        event = a->NextEventId;
        a->CommandAddress = VIP_LARGE_VA;
        a->CommandBytes = Vip83FinishGraph(graph,info->CommandBytes,event);
        NTSTATUS st = NpuSubmitPrepared(a,FALSE,NULL,poison,event,&irq);
        if (!NT_SUCCESS(st)) return st;
        KeMemoryBarrier();
        ULONG dense = 0;
        for (unsigned i = 0; i < info->Outputs; ++i) {
            const VIP_NBG_PORT *port = &info->Out[i];
            if (!NpuLargeTransfer(map,pass ? NpuLargeVerify : NpuLargeRead,
                                  VIP_LARGE_OUTPUT+port->Offset,saved+dense,port->Bytes,0)) {
                InterlockedIncrement64(&a->FaultCount);
                return STATUS_DEVICE_DATA_ERROR;
            }
            dense += port->Bytes;
        }
    }
    RtlCopyMemory(data,saved,info->OutputBytes);
    job->EventId = event;
    job->IrqStatus = irq;
    if (++a->Sequence == 0) ++a->Sequence;
    job->Sequence = a->Sequence;
    job->BytesWritten = info->OutputBytes;
    return STATUS_SUCCESS;
}

static NTSTATUS NpuRunLarge(NPU_ADAPTER *a, uint64_t *grant, SUNXI_NPU_ESCAPE_GRAPH *job,
                            SUNXI_NPU_ESCAPE_REUSE *ref, PUCHAR packet)
{
    NTSTATUS st;
    if (job->ModelBytes) {
        if (grant) *grant = 0;
        st = NpuLoadLarge(a,packet,job->ModelBytes,job->Header.Op,job->InputBytes,job->OutputBytes);
    } else {
        if (!ref || !grant || !*grant || *grant != ref->Generation ||
            ref->Generation != a->LargeGeneration || !a->LargeGraph)
            return STATUS_ACCESS_DENIED;
        st = NpuAuthorizedDigest(a,a->LargeDigest);
        if (!NT_SUCCESS(st)) *grant = 0;
        if (NT_SUCCESS(st) && !NpuGraphPortsFit(&a->LargeInfo,job->Header.Op,job->InputBytes,
                                               job->OutputBytes)) st = STATUS_INVALID_PARAMETER;
    }
    if (!NT_SUCCESS(st)) return st;
    // A reference must pass the per-device grant and the current
    // registry allowlist before a preserved image can be reactivated.
    const BOOLEAN resumed = a->LargeResume;
    if (resumed) {
        if (!a->LargeImage || !NpuPublishLargeImage(a,a->LargeImage,a->LargeInfo.ImmutableBytes)) {
            a->LargeGeneration = 0;
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    PUCHAR saved = ExAllocatePool2(POOL_FLAG_PAGED,job->OutputBytes,NPU_POOL_TAG);
    if (!saved) {
        ++a->Memory.SnapshotFailures;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    a->LargeResume = FALSE;
    st = NpuIssueLarge(a,packet+job->ModelBytes,saved,job,resumed || job->ModelBytes != 0);
    ExFreePoolWithTag(saved,NPU_POOL_TAG);
    if (!NT_SUCCESS(st)) {
        a->LargeGeneration = 0;
        if (grant) *grant = 0;
    } else if (ref && grant) {
        *grant = a->LargeGeneration;
        ref->Generation = *grant;
        ref->Reply = SUNXI_NBG_REUSE_DONE;
    }
    return st;
}

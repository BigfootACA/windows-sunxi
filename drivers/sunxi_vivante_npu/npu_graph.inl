/* SPDX-License-Identifier: GPL-2.0-or-later */
// Called under HwLock, with platform-specific authorization and submission.
static NTSTATUS NpuRunGraph(NPU_ADAPTER *a, uint64_t *grant, SUNXI_NPU_ESCAPE_GRAPH *job, UINT bytes)
{
    if (!NpuReady(a) || !a->V83 || a->DmaOutstanding || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    if (!job || bytes < sizeof(*job) || job->Reserved) return STATUS_INVALID_PARAMETER;
    const ULONG op = job->Header.Op;
    const BOOLEAN reuse = op == SunxiNpuEscNbgReuse;
    if (!reuse && op != SunxiNpuEscRunNbg && op != SunxiNpuEscNbgTensors) return STATUS_INVALID_PARAMETER;
    const ULONG size = job->ModelBytes, in = job->InputBytes, out = job->OutputBytes;
    const UINT prefix = reuse ? (UINT)sizeof(SUNXI_NPU_ESCAPE_REUSE) : (UINT)sizeof(*job);
    if (size > VIP_NBG_MAX_BLOB || !in || in > VIP_LARGE_IN_MAX || !out || out > VIP_LARGE_OUT_MAX ||
        prefix + size + in + out != bytes) return STATUS_INVALID_PARAMETER;
    SUNXI_NPU_ESCAPE_REUSE *ref = reuse ? (SUNXI_NPU_ESCAPE_REUSE *)job : NULL;
    if (ref && (!grant || !ref->RequestId || ref->Reserved || ref->Reply ||
                (size != 0) == (ref->Generation != 0) || job->EventId || job->IrqStatus ||
                job->BytesWritten || job->Sequence)) return STATUS_INVALID_PARAMETER;
    if (!ref && !size) return STATUS_INVALID_PARAMETER;
    job->EventId = job->IrqStatus = 0;
    job->BytesWritten = job->Sequence = 0;
    PUCHAR packet = (PUCHAR)job + prefix;
#ifdef _KERNEL_MODE
    if (size > VIP_NBG_SMALL_BLOB || (!size && ref && a->LargeGeneration &&
                                      a->LargeGeneration == ref->Generation))
        return NpuRunLarge(a,grant,job,ref,packet);
#endif
    if (size > VIP_NBG_SMALL_BLOB) return STATUS_NOT_SUPPORTED;
    if ((in > VIP_NBG_IO_MAX || out > VIP_NBG_IO_MAX) && size) return STATUS_INVALID_PARAMETER;
    NTSTATUS st;
    VIP_NBG_INFO info = {0};
    // A clean D0 has valid CPU snapshots but no valid DMA contents.
    // Restore only after the caller's grant, current trust and ports pass.
    VIP_NBG_IMAGE *resume = a->GraphResume && a->Graph ? a->GraphImage : NULL;
    if (!a->GraphInfo.CommandBytes && !resume) NpuFreeGraphImages(a);
    if (!size) {
        // The generation is not an authorization token. Only the originating
        // DXGK device gets a grant after executing the complete approved file.
        if (!ref || !grant || !*grant || *grant != ref->Generation) return STATUS_ACCESS_DENIED;
        VIP_NBG_IMAGE *standby = a->GraphStandby;
        const BOOLEAN switchGraph = standby && standby->Generation == *grant;
        if (!a->Graph || (!a->GraphInfo.CommandBytes && !resume) || (a->GraphActive != *grant && !switchGraph)) {
            // No init, DMA, output or completion on this path. This is the
            // only reply for which the client may supply the original file.
            *grant = 0;
            ref->Reply = SUNXI_NBG_REUSE_NEED_MODEL;
            return STATUS_SUCCESS;
        }
        VIP_NBG_IMAGE *image = switchGraph ? standby : resume;
        st = NpuAuthorizedDigest(a, image ? image->Digest : a->GraphDigest);
        if (!NT_SUCCESS(st)) {
            *grant = 0;
            return st;
        }
        info = image ? image->Info : a->GraphInfo;
        if (!NpuGraphPortsFit(&info, op, in, out)) return STATUS_INVALID_PARAMETER;
        if (image) NpuActivateGraphImage(a, image);
    } else {
        if (ref) *grant = 0;
        PUCHAR model = ExAllocatePool2(POOL_FLAG_PAGED, size, NPU_POOL_TAG);
        if (!model) return STATUS_INSUFFICIENT_RESOURCES;
        RtlCopyMemory(model, packet, size);
        UCHAR digest[32];
        st = NpuAuthorizeGraph(a, model, size, digest);
        if (NT_SUCCESS(st) && a->Graph && (a->GraphInfo.CommandBytes || resume) &&
            RtlCompareMemory(digest, a->GraphDigest, sizeof(digest)) == sizeof(digest)) {
            info = resume ? resume->Info : a->GraphInfo;
            if (!NpuGraphPortsFit(&info, op, in, out)) st = STATUS_INVALID_PARAMETER;
            else if (resume) NpuActivateGraphImage(a, resume);
        } else if (NT_SUCCESS(st) && a->Graph && a->GraphStandby &&
                   RtlCompareMemory(digest, a->GraphStandby->Digest, sizeof(digest)) == sizeof(digest)) {
            info = a->GraphStandby->Info;
            if (!NpuGraphPortsFit(&info, op, in, out)) st = STATUS_INVALID_PARAMETER;
            else NpuActivateGraphImage(a, a->GraphStandby);
        } else if (NT_SUCCESS(st)) {
            if (!VipNbgPrepare(model, size, a->ChipInfo.CustomerId, NULL, &info) ||
                !NpuGraphPortsFit(&info, op, in, out)) st = STATUS_INVALID_PARAMETER;
            if (NT_SUCCESS(st)) st = NpuEnsureGraphArena(a);
            if (NT_SUCCESS(st)) st = NpuInstallGraph(a, model, size, digest, &info, reuse);
        }
        ExFreePoolWithTag(model, NPU_POOL_TAG);
        if (!NT_SUCCESS(st)) return st;
    }
    if (!a->NnInitialized) {
        uint32_t initId, irq;
        st = NpuRunTransaction(a, TRUE, NULL, 0, &initId, &irq);
        if (!NT_SUCCESS(st)) return st;
        a->NnInitialized = TRUE;
    }

    // Only dense tensor bytes cross the ABI. The validated model fixes the
    // device-side alignment, count and order of every input and output.
    if (!VipNbgStageInputs(&info, a->Graph, packet + size, in)) return STATUS_INVALID_PARAMETER;
    PUCHAR result = packet + size + in;
    SUNXI_NPU_ESCAPE_GRAPH completed = {0};
    VIP_NBG_WRITEBACK pending = {0};
    // Neither the first writeback nor an intermediate event is visible
    // to the caller. A timeout abandons the local token without a replay.
    for (unsigned pass = 0; pass < 2; ++pass) {
        UCHAR poison = pass ? 0x5a : 0xa5;
        RtlFillMemory(a->Graph + VIP_NBG_OUTPUT, VIP_NBG_IO_MAX, poison);
        RtlZeroMemory(a->Graph + VIP_NBG_POOL, info.PoolBytes);
        RtlZeroMemory(a->Graph + VIP_NBG_TENSORS, info.SramBytes);
        st = NpuSubmitGraph(a, &info, &completed, poison);
        if (!NT_SUCCESS(st)) return st;
        KeMemoryBarrier();
        if (completed.EventId >= 30u || completed.IrqStatus != (1u << completed.EventId) ||
            !(pass ? VipNbgPublishPorts(&pending, &info, a->Graph, result, out)
                   : VipNbgCapturePorts(&pending, &info, a->Graph))) {
            a->GraphInfo.CommandBytes = 0;
            InterlockedIncrement64(&a->FaultCount);
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    job->EventId = completed.EventId;
    job->IrqStatus = completed.IrqStatus;
    if (++a->Sequence == 0) ++a->Sequence;
    job->Sequence = a->Sequence;
    job->BytesWritten = out;
    if (ref && grant) {
        *grant = a->GraphActive;
        ref->Generation = *grant;
        ref->Reply = SUNXI_NBG_REUSE_DONE;
    }
    return STATUS_SUCCESS;
}

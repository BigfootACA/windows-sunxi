/* SPDX-License-Identifier: GPL-2.0-or-later */
// Serialized by HwLock or final resource teardown. CPU snapshots are
// pageable. Only access their contents at PASSIVE_LEVEL, never in the ISR.
void NpuFreeGraphImages(NPU_ADAPTER *a)
{
    if (a->GraphImage) ExFreePoolWithTag(a->GraphImage, NPU_POOL_TAG);
    if (a->GraphStandby) ExFreePoolWithTag(a->GraphStandby, NPU_POOL_TAG);
    a->GraphImage = a->GraphStandby = NULL;
    a->GraphResume = FALSE;
    a->GraphActive = 0;
    a->GraphInfo.CommandBytes = 0;
}

static void NpuActivateGraphImage(NPU_ADAPTER *a, VIP_NBG_IMAGE *image)
{
    // The same fixed graph VA is used for each mapping, so no relocation
    // is needed here. Clear mutable tensor, scratch and result data whenever
    // ownership changes. The private CPU copy has no completion trailer.
    const ULONG size = image->Info.ImmutableBytes;
    a->GraphInfo.CommandBytes = 0;
    RtlCopyMemory(a->Graph, image+1, size);
    RtlZeroMemory(a->Graph+size, VIP_NBG_GRAPH_BYTES-size);
    if (image != a->GraphImage) {
        a->GraphStandby = a->GraphImage;
        a->GraphImage = image;
    }
    a->GraphResume = FALSE;
    a->GraphActive = image->Generation;
    RtlCopyMemory(a->GraphDigest,image->Digest,sizeof(a->GraphDigest));
    a->GraphInfo = image->Info;
}

static BOOLEAN NpuGraphPortsFit(const VIP_NBG_INFO *info, ULONG op, ULONG in, ULONG out)
{
    return info->InputBytes == in && info->OutputBytes == out &&
           (op != SunxiNpuEscRunNbg || !VipNbgNeedsPorts(info));
}

// Called only after authorization, structural validation and mapping.
// Allocation failure retains the original single-resident-graph path.
static NTSTATUS NpuInstallGraph(NPU_ADAPTER *a, const UCHAR *model, ULONG bytes,
    const UCHAR digest[32], VIP_NBG_INFO *info, BOOLEAN keep)
{
    if (info->ImmutableBytes < VIP_NBG_COEFF || info->ImmutableBytes > VIP_NBG_INPUT)
        return STATUS_INVALID_PARAMETER;
    if (a->GraphStandby) {
        ExFreePoolWithTag(a->GraphStandby, NPU_POOL_TAG);
        a->GraphStandby = NULL;
    }
    VIP_NBG_IMAGE *image = NULL;
    if (keep) image = ExAllocatePool2(POOL_FLAG_PAGED,
                                      sizeof(*image)+info->ImmutableBytes,NPU_POOL_TAG);
    const ULONG capacity = info->ImmutableBytes;
    PUCHAR destination = image ? (PUCHAR)(image+1) : a->Graph;
    if (!image) a->GraphInfo.CommandBytes = 0;
    RtlZeroMemory(destination,image ? capacity : VIP_NBG_GRAPH_BYTES);
    if (!VipNbgPrepare(model,bytes,a->ChipInfo.CustomerId,destination,info) ||
        info->ImmutableBytes != capacity) {
        if (image) ExFreePoolWithTag(image,NPU_POOL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    if (a->GraphGeneration != ~(uint64_t)0) ++a->GraphGeneration;
    const uint64_t id = a->GraphGeneration == ~(uint64_t)0 ? 0 : a->GraphGeneration;
    if (image) {
        image->Info = *info;
        image->Generation = id;
        RtlCopyMemory(image->Digest,digest,sizeof(image->Digest));
        NpuActivateGraphImage(a,image);
    } else {
        a->GraphStandby = a->GraphImage;
        a->GraphImage = NULL;
        a->GraphResume = FALSE;
        a->GraphActive = id;
        RtlCopyMemory(a->GraphDigest,digest,sizeof(a->GraphDigest));
        a->GraphInfo = *info;
    }
    return STATUS_SUCCESS;
}

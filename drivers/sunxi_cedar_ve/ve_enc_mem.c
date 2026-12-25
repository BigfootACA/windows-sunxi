/* SPDX-License-Identifier: GPL-2.0-or-later */
/* VE2 encoder DMA buffer pool, IOMMU scatter/fallback, guards and user mappings. */
#include "ve_enc_internal.h"

/* ---- buffers ---------------------------------------------------------------- */

static VOID EncFreeOne(VE_ENC_DEVICE *d, ENC_BUF *b)
{
    if (b->Buf) WdfObjectDelete(b->Buf);
    if (b->Pages) {
        if (b->PageCount) d->Iommu.Unmap(d->Iommu.Header.Context, b->Iova, b->PageCount);
        if (b->SystemBase) MmUnmapLockedPages(b->SystemBase, b->Pages);
        MmFreePagesFromMdl(b->Pages);
        ExFreePool(b->Pages);
    }
    RtlZeroMemory(b, sizeof(*b));
}

VOID EncDropSpare(VE_ENC_DEVICE *d, PCSTR reason)
{
    if (!d->SpareUntil) return;
    TraceLoggingWrite(SunxiTrace,"CedarVePoolDrop",
        TraceLoggingString(reason,"Reason"),TraceLoggingUInt32(d->SpareW,"Width"),
        TraceLoggingUInt32(d->SpareH,"Height"));
    for (ULONG i = 0; i < EncBufCount; ++i)
        EncFreeOne(d, &d->Spare[i]);
    d->SpareUntil = 0;
}

VOID EncPoolTimer(WDFTIMER timer)
{
    VE_ENC_DEVICE *d = VeEncDev(WdfTimerGetParentObject(timer));
    WdfWaitLockAcquire(d->MapLock, NULL);
    const ULONGLONG now = KeQueryInterruptTime();
    if (d->SpareUntil && now < d->SpareUntil)
        WdfTimerStart(timer, -(LONGLONG)(d->SpareUntil - now));
    else
        EncDropSpare(d, "timeout");
    WdfWaitLockRelease(d->MapLock);
}

VOID EncFreeBuffers(VE_ENC_DEVICE *d)
{
    for (ULONG i = 0; i < EncBufCount; i++) {
        EncFreeOne(d, &d->Bufs[i]);
    }
    d->ReferenceFile = NULL;
    d->BufW = d->BufH = 0;
}

/* Keep guard and reserve pages in the same IOVA range as the payload.
 * No physical fallback within a translated session. */
static NTSTATUS EncScatterAlloc(VE_ENC_DEVICE *d, ENC_BUF *b, ULONG allocation)
{
    PHYSICAL_ADDRESS low = {0}, high = {0}, skip = {0};
    high.QuadPart = (1ll << 34) - 1;
    PMDL pages = MmAllocatePagesForMdlEx(low, high, skip, allocation, MmNonCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (!pages) return STATUS_INSUFFICIENT_RESOURCES;
    b->Pages = pages;
    if (MmGetMdlByteCount(pages) != allocation) return STATUS_INSUFFICIENT_RESOURCES;
    PUCHAR base = MmMapLockedPagesSpecifyCache(pages, KernelMode, MmNonCached, NULL, FALSE,
                                               NormalPagePriority | MdlMappingNoExecute);
    if (!base) return STATUS_INSUFFICIENT_RESOURCES;
    b->SystemBase = base;
    b->Va = base + ENC_GUARD_BYTES;
    const ULONG count = allocation / PAGE_SIZE;
    NTSTATUS status = d->Iommu.MapPages(d->Iommu.Header.Context, MmGetMdlPfnArray(pages), count,
                                         SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &b->Iova);
    if (!NT_SUCCESS(status)) return status;
    b->PageCount = count;
    if (b->Iova < SUNXI_IOMMU_IOVA_BASE || (ULONGLONG)b->Iova + allocation > SUNXI_IOMMU_IOVA_LIMIT)
        return STATUS_INVALID_ADDRESS;
    b->Pa = b->Iova + ENC_GUARD_BYTES;
    TraceLoggingWrite(SunxiTrace,"CedarVeEncScatter",
        TraceLoggingUInt32((ULONG)(b - d->Bufs),"Slot"), TraceLoggingUInt32(count,"Pages"),
        TraceLoggingHexUInt32(b->Iova,"Iova"));
    return STATUS_SUCCESS;
}

NTSTATUS EncAlloc(VE_ENC_DEVICE *d, ENC_BUF *b, ULONG bytes)
{
    bytes = Align(bytes, PAGE_SIZE);
    /* An extra tail beyond the checked boundary contains errant tile
     * writes during hardware bring-up. It is never part of the surface. */
    ULONG tail = 0;
    if (b == &d->Bufs[EncRec] || b == &d->Bufs[EncRecUv] ||
        b == &d->Bufs[EncRef] || b == &d->Bufs[EncRefUv]) tail = 1024u * 1024u;
    if (b == &d->Bufs[EncSide] || b == &d->Bufs[EncRefSide]) {
        /* Keep at least the previous physical reserve while checking the
         * new metadata bounds. The reserve follows the trailing guard. */
        const ULONG hd = Align(SUNXI_VE_AVC_SIDE_BYTES(ENC_TEST_MAX_W, ENC_TEST_MAX_H), PAGE_SIZE);
        tail = (bytes > hd ? 3u : 1u) * 1024u * 1024u;
    }
    const ULONG allocation = bytes + 2u * ENC_GUARD_BYTES + tail;
    NTSTATUS status = d->IommuFile ? EncScatterAlloc(d,b,allocation) :
        WdfCommonBufferCreate(d->DmaEnabler, allocation, WDF_NO_OBJECT_ATTRIBUTES, &b->Buf);
    if (!d->IommuFile && status == STATUS_INSUFFICIENT_RESOURCES && d->SpareUntil) {
        EncDropSpare(d, "pressure");
        status = WdfCommonBufferCreate(d->DmaEnabler, allocation, WDF_NO_OBJECT_ATTRIBUTES, &b->Buf);
    }
    if (!NT_SUCCESS(status)) {
        b->Buf = NULL;
        EncFreeOne(d,b);
        TraceLoggingWrite(SunxiTrace,"CedarVeAllocFailed",
            TraceLoggingUInt32((ULONG)(b - d->Bufs),"Slot"),
            TraceLoggingUInt32(allocation,"AllocationBytes"), TraceLoggingNTStatus(status,"Status"));
        return status;
    }
    if (!b->Pages) {
        b->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(b->Buf) + ENC_GUARD_BYTES;
        b->Pa = (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(b->Buf).QuadPart + ENC_GUARD_BYTES;
    }
    b->Bytes = bytes;
    b->Reserve = tail;
    RtlFillMemory(b->Va - ENC_GUARD_BYTES, ENC_GUARD_BYTES, ENC_GUARD_FILL);
    /* Never refresh this region before a submission. A delayed write
     * beyond the permanent guard must remain visible on the next scan. */
    RtlFillMemory(b->Va + bytes, ENC_GUARD_BYTES + tail, ENC_GUARD_FILL);
    if ((b->Pa & (PAGE_SIZE - 1u)) || b->Pa + bytes + ENC_GUARD_BYTES + tail > 0x100000000ULL) {      /* the engine has 32-bit address registers */
        EncFreeOne(d,b);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(b->Va, bytes);
    return STATUS_SUCCESS;
}

BOOLEAN EncGuardsIntact(VE_ENC_DEVICE *d, BOOLEAN full)
{
    const ULONG check = full ? ENC_GUARD_BYTES : ENC_CHECK_BYTES;
    for (ULONG i = 0; i < EncBufCount; ++i) {
        ENC_BUF *b = &d->Bufs[i];
        if (!b->Va) continue;
        for (ULONG side = 0; side < 2u; ++side) {
            PUCHAR g = side ? b->Va + b->Bytes : b->Va - check;
            const ULONG chunk = min(check, PAGE_SIZE);
            for (ULONG k = 0; k < check; k += chunk) {
                const SIZE_T clean = RtlCompareMemory(g + k, d->GuardPage, chunk);
                if (clean == chunk) continue;
                TraceLoggingWrite(SunxiTrace,"CedarVePoolGuardFailure",
                    TraceLoggingUInt32(i,"Buffer"),TraceLoggingUInt32(side,"Side"),
                    TraceLoggingUInt32(k+(ULONG)clean,"Intact"),TraceLoggingUInt32(check,"GuardBytes"),
                    TraceLoggingUInt32(b->Bytes,"PoolBytes"));
                EncError("DMA guard damaged: buffer %lu side %lu offset %lu\n", i, side, k + (ULONG)clean);
                return FALSE;
            }
        }
    }
    return TRUE;
}

BOOLEAN EncActiveGuards(VE_ENC_DEVICE *d, ENC_ACTIVE_GUARD *guards, ULONG count,
                        BOOLEAN prepare, BOOLEAN deep, ULONG *checked)
{
    *checked=0;
    for (ULONG i=0;i<count;++i) {
        ENC_ACTIVE_GUARD *g=&guards[i];
        ENC_BUF *b=&d->Bufs[g->Slot];
        if (prepare) {
            g->Offset=Align(g->Offset,256u);
            if (!b->Va || g->Offset>b->Bytes) return FALSE;
            const ULONG slack=b->Bytes-g->Offset;
            const ULONG fill=deep ? slack : min(PAGE_SIZE,slack);
            if (fill) RtlFillMemory(b->Va+g->Offset,fill,ENC_GUARD_FILL);
            g->Bytes=deep ? slack+ENC_GUARD_BYTES+b->Reserve : fill;
            continue;
        }
        for (ULONG k=0;k<g->Bytes;k+=PAGE_SIZE) {
            const ULONG chunk=min(PAGE_SIZE,g->Bytes-k);
            const ULONG clean=(ULONG)RtlCompareMemory(b->Va+g->Offset+k,d->GuardPage,chunk);
            if (clean==chunk) continue;
            TraceLoggingWrite(SunxiTrace,"CedarVeGuardFailure",
                TraceLoggingUInt32(g->Slot,"Buffer"),TraceLoggingUInt32(g->Offset,"End"),
                TraceLoggingUInt32(k+clean,"Intact"),TraceLoggingUInt32(b->Bytes,"PoolBytes"));
            EncError("active DMA guard damaged: buffer %lu offset %lu\n",g->Slot,g->Offset+k+clean);
            return FALSE;
        }
        *checked+=g->Bytes;
    }
    return TRUE;
}

/* Only completed, unmapped UHD sessions enter the cache. A different
 * coded size starts fresh, so an alternate input is never undersized. */
static VOID EncSavePool(VE_ENC_DEVICE *d)
{
    EncDropSpare(d, "replace");
    d->SpareW = d->BufW;
    d->SpareH = d->BufH;
    RtlCopyMemory(d->Spare, d->Bufs, sizeof(d->Spare));
    RtlZeroMemory(d->Bufs, sizeof(d->Bufs));
    d->BufW = d->BufH = 0;
    d->SpareUntil = KeQueryInterruptTime() + 10000ull * ENC_SPARE_MS;
    WdfTimerStart(d->PoolTimer, WDF_REL_TIMEOUT_IN_MS(ENC_SPARE_MS));
    TraceLoggingWrite(SunxiTrace,"CedarVePoolSave",
        TraceLoggingUInt32(d->SpareW,"Width"),TraceLoggingUInt32(d->SpareH,"Height"),
        TraceLoggingUInt32(d->Spare[EncSrcAlt].Bytes,"SecondInput"));
}

VOID EncTakePool(VE_ENC_DEVICE *d, ULONG w, ULONG h)
{
    if (!d->SpareUntil || (w <= ENC_TEST_MAX_W && h <= ENC_TEST_MAX_H)) return;
    if (KeQueryInterruptTime() >= d->SpareUntil || Align(w,16u) != d->SpareW || Align(h,16u) != d->SpareH) {
        EncDropSpare(d, "miss");
        return;
    }
    EncFreeBuffers(d);
    d->BufW = d->SpareW;
    d->BufH = d->SpareH;
    RtlCopyMemory(d->Bufs, d->Spare, sizeof(d->Bufs));
    RtlZeroMemory(d->Spare, sizeof(d->Spare));
    d->SpareUntil = 0;
    TraceLoggingWrite(SunxiTrace,"CedarVePoolReuse",
        TraceLoggingUInt32(d->BufW,"Width"),TraceLoggingUInt32(d->BufH,"Height"),
        TraceLoggingUInt32(d->Bufs[EncSrcAlt].Bytes,"SecondInput"));
}

/* MapLock serializes the pool, both mapped slots and CPU submissions.
 * GPU submissions pin their own NV12 texture, so they need no EncSrc. */
NTSTATUS EncEnsureBuffers(VE_ENC_DEVICE *d, ULONG width, ULONG height, BOOLEAN needSource, BOOLEAN jpegOnly)
{
    /* An allocated JPEG-only pool has no reconstruction bank. Never
     * reuse it for video, even when the dimensions are unchanged. */
    const ULONG bank = (d->Mapping.Queued || width > ENC_TEST_MAX_W || height > ENC_TEST_MAX_H)
        ? SUNXI_VE_ENC_MAX_BITSTREAM : SUNXI_VE_ENC_QUEUE_TAIL;
    if (d->BufW >= width && d->BufH >= height && jpegOnly == !d->Bufs[EncRec].Va &&
        d->Bufs[EncBs].Bytes >= bank) {
        if (needSource && !d->Bufs[EncSrc].Va) {
            const ULONG luma = Align(d->BufW, 16u) * Align(d->BufH, 16u);
            return EncAlloc(d, &d->Bufs[EncSrc], luma + luma / 2u);
        }
        return STATUS_SUCCESS;
    }
    if (d->Mapping.Process) return STATUS_DEVICE_BUSY;
    if (d->BufW) EncFreeBuffers(d);
    const BOOLEAN uhd = width > ENC_TEST_MAX_W || height > ENC_TEST_MAX_H;
    /* A733 programs Y and UV independently. Avoid requiring a single
     * 13 MiB DMA run on fragmented UHD systems. Smaller GOP streams
     * retain the original paired allocations for reference swapping. */
    const ULONG w = uhd ? Align(width, 16u) : ENC_TEST_MAX_W;
    const ULONG h = uhd ? Align(height, 16u) : ENC_TEST_MAX_H;
    const ULONG luma = Align(w, 16u) * Align(h, 16u);
    const ULONG sizes[EncBufCount] = {
        luma + luma / 2u,                          /* NV12 source */
        SUNXI_VE_AVC_REC_Y_BYTES(w, h) + (uhd ? 0u : SUNXI_VE_AVC_REC_C_BYTES(w, h)),
        Align(SUNXI_VE_AVC_SIDE_BYTES(w, h), 256u),
        SUNXI_VE_AVC_LINE_BYTES(w),
        SUNXI_VE_AVC_LINE_BYTES(w),
        bank,
    };
    for (ULONG i = 0; i < EncSrcAlt; i++) {
        if (i == EncSrc && !needSource) continue;
        if (jpegOnly && i != EncSrc && i != EncBs) continue;
        NTSTATUS status = EncAlloc(d, &d->Bufs[i], sizes[i]);
        if (!NT_SUCCESS(status)) { EncFreeBuffers(d); return status; }
    }
    if (uhd && !jpegOnly) {
        NTSTATUS status = EncAlloc(d, &d->Bufs[EncRecUv], SUNXI_VE_AVC_REC_C_BYTES(w,h));
        if (!NT_SUCCESS(status)) { EncFreeBuffers(d); return status; }
    }
    d->BufW = w;
    d->BufH = h;
    return STATUS_SUCCESS;
}

/* Only the payload pages are mapped. Reuse the original common buffer
 * cache type on ARM64, keep headers/guards and other surfaces private. */
static NTSTATUS EncMapPages(ENC_VIEW *view, ENC_BUF *buf, ULONG bytes, BOOLEAN readOnly)
{
    if (((ULONG_PTR)buf->Va & (PAGE_SIZE - 1u)) || !bytes || bytes > buf->Bytes ||
        (bytes & (PAGE_SIZE - 1u))) return STATUS_INVALID_BUFFER_SIZE;
    RtlZeroMemory(buf->Va, bytes);
    /* A partial MDL over the payload keeps the guards and private tail
     * out of the user mapping, even when the backing PFNs are scattered. */
    PVOID address = buf->Pages ? (PUCHAR)MmGetMdlVirtualAddress(buf->Pages) + ENC_GUARD_BYTES : buf->Va;
    view->Mdl = IoAllocateMdl(address, bytes, FALSE, FALSE, NULL);
    if (!view->Mdl) return STATUS_INSUFFICIENT_RESOURCES;
    if (buf->Pages) IoBuildPartialMdl(buf->Pages, view->Mdl, address, bytes);
    else MmBuildMdlForNonPagedPool(view->Mdl);
    __try {
        view->Va = MmMapLockedPagesSpecifyCache(view->Mdl, UserMode, MmNonCached, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute | (readOnly ? MdlMappingNoWrite : 0));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return view->Va ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* A pair uses contiguous memory, and scattered pages behind the IOMMU when
 * there is none. EncoderIommuOnce selects another mode for one pair. */
static NTSTATUS EncScatterRequest(ULONG *mode)
{
    *mode = EncFallback;
    WDFKEY key;
    NTSTATUS status = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE,
                                                        WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) return STATUS_SUCCESS;
    DECLARE_CONST_UNICODE_STRING(name, L"EncoderIommuOnce");
    ULONG value;
    if (NT_SUCCESS(WdfRegistryQueryULong(key,&name,&value)) && value) {
        status = WdfRegistryAssignULong(key,&name,0);
        if (NT_SUCCESS(status)) status = ZwFlushKey(WdfRegistryWdmGetHandle(key));
        if (NT_SUCCESS(status)) {
            if (value > EncFallback) status = STATUS_INVALID_PARAMETER;
            else *mode = value;
        }
    }
    WdfRegistryClose(key);
    return status;
}

VOID EncCloseScatter(VE_ENC_DEVICE *d)
{
    if (!d->IommuFile) return;
    if (!NT_SUCCESS(EncStopTranslation(d))) return;
    EncFreeBuffers(d);
    if (d->Iommu.Header.InterfaceDereference)
        d->Iommu.Header.InterfaceDereference(d->Iommu.Header.Context);
    ObDereferenceObject(d->IommuFile);
    d->IommuFile = NULL;
    RtlZeroMemory(&d->Iommu, sizeof(d->Iommu));
    d->ScatterStopped = FALSE;
}

/* MapLock held, released while the provider opens. Copied pictures have no
 * user mapping, so an empty pool may change to scattered pages at any IDR. */
BOOLEAN EncOpenScatter(VE_ENC_DEVICE *d)
{
    SUNXI_IOMMU_INTERFACE iface = {0};
    PFILE_OBJECT owner = NULL;
    if (d->IommuFile) return FALSE;
    WdfWaitLockRelease(d->MapLock);
    const NTSTATUS status = VeOpenIommu(&iface, &owner);
    WdfWaitLockAcquire(d->MapLock, NULL);
    if (!NT_SUCCESS(status)) return FALSE;
    if (d->Mapping.Process || d->IommuFile || d->Running || d->Quarantined) {
        if (iface.Header.InterfaceDereference) iface.Header.InterfaceDereference(iface.Header.Context);
        ObDereferenceObject(owner);
        return FALSE;
    }
    TraceLoggingWrite(SunxiTrace, "CedarVeEncFallback", TraceLoggingBoolean(TRUE,"Copied"));
    EncFreeBuffers(d);
    EncDropSpare(d, "scatter");
    d->IommuFile = owner;
    d->Iommu = iface;
    d->ScatterStopped = FALSE;
    return TRUE;
}

/* MapLock held. A pool of copied pictures nobody predicts from may go. */
static VOID EncCloseCopied(VE_ENC_DEVICE *d)
{
    if (!d->Mapping.Process && !d->ReferenceFile && !d->Running && !d->Quarantined) EncCloseScatter(d);
}

/* MapLock also spans each encode, so cleanup cannot race a submitted DMA.
 * A duplicated handle may be closed by a thread other than the mapper. */
VOID EncUnmapLocked(VE_ENC_DEVICE *d)
{
    ENC_MAPPING *m = &d->Mapping;
    if (!m->Process) return;
    d->ReferenceFile = NULL;
    KAPC_STATE apc;
    BOOLEAN attached = FALSE;
    LARGE_INTEGER now = { 0 };
    const BOOLEAN gone = KeWaitForSingleObject(m->Process, Executive, KernelMode, FALSE, &now) == STATUS_SUCCESS;
    if (!gone && m->Process != PsGetCurrentProcess()) {
        KeStackAttachProcess(m->Process, &apc);
        attached = TRUE;
    }
    for (ULONG i = 0; i < 2; ++i) {
        ENC_VIEW *stream = &m->Stream[i], *input = &m->Input[i];
        if (!gone && stream->Va) MmUnmapLockedPages(stream->Va, stream->Mdl);
        if (!gone && input->Va) MmUnmapLockedPages(input->Va, input->Mdl);
        if (stream->Mdl) IoFreeMdl(stream->Mdl);
        if (input->Mdl) IoFreeMdl(input->Mdl);
    }
    if (attached) KeUnstackDetachProcess(&apc);
    /* The mapping owns only the second input/output pair. EncPicture
     * swaps the two private reconstruction banks on every reference.
     * Keep both until EncFreeBuffers, even on a partial mapping failure. */
    if (d->IommuFile) {
        if (!d->Quarantined && !d->Running) EncCloseScatter(d);
    } else if (m->Queued && !d->Quarantined && !d->Running) {
        EncFreeBuffers(d);
    } else if (!d->Quarantined && !d->Running && d->PoolTimer &&
        (d->BufW > ENC_TEST_MAX_W || d->BufH > ENC_TEST_MAX_H) &&
        Align(m->Width,16u) == d->BufW && Align(m->Height,16u) == d->BufH &&
        m->Id[1] && !gone && EncGuardsIntact(d, TRUE)) {
        EncSavePool(d);
    } else if (!d->Quarantined) {
        const ULONG slots[] = { EncSrcAlt, EncBsAlt };
        for (ULONG j = 0; j < RTL_NUMBER_OF(slots); ++j) {
            const ULONG i = slots[j];
            EncFreeOne(d,&d->Bufs[i]);
        }
    }
    ObDereferenceObject(m->Process);
    RtlZeroMemory(m, sizeof(*m));
}

/* Prepare both slots before building user MDLs. An allocation failure can
 * then discard the entire pool without invalidating a published view. */
static NTSTATUS EncAllocateSlots(VE_ENC_DEVICE *d, ULONG w, ULONG h, ULONG count, BOOLEAN outputOnly, BOOLEAN jpegOnly)
{
    NTSTATUS status = EncEnsureBuffers(d, w, h, !outputOnly, jpegOnly);
    if (!NT_SUCCESS(status) || count == 1) return status;
    if (!outputOnly && !d->Bufs[EncSrcAlt].Va) {
        const ULONG luma = Align(w,16u) * Align(h,16u);
        status = EncAlloc(d, &d->Bufs[EncSrcAlt], luma + luma / 2u);
    }
    if (NT_SUCCESS(status) && !d->Bufs[EncBsAlt].Va)
        status = EncAlloc(d, &d->Bufs[EncBsAlt], d->Bufs[EncBs].Bytes);
    if (!NT_SUCCESS(status)) {
        EncFreeOne(d, &d->Bufs[EncSrcAlt]);
        EncFreeOne(d, &d->Bufs[EncBsAlt]);
    }
    return status;
}

/* The first P-picture stream allocates these. By then the pages are published
 * and can no longer move behind the IOMMU, so find out before that. */
static NTSTATUS EncAllocateReference(VE_ENC_DEVICE *d)
{
    static const ULONG slots[] = { EncRef, EncRefSide, EncAvcMvInfo };
    const ULONG sizes[] = { d->Bufs[EncRec].Bytes, d->Bufs[EncSide].Bytes,
                            SUNXI_VE_AVC_MV_INFO_BYTES(d->BufW, d->BufH) };
    for (ULONG i = 0; i < RTL_NUMBER_OF(slots); ++i) {
        ENC_BUF *b = &d->Bufs[slots[i]];
        if (b->Va) continue;
        NTSTATUS status = EncAlloc(d, b, sizes[i]);
        if (!NT_SUCCESS(status)) return status;
    }
    return STATUS_SUCCESS;
}

/* MapLock held. The provider was opened outside MapLock. Consume its
 * reference only if this request actually needs scattered pages. */
static NTSTATUS EncPrepareSlots(VE_ENC_DEVICE *d, ULONG w, ULONG h, ULONG count, BOOLEAN outputOnly,
                                BOOLEAN jpegOnly, ULONG mode, SUNXI_IOMMU_INTERFACE *iface, PFILE_OBJECT *owner)
{
    if (mode == EncContiguous || mode == EncFallback) {
        NTSTATUS status = EncAllocateSlots(d, w, h, count, outputOnly, jpegOnly);
        if (NT_SUCCESS(status) && mode == EncFallback && *owner && !jpegOnly && !d->Mapping.Queued &&
            w <= SUNXI_VE_ENC_GOP_MAX_WIDTH && h <= SUNXI_VE_ENC_GOP_MAX_HEIGHT)
            status = EncAllocateReference(d);
        if (status != STATUS_INSUFFICIENT_RESOURCES || mode != EncFallback || !*owner) return status;
        TraceLoggingWrite(SunxiTrace, "CedarVeEncFallback",
            TraceLoggingUInt32(w,"Width"), TraceLoggingUInt32(h,"Height"),
            TraceLoggingBoolean(outputOnly,"Texture"), TraceLoggingNTStatus(status,"Status"));
    } else if (!*owner) return STATUS_DEVICE_NOT_READY;
    EncFreeBuffers(d);
    EncDropSpare(d, "scatter");
    d->IommuFile = *owner;
    d->Iommu = *iface;
    d->ScatterStopped = mode == EncMapOnly;
    *owner = NULL;
    NTSTATUS status = EncAllocateSlots(d, w, h, count, outputOnly, jpegOnly);
    if (!NT_SUCCESS(status)) EncCloseScatter(d);
    return status;
}

static NTSTATUS EncMapLocked(VE_ENC_DEVICE *d, WDFREQUEST request, ULONG count, BOOLEAN outputOnly,
                            BOOLEAN jpegOnly, BOOLEAN queued, ULONG mode, SUNXI_IOMMU_INTERFACE *iface, PFILE_OBJECT *owner)
{
    SUNXI_VE_ENC_MAP_IN *in;
    SUNXI_VE_ENC_MAP_OUT *out;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) return status;
    const ULONG w = in->Width, h = in->Height;
    if (w < 16u || h < 16u || ((w | h) & 1u) ||
        w > SUNXI_VE_ENC_MAX_WIDTH || h > SUNXI_VE_ENC_MAX_HEIGHT) return STATUS_INVALID_PARAMETER;
    status = WdfRequestRetrieveOutputBuffer(request, count * sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) return status;
    if (!d->DmaEnabler || d->Quarantined) return STATUS_DEVICE_NOT_READY;
    if (queued && (w > ENC_TEST_MAX_W || h > ENC_TEST_MAX_H || !outputOnly || jpegOnly || count != 2))
        return STATUS_INVALID_PARAMETER;
    const ULONG ids = queued ? SUNXI_VE_ENC_QUEUE_PAGES + 1u : 1u;
    if (d->NextId > MAXULONGLONG - ids * count) return STATUS_INTEGER_OVERFLOW;
    ENC_MAPPING *m = &d->Mapping;
    EncCloseCopied(d);
    if (m->Process || d->Running || d->IommuFile) return STATUS_DEVICE_BUSY;
    d->ReferenceFile = NULL;
    if (mode == EncContiguous || mode == EncFallback) EncTakePool(d, w, h);
    if (!EncGuardsIntact(d, TRUE)) {
        d->Quarantined = TRUE;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* Only a fresh stream may discard a UHD pool. Resizing between P
     * pictures or while user mappings exist would invalidate live buffers. */
    if (w <= ENC_TEST_MAX_W && h <= ENC_TEST_MAX_H &&
        (d->BufW > ENC_TEST_MAX_W || d->BufH > ENC_TEST_MAX_H)) {
        EncFreeBuffers(d);
    } else if (outputOnly && d->Bufs[EncSrc].Va && !d->Bufs[EncRecUv].Va) {
        EncFreeOne(d,&d->Bufs[EncSrc]);
        EncFreeOne(d,&d->Bufs[EncSrcAlt]);
    }
    m->Queued = queued;
    status = EncPrepareSlots(d, w, h, count, outputOnly, jpegOnly, mode, iface, owner);
    if (!NT_SUCCESS(status)) {
        if (queued) EncFreeBuffers(d);
        m->Queued = FALSE;
        return status;
    }

    const ULONG stride = Align(w, 16u), luma = stride * Align(h, 16u);
    const ULONG bytes = luma + luma / 2u;
    m->Process = PsGetCurrentProcess();
    ObReferenceObject(m->Process);
    m->File = WdfRequestGetFileObject(request);
    m->OutputOnly = outputOnly;
    m->JpegOnly = jpegOnly;
    m->Width = w;
    m->Height = h;
    for (ULONG i = 0; i < count; ++i) {
        ENC_BUF *src = &d->Bufs[i ? EncSrcAlt : EncSrc];
        ENC_BUF *bs = &d->Bufs[i ? EncBsAlt : EncBs];
        if (!outputOnly) status = EncMapPages(&m->Input[i],src,Align(bytes,PAGE_SIZE),FALSE);
        if (NT_SUCCESS(status)) status = EncMapPages(&m->Stream[i],bs,bs->Bytes,TRUE);
        if (!NT_SUCCESS(status)) {
            TraceLoggingWrite(SunxiTrace,"CedarVeMapFailed",
                TraceLoggingUInt32(w,"Width"), TraceLoggingUInt32(h,"Height"),
                TraceLoggingBoolean(outputOnly,"Texture"), TraceLoggingUInt32(i,"Index"),
                TraceLoggingUInt32(d->Bufs[EncBs].Bytes,"StreamBytes"), TraceLoggingNTStatus(status,"Status"));
            EncUnmapLocked(d);
            return status;
        }
        RtlZeroMemory(&out[i],sizeof(*out));
        if (!outputOnly) {
            out[i].InputVa = (ULONG_PTR)m->Input[i].Va;
            out[i].Stride = stride;
            out[i].UvOffset = luma;
            out[i].InputBytes = bytes;
        }
        out[i].BitstreamVa = (ULONG_PTR)m->Stream[i].Va;
        out[i].BitstreamCapacity = bs->Bytes;
        out[i].MappingId = m->Id[i] = d->NextId + 1u;
        d->NextId += ids;
    }
    TraceLoggingWrite(SunxiTrace,"CedarVeMapBuffers",
        TraceLoggingBoolean(jpegOnly,"JpegOnly"),
        TraceLoggingUInt32(w,"Width"), TraceLoggingUInt32(h,"Height"),
        TraceLoggingBoolean(outputOnly,"Texture"), TraceLoggingUInt32(count,"Count"),
        TraceLoggingUInt32(d->Bufs[EncSrc].Bytes,"SourceBytes"),
        TraceLoggingUInt32(d->Bufs[EncBs].Bytes,"StreamBytes"));
    return STATUS_SUCCESS;
}

VOID EncInCaller(WDFDEVICE device, WDFREQUEST request)
{
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(request, &p);
    const ULONG code = p.Type == WdfRequestTypeDeviceControl ? p.Parameters.DeviceIoControl.IoControlCode : 0;
    const BOOLEAN jpeg = code == IOCTL_SUNXI_VE_ENC_JPEG_STREAM;
    const BOOLEAN queued = code == IOCTL_SUNXI_VE_ENC_AVC_QUEUE || code == IOCTL_SUNXI_VE_ENC_HEVC_QUEUE;
    const BOOLEAN outputOnly = queued || jpeg || code == IOCTL_SUNXI_VE_ENC_APP_STREAM || code == IOCTL_SUNXI_VE_ENC_HEVC_STREAM;
    const BOOLEAN jpegOnly = jpeg || code == IOCTL_SUNXI_VE_ENC_JPEG_PAIR;
    const BOOLEAN pair = outputOnly || jpegOnly || code == IOCTL_SUNXI_VE_ENC_MAP_PAIR;
    if (!pair && code != IOCTL_SUNXI_VE_ENC_MAP && code != IOCTL_SUNXI_VE_ENC_UNMAP) {
        NTSTATUS result = WdfDeviceEnqueueRequest(device, request);
        if (!NT_SUCCESS(result)) WdfRequestComplete(request, result);
        return;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || WdfRequestGetRequestorMode(request) != UserMode ||
        !WdfRequestGetFileObject(request) || IoGetRequestorProcess(WdfRequestWdmGetIrp(request)) != PsGetCurrentProcess()) {
        WdfRequestComplete(request, STATUS_ACCESS_DENIED);
        return;
    }
    VE_ENC_DEVICE *d = VeEncDev(device);
    NTSTATUS status = STATUS_ACCESS_DENIED;
    ULONG_PTR info = 0;
    ULONG mode = 0;
    ULONG quality = 0;
    if (jpeg) {
        SUNXI_VE_ENC_JPEG_MAP_IN *input;
        status = WdfRequestRetrieveInputBuffer(request,sizeof(*input),(PVOID *)&input,NULL);
        if (!NT_SUCCESS(status) || p.Parameters.DeviceIoControl.InputBufferLength != sizeof(*input) ||
            !input->Quality || input->Quality > 100u) {
            WdfRequestComplete(request,STATUS_INVALID_PARAMETER);
            return;
        }
        /* METHOD_BUFFERED shares this input with the two output slots. */
        quality = input->Quality;
    }
    /* Two UHD pictures and their references need 50 MB. Do not even look
     * for contiguous runs of that size when the pages may be scattered. */
    BOOLEAN uhd = FALSE;
    if (pair && !jpegOnly) {
        const SUNXI_VE_ENC_MAP_IN *dims;
        status = WdfRequestRetrieveInputBuffer(request,sizeof(*dims),(PVOID *)&dims,NULL);
        if (NT_SUCCESS(status)) uhd = dims->Width > ENC_TEST_MAX_W || dims->Height > ENC_TEST_MAX_H;
    }
    SUNXI_IOMMU_INTERFACE iface = {0};
    PFILE_OBJECT owner = NULL;
    if (pair) {
        WdfWaitLockAcquire(d->MapLock, NULL);
        status = d->Mapping.Process ? STATUS_DEVICE_BUSY : EncScatterRequest(&mode);
        WdfWaitLockRelease(d->MapLock);
        if (NT_SUCCESS(status) && mode) {
            status = VeOpenIommu(&iface, &owner);
            /* A missing optional provider must not break the WDF path. */
            if (!NT_SUCCESS(status) && mode == EncFallback) status = STATUS_SUCCESS;
            /* A GPU texture arrives by IOVA unless its pages happen to be
             * contiguous, which only the GPU driver knows. */
            else if (mode == EncFallback && (outputOnly || (!jpegOnly && uhd))) mode = EncScatter;
        }
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(request,status);
            return;
        }
    }
    WdfWaitLockAcquire(d->MapLock, NULL);
    if (pair || code == IOCTL_SUNXI_VE_ENC_MAP) {
        const ULONG count = pair ? 2 : 1;
        status = EncMapLocked(d, request, count, outputOnly, jpegOnly, queued, mode, &iface, &owner);
        if (NT_SUCCESS(status)) {
            d->Mapping.Hevc = code == IOCTL_SUNXI_VE_ENC_HEVC_STREAM || code == IOCTL_SUNXI_VE_ENC_HEVC_QUEUE;
            d->Mapping.JpegQuality = quality;
            info = count * sizeof(SUNXI_VE_ENC_MAP_OUT);
        }
    } else if (d->Mapping.File == WdfRequestGetFileObject(request) && d->Mapping.Process == PsGetCurrentProcess()) {
        EncUnmapLocked(d);
        status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(d->MapLock);
    if (owner) {
        if (iface.Header.InterfaceDereference) iface.Header.InterfaceDereference(iface.Header.Context);
        ObDereferenceObject(owner);
    }
    WdfRequestCompleteWithInformation(request, status, info);
}

VOID EncFileCleanup(WDFFILEOBJECT file)
{
    VE_ENC_DEVICE *d = VeEncDev(WdfFileObjectGetDevice(file));
    WdfWaitLockAcquire(d->MapLock, NULL);
    if (d->ReferenceFile == file) d->ReferenceFile = NULL;
    if (d->Mapping.File == file) EncUnmapLocked(d);
    EncCloseCopied(d);
    WdfWaitLockRelease(d->MapLock);
}

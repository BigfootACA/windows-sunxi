/* SPDX-License-Identifier: GPL-2.0-or-later */
/* VE2 encoder picture execution, test pattern generation and fault diagnostics. */
#include "ve_enc_internal.h"

/* Test pattern into the NV12 source (stride = ALIGN(w, 16)). */
static VOID EncFillPattern(VE_ENC_DEVICE *d, ULONG w, ULONG h, ULONG pattern)
{
    static const UCHAR barY[8] = { 235, 210, 170, 145, 106, 81, 41, 16 };
    static const UCHAR barU[8] = { 128, 16, 166, 54, 202, 90, 240, 128 };
    static const UCHAR barV[8] = { 128, 146, 16, 34, 222, 240, 110, 128 };
    const ULONG stride = Align(w, 16u);
    PUCHAR y = d->Bufs[EncSrc].Va;
    PUCHAR c = y + stride * Align(h, 16u);
    for (ULONG row = 0; row < h; row++) {
        for (ULONG x = 0; x < w; x++) {
            y[row * stride + x] = pattern == SUNXI_VE_ENC_PATTERN_BARS ? barY[x * 8u / w]
                                                                      : (UCHAR)(16u + x * 219u / w);
        }
    }
    for (ULONG row = 0; row < h / 2u; row++) {
        for (ULONG x = 0; x < w; x += 2u) {
            const ULONG bar = x * 8u / w;
            c[row * stride + x] = pattern == SUNXI_VE_ENC_PATTERN_BARS ? barU[bar] : 128u;
            c[row * stride + x + 1u] = pattern == SUNXI_VE_ENC_PATTERN_BARS ? barV[bar] : 128u;
        }
    }
}

/* Called from the sequential passive queue with the interrupt connected.
 * Drain pending DPCs on errors before reusing DoneEvent. */
static VOID EncDisarm(VE_ENC_DEVICE *d, const SUNXI_VE_HW_IO *io, BOOLEAN reset)
{
    WdfInterruptAcquireLock(d->Interrupt);
    EncWrite32(d, SUNXI_VE_AVC_INT_CTRL, 0u);
    if (d->Running) InterlockedOr(&d->IrqStatus, (LONG)SunxiVeEncAckIrq(io));
    d->Running = 0;
    if (reset) {
        SunxiVeEncResetTop(io);
        (void)SunxiVeEncAckIrq(io);
    }
    WdfInterruptReleaseLock(d->Interrupt);
    if (reset) KeFlushQueuedDpcs();
}

/* Observe which DMA surfaces changed while processing a reference
 * picture. Only sample when verbose ETW is requested. Keep picture data
 * and fingerprints private to the driver. */
typedef struct {
    ULONG Y, UV, Side;
} ENC_SURFACE_SAMPLE;

static ULONG EncSampleRegion(const ENC_BUF *buf, ULONG start, ULONG bytes)
{
    ULONG hash = 2166136261u;
    if (!buf->Va || start >= buf->Bytes || bytes > buf->Bytes - start) return 0;
    const volatile ULONG *words = (const volatile ULONG *)(buf->Va + start);
    for (ULONG i = 0; i < bytes / sizeof(ULONG); i += 16)
        hash = (hash ^ words[i]) * 16777619u;
    return hash;
}

static ENC_SURFACE_SAMPLE EncSurfaceSample(VE_ENC_DEVICE *d, BOOLEAN previous, ULONG y, ULONG uv, ULONG side)
{
    const ENC_BUF *picture = &d->Bufs[previous ? EncRef : EncRec];
    const ENC_BUF *aux = &d->Bufs[previous ? EncRefSide : EncSide];
    ENC_SURFACE_SAMPLE sample = {
        EncSampleRegion(picture, 0, y),
        EncSampleRegion(picture, y, uv),
        EncSampleRegion(aux, 0, side)
    };
    return sample;
}

static ULONG EncSurfaceChanges(ENC_SURFACE_SAMPLE before, ENC_SURFACE_SAMPLE after)
{
    return (before.Y != after.Y ? 1u : 0u) | (before.UV != after.UV ? 2u : 0u) |
           (before.Side != after.Side ? 4u : 0u);
}

/* Fault-only snapshot, after disarm but before the reset pulse. Limit
 * reads to known ISP/AVC registers. The VCU is not readable. */
static VOID EncTraceDmaFault(VE_ENC_DEVICE *d, const SUNXI_VE_ENC_PICTURE *picture)
{
    static const ULONG offsets[] = {
        SUNXI_VE_ISP_SRC_Y_ADDR, SUNXI_VE_ISP_SRC_C_ADDR, SUNXI_VE_ISP_SRC_CR_ADDR,
        SUNXI_VE_ISP_AUX0_ADDR, SUNXI_VE_ISP_AUX1_ADDR,
        SUNXI_VE_AVC_MV_INFO_ADDR, SUNXI_VE_AVC_REC_Y, SUNXI_VE_AVC_REC_C,
        SUNXI_VE_AVC_REF0_Y, SUNXI_VE_AVC_REF0_C, SUNXI_VE_AVC_REF1_Y, SUNXI_VE_AVC_REF1_C,
        SUNXI_VE_AVC_SIDE_B8, SUNXI_VE_AVC_SIDE_BC, SUNXI_VE_AVC_SIDE_C8,
        SUNXI_VE_AVC_LINE0, SUNXI_VE_AVC_LINE1, SUNXI_VE_AVC_BS_START, SUNXI_VE_AVC_BS_END
    };
    const ULONGLONG want[] = {
        picture->SrcY, picture->SrcC, 0, 0, 0, picture->MvInfo, picture->RecY, picture->RecC,
        picture->Predicted ? picture->RefY : picture->RecY,
        picture->Predicted ? picture->RefC : picture->RecC,
        picture->RecY, picture->RecC,
        picture->Predicted ? picture->RefSide : picture->Side, picture->Side, picture->Side,
        picture->Line0, picture->Line1, picture->BsStart, picture->BsEnd - 1u
    };
    C_ASSERT(RTL_NUMBER_OF(offsets) == RTL_NUMBER_OF(want));
    const ULONG me = EncRead32(d, SUNXI_VE_AVC_ME_PARA);
    TraceLoggingWrite(SunxiTrace, "CedarVeEncAvcFault",
        TraceLoggingHexUInt32(EncRead32(d, SUNXI_VE_AVC_RC_INIT), "RcInit"),
        TraceLoggingHexUInt32(me, "MePara"),
        TraceLoggingBoolean((me & SUNXI_VE_AVC_MV_INFO_DISABLE) != 0, "MvInfoDisabled"));
    for (ULONG i = 0; i < RTL_NUMBER_OF(offsets); ++i) {
        const ULONG shift = offsets[i] >= SUNXI_VE_ENC_AVC ? 8u : 0u;
        const ULONG value = EncRead32(d, offsets[i]);
        const ULONG expected = (ULONG)(want[i] >> shift);
        TraceLoggingWrite(SunxiTrace, "CedarVeEncDmaFault",
            TraceLoggingHexUInt32(offsets[i], "Register"),
            TraceLoggingUInt32(shift, "AddressShift"),
            TraceLoggingBoolean(want[i] != 0, "Programmed"),
            TraceLoggingHexUInt32(expected, "Expected"),
            TraceLoggingHexUInt32(value, "Actual"));
    }
}

NTSTATUS EncPicture(VE_ENC_DEVICE *d, WDFFILEOBJECT file, ULONG flags, const SUNXI_VE_ENC_TEST_IDR_IN *in,
                    const UCHAR *pixels, ULONG pitch, ULONG bytes, BOOLEAN high, BOOLEAN mapped, BOOLEAN alt,
                    SUNXI_VE_ENC_TEST_IDR_OUT *out, PUCHAR outData, size_t outDataBytes,
                    ULONGLONG gpuSource, BOOLEAN gpuIova, ULONG streamOffset)
{
    const BOOLEAN jpeg = (in->Flags & SUNXI_VE_ENC_TEST_JPEG) != 0 || (flags & SUNXI_VE_ENC_JPEG) != 0;
    if (mapped && d->Mapping.JpegOnly && !jpeg) return STATUS_INVALID_PARAMETER;
    if (jpeg) {
        const BOOLEAN pattern = !pixels && !mapped;
        if (!in->Qp || in->Cabac || high ||
            flags != (pattern ? 0u : SUNXI_VE_ENC_JPEG) ||
            in->Flags != (pattern ? SUNXI_VE_ENC_TEST_JPEG : 0u) ||
            (file && EncFileRate(file)->Divisor)) return STATUS_INVALID_PARAMETER;
        if (EncRead32(d,ENC_IP_VERSION) != 0x00e21320u) return STATUS_NOT_SUPPORTED;
    }
    if (in->Width < 16u || in->Height < 16u || ((in->Width | in->Height) & 1u) ||
        in->Width > (pixels || mapped ? SUNXI_VE_ENC_MAX_WIDTH : ENC_TEST_MAX_W) ||
        in->Height > (pixels || mapped ? SUNXI_VE_ENC_MAX_HEIGHT : ENC_TEST_MAX_H) ||
        in->Qp > (jpeg ? 100u : 51u) || in->Cabac > 1u || in->Pattern > SUNXI_VE_ENC_PATTERN_BARS ||
        (in->Flags & ~(SUNXI_VE_ENC_TEST_HEADERS_ONLY | SUNXI_VE_ENC_TEST_HEVC | SUNXI_VE_ENC_TEST_JPEG)) ||
        in->TimeoutMs > ENC_DEFAULT_TIMEOUT_MS)
        return STATUS_INVALID_PARAMETER;
    if (pixels && (pitch < in->Width || pitch > SUNXI_VE_ENC_MAX_STRIDE ||
                   bytes != pitch * (in->Height + in->Height / 2u))) return STATUS_INVALID_PARAMETER;

    const BOOLEAN hevc = (in->Flags & SUNXI_VE_ENC_TEST_HEVC) != 0 || (flags & SUNXI_VE_ENC_HEVC) != 0;
    if (hevc && (high || !in->Cabac ||
                 EncRead32(d,ENC_IP_VERSION) != 0x00e21320u)) return STATUS_NOT_SUPPORTED;
    const BOOLEAN predicted = (flags & SUNXI_VE_ENC_P_FRAME) != 0;
    const BOOLEAN sequence = (flags & SUNXI_VE_ENC_GOP_START) != 0 || predicted;
    const UCHAR profile = high ? SUNXI_VE_ENC_PROFILE_HIGH :
                          in->Cabac ? SUNXI_VE_ENC_PROFILE_MAIN : SUNXI_VE_ENC_PROFILE_BASELINE;
    if (sequence && (!file || (predicted && (flags & SUNXI_VE_ENC_GOP_START)))) return STATUS_INVALID_PARAMETER;
    /* Check before allocating reference surfaces or touching the engine.
     * High only changes the SPS: no 8x8 transform, the slices are those
     * of Main. */
    if (sequence && (in->Width > SUNXI_VE_ENC_GOP_MAX_WIDTH || in->Height > SUNXI_VE_ENC_GOP_MAX_HEIGHT ||
                     !in->Cabac)) return STATUS_NOT_SUPPORTED;
    const BOOLEAN sameStream = file && d->ReferenceFile == file && d->RefWidth == in->Width &&
        d->RefHeight == in->Height && d->RefHevc == hevc && d->RefProfile == profile && d->RefCabac == in->Cabac;
    if (predicted && (!sameStream || d->RefCount >= SUNXI_VE_ENC_GOP_MAX)) return STATUS_INVALID_DEVICE_STATE;
    d->ReferenceFile = NULL;
    if (d->Quarantined) return STATUS_DEVICE_HARDWARE_ERROR;
    if (d->IommuFile) {
        /* This is the power-managed queue. A map-only test or an open
         * handle surviving D0 exit must never submit IOVAs in bypass. */
        if (d->ScatterStopped || (!mapped && d->Mapping.Process) || d->Running) return STATUS_DEVICE_NOT_READY;
        if (gpuSource && !gpuIova) {
            NTSTATUS identity = d->Iommu.MapIdentity(d->Iommu.Header.Context,gpuSource,bytes);
            if (!NT_SUCCESS(identity)) return identity;
        }
        if (!d->Translated) {
            NTSTATUS enable = d->Iommu.SetTranslation(d->Iommu.Header.Context,SUNXI_IOMMU_MASTER_VE_ENC,TRUE);
            TraceLoggingWrite(SunxiTrace,"CedarVeEncTranslate",TraceLoggingNTStatus(enable,"Status"));
            if (!NT_SUCCESS(enable)) {
                /* A failed readback may leave the port enabled. Reassert
                 * bypass while the encoder is still powered and idle.
                 * If the provider cannot confirm that, pin the mappings. */
                d->ScatterStopped = TRUE;
                if (enable == STATUS_DEVICE_HARDWARE_ERROR) {
                    d->Translated = TRUE;
                    NTSTATUS rollback = EncStopTranslation(d);
                    TraceLoggingWrite(SunxiTrace, "CedarVeEncRollback", TraceLoggingNTStatus(rollback, "Status"));
                }
                return enable;
            }
            d->Translated = TRUE;
        }
    }
    /* The mapped API downsizes the pool when starting a new HD stream.
     * Do the same for buffered GOP starts, before reference allocation. */
    const BOOLEAN uhd = in->Width > ENC_TEST_MAX_W || in->Height > ENC_TEST_MAX_H;
    if (sequence && !uhd && d->Bufs[EncRecUv].Va) {
        if (d->Mapping.Process || predicted) return STATUS_INVALID_DEVICE_STATE;
        EncFreeBuffers(d);
    }
    if (!mapped && !gpuSource && !d->Mapping.Process)
        EncTakePool(d, in->Width, in->Height);
    NTSTATUS status = EncEnsureBuffers(d, in->Width, in->Height, gpuSource == 0,
                                       mapped ? d->Mapping.JpegOnly : jpeg);
    if (!NT_SUCCESS(status)) return status;
    uint64_t hevcWork[5] = {0};
    if (!hevc && !jpeg && !(in->Flags & SUNXI_VE_ENC_TEST_HEADERS_ONLY) && !d->Bufs[EncAvcMvInfo].Va) {
        status = EncAlloc(d, &d->Bufs[EncAvcMvInfo], SUNXI_VE_AVC_MV_INFO_BYTES(d->BufW, d->BufH));
        if (!NT_SUCCESS(status)) return status;
    }
    if (hevc) {
        /* Size for the current pool so a later larger picture fits.
         * EncEnsureBuffers drops the entire pool when growing to UHD. */
        uint32_t workBytes[5];
        if (!SunxiVeEncHevcWorkSizes(d->BufW,d->BufH,workBytes)) return STATUS_INVALID_PARAMETER;
        workBytes[3] = workBytes[1];
        workBytes[4] = SUNXI_VE_HEVC_CONTROL_BYTES(d->BufW,d->BufH);
        for (ULONG i=0;i<(sequence ? 5u : 3u);++i) {
            ENC_BUF *buf=&d->Bufs[EncHevc0+i];
            if (!buf->Va) {
                status=EncAlloc(d,buf,workBytes[i]);
                if (!NT_SUCCESS(status)) return status;
            }
            if (!predicted || i!=3u) RtlZeroMemory(buf->Va,buf->Bytes);
            hevcWork[i]=buf->Pa;
        }
    }
    if (sequence) {
        if (!d->Bufs[EncRef].Va) {
            status = EncAlloc(d,&d->Bufs[EncRef],d->Bufs[EncRec].Bytes);
            if (!NT_SUCCESS(status)) return status;
        }
        /* A UHD pool keeps luma and chroma apart, in both pictures. */
        if (d->Bufs[EncRecUv].Va && !d->Bufs[EncRefUv].Va) {
            status = EncAlloc(d,&d->Bufs[EncRefUv],d->Bufs[EncRecUv].Bytes);
            if (!NT_SUCCESS(status)) return status;
        }
        if (!d->Bufs[EncRefSide].Va) {
            status = EncAlloc(d,&d->Bufs[EncRefSide],d->Bufs[EncSide].Bytes);
            if (!NT_SUCCESS(status)) return status;
        }
    }
    const ULONG stride = Align(in->Width, 16u);
    const ULONG recH = Align(in->Height, 16u);
    const ULONG luma = stride * recH;
    const ULONG recY = SUNXI_VE_AVC_REC_Y_BYTES(stride, recH);
    const ULONG recUv = SUNXI_VE_AVC_REC_C_BYTES(stride, recH);
    const ULONG sideBytes = SUNXI_VE_AVC_SIDE_BYTES(stride, recH);
    ENC_BUF *uv = &d->Bufs[EncRecUv], *refUv = &d->Bufs[EncRefUv];
    const BOOLEAN split = uv->Va != NULL;
    /* Without a split, chroma follows luma in the same allocation. */
    const ULONG recBytes = split ? recY : recY + recUv;
    const ULONG recPages = Align(recBytes, PAGE_SIZE);
    const ULONG uvPages = split ? Align(recUv, PAGE_SIZE) : 0u;
    const ULONG sidePages = Align(sideBytes, PAGE_SIZE);
    if (!jpeg && (recPages > d->Bufs[EncRec].Bytes || uvPages > uv->Bytes || sidePages > d->Bufs[EncSide].Bytes ||
        (sequence && (recPages > d->Bufs[EncRef].Bytes || uvPages > refUv->Bytes ||
                      sidePages > d->Bufs[EncRefSide].Bytes))))
        return STATUS_INSUFFICIENT_RESOURCES;
    if (sequence && !predicted) {
        /* Clear the entire allocation on an ownership or format change.
         * Subsequent IDRs only need the active tiled planes and metadata,
         * even when a previous UHD encode grew the device's buffer pool. */
        RtlZeroMemory(d->Bufs[EncRec].Va, sameStream ? recPages : d->Bufs[EncRec].Bytes);
        RtlZeroMemory(d->Bufs[EncSide].Va, sameStream ? sidePages : d->Bufs[EncSide].Bytes);
        RtlZeroMemory(d->Bufs[EncRef].Va, sameStream ? recPages : d->Bufs[EncRef].Bytes);
        if (split) {
            RtlZeroMemory(uv->Va, sameStream ? uvPages : uv->Bytes);
            RtlZeroMemory(refUv->Va, sameStream ? uvPages : refUv->Bytes);
        }
        RtlZeroMemory(d->Bufs[EncRefSide].Va, sameStream ? sidePages : d->Bufs[EncRefSide].Bytes);
    }
    SUNXI_VE_HW_IO io = EncIo(d);
    ENC_BUF *src = &d->Bufs[alt ? EncSrcAlt : EncSrc], *bs = &d->Bufs[alt ? EncBsAlt : EncBs];
    /* Keep the allocation descriptor and its permanent guards unchanged.
     * Only this picture's bitstream base moves. The end stays fixed. */
    ENC_BUF window;
    PUCHAR gap = NULL;
    if (streamOffset) {
        if (!gpuSource || !mapped || !d->Mapping.Queued || (streamOffset & (PAGE_SIZE - 1u)) ||
            bs->Bytes < SUNXI_VE_ENC_QUEUE_TAIL || streamOffset > bs->Bytes - SUNXI_VE_ENC_QUEUE_TAIL)
            return STATUS_INVALID_PARAMETER;
        window = *bs;
        window.Va += streamOffset;
        window.Pa += streamOffset;
        window.Bytes -= streamOffset;
        bs = &window;
        gap = bs->Va - PAGE_SIZE;
        RtlFillMemory(gap,PAGE_SIZE,ENC_GUARD_FILL);
    }
    ENC_ACTIVE_GUARD guards[] = {
        {EncRec,recBytes,0}, {EncRef,recBytes,0},
        {EncSide,sideBytes,0}, {EncRefSide,sideBytes,0},
        {EncLine0,SUNXI_VE_AVC_LINE_BYTES(stride),0}, {EncLine1,SUNXI_VE_AVC_LINE_BYTES(stride),0},
        {EncAvcMvInfo,SUNXI_VE_AVC_MV_INFO_BYTES(in->Width,in->Height),0},
        {EncHevc1,0,0}, {EncHevc2,0,0}, {EncHevcPrev,0,0},
        {EncHevcControl,SUNXI_VE_HEVC_CONTROL_BYTES(in->Width,in->Height),0},
        {0}, {0}
    };
    /* The first six work areas are shared. AVC writes MB statistics
     * even on a GOP start. HEVC uses five different work areas instead. */
    ULONG guardCount=hevc ? (ULONG)RTL_NUMBER_OF(guards)-2u : 7u;
    ULONG checked=0;
    BOOLEAN guardsReady=FALSE;
    if (sequence && hevc) {
        uint32_t sizes[3];
        if (!SunxiVeEncHevcWorkSizes(in->Width,in->Height,sizes)) return STATUS_INVALID_PARAMETER;
        guards[6].Slot=EncHevc0;
        for (ULONG i=0;i<3;i++) guards[6+i].Offset=sizes[i];
        guards[9].Offset=sizes[1];
    }
    if (split) {
        for (ULONG i=0;i<2u;++i,++guardCount) {
            guards[guardCount].Slot=i ? EncRefUv : EncRecUv;
            guards[guardCount].Offset=recUv;
            guards[guardCount].Bytes=0;
        }
    }
    VE_ENC_RATE *rate = file && !jpeg ? EncFileRate(file) : NULL;
    const ULONG budget = rate && rate->Divisor && !(in->Flags & SUNXI_VE_ENC_TEST_HEADERS_ONLY)
        ? VeRateBudget(rate) : 0u;
    if (budget > bs->Bytes || (!mapped && budget > outDataBytes)) return STATUS_BUFFER_TOO_SMALL;
    /* Most of a constant-rate picture is free to vary. See ve_enc_rate.h. */
    const ULONG capacity = !mapped && outDataBytes < bs->Bytes ? (ULONG)outDataBytes : bs->Bytes;
    const ULONG limit = budget ? VeRateMax(rate, predicted != FALSE, capacity) : 0u;
    ULONG qp = budget ? VeRateQp(rate, predicted != FALSE, sequence != FALSE, hevc != FALSE, in->Width, in->Height)
                      : in->Qp;
    ULONG retries = 0;
    if (!gpuSource && !(in->Flags & SUNXI_VE_ENC_TEST_HEADERS_ONLY)) {
        if (!pixels) {
            if (!mapped) EncFillPattern(d, in->Width, in->Height, in->Pattern);
            pixels = src->Va;
            pitch = stride;
            bytes = luma + luma / 2u;
        }
        if (!SunxiVeEncPackNv12(src->Va, src->Bytes, pixels, bytes, in->Width, in->Height, pitch))
            return STATUS_INVALID_PARAMETER;
    }
    const BOOLEAN trace = TraceLoggingProviderEnabled(SunxiTrace, 5, 0);
    const BOOLEAN deep = (flags & SUNXI_VE_ENC_SCAN_RESERVE) != 0;
    /* Reading the uncached surfaces takes 26 ms at 1080p. */
    const BOOLEAN traceSurfaces = sequence && trace && deep && !split;
    if (!(in->Flags & SUNXI_VE_ENC_TEST_HEADERS_ONLY)) EncReport(d, VeClockBegin, in->Width, in->Height, 0);
retryPicture:
    guardsReady=FALSE;
    if (sequence && !EncActiveGuards(d,guards,guardCount,TRUE,deep,&checked)) {
        status=STATUS_INVALID_BUFFER_SIZE;
        goto fault;
    }
    guardsReady=sequence;
    KeMemoryBarrier();
    SunxiVeEncResetTop(&io);
    SUNXI_VE_ENC_PICTURE f;
    RtlZeroMemory(&f, sizeof(f));
    f.Seq.Width = in->Width;
    f.Seq.Height = in->Height;
    f.Seq.ProfileIdc = profile;
    f.Seq.LevelIdc = (in->Width > 1920u || in->Height > 1088u) ? 51u : 40u;
    f.Seq.InitQp = jpeg ? 0u : (uint8_t)qp;
    f.Seq.Cabac = in->Cabac != 0u;
    f.LumaStride = gpuSource ? pitch : stride;
    f.SrcY = gpuSource ? gpuSource : src->Pa;
    f.SrcC = f.SrcY + f.LumaStride * recH;
    f.RecY = d->Bufs[EncRec].Pa;
    f.RecC = split ? uv->Pa : f.RecY + recY;
    f.Side = d->Bufs[EncSide].Pa;
    f.KeepReference = sequence != FALSE;
    if (predicted) {
        f.Predicted = true;
        f.RefIsIntra = d->RefIntra != FALSE;
        f.FrameNum = (UCHAR)((d->RefNum+1u)&15u);
        if (hevc) f.HevcPoc = d->RefCount;
        f.RefY = d->Bufs[EncRef].Pa;
        f.RefC = split ? refUv->Pa : f.RefY + recY;
        f.RefSide = d->Bufs[EncRefSide].Pa;
    }
    f.Line0 = d->Bufs[EncLine0].Pa;
    f.Line1 = d->Bufs[EncLine1].Pa;
    if (!hevc && !jpeg) f.MvInfo = d->Bufs[EncAvcMvInfo].Pa;
    f.BsStart = bs->Pa;
    f.BsEnd = bs->Pa + bs->Bytes;

    /* Detect writes past the current picture inside a reusable larger
     * allocation. Never overwrite the permanent guard at the pool end. */
    const ULONG metaEnd = Align(sideBytes, 256u);
    const ULONG metaCheck = jpeg ? 0u : min(PAGE_SIZE, d->Bufs[EncSide].Bytes - metaEnd);
    PUCHAR metaGuard = metaCheck ? d->Bufs[EncSide].Va + metaEnd : NULL;
    if (trace && metaCheck && !sequence) {
        RtlFillMemory(metaGuard, metaCheck, ENC_GUARD_FILL);
        KeMemoryBarrier();
    }
    ENC_SURFACE_SAMPLE recBefore = {0}, refBefore = {0};
    if (traceSurfaces) {
        recBefore = EncSurfaceSample(d,FALSE,recY,recUv,sideBytes);
        refBefore = EncSurfaceSample(d,TRUE,recY,recUv,sideBytes);
    }
    UCHAR parameterSets[VE_ENC_PREFIX_MAX];
    ULONG headers=0;
    f.Timed=budget!=0;
    if (jpeg) {
        /* Program the tables outside the interrupt lock. Only the start
         * trigger must follow the transition to Running. */
        if (SunxiVeEncJpegPrepare(&io, &f, in->Qp)) headers = VE_JPEG_HEADER_BYTES;
    } else if (budget || (!predicted && rate && rate->Num && !rate->Bps)) {
        headers=hevc ? SunxiVeEncHevcPrefix(parameterSets,sizeof(parameterSets),in->Width,in->Height,150,rate,predicted!=FALSE) :
                       SunxiVeEncAvcPrefix(parameterSets,sizeof(parameterSets),&f.Seq,rate,predicted!=FALSE);
        if (!headers || (budget && headers>=budget)) return STATUS_BUFFER_TOO_SMALL;
        if (!hevc) headers=SunxiVeEncWritePrefix(&io,&f.Seq,f.BsStart,f.BsEnd,parameterSets,headers);
    } else if (!predicted) {
        headers=hevc ? SunxiVeEncHevcHeaders(parameterSets,sizeof(parameterSets),in->Width,in->Height,150) :
                       SunxiVeEncWriteHeaders(&io,&f.Seq,f.BsStart,f.BsEnd);
    }
    out->HeaderBytes = headers;
    if (((!predicted || budget) && !headers) || headers >= bs->Bytes) {
        status = STATUS_IO_DEVICE_ERROR;
        goto fault;
    }
    f.BsOffset = hevc || jpeg ? 0u : headers;
    ULONG total = headers;
    if (!(in->Flags & SUNXI_VE_ENC_TEST_HEADERS_ONLY)) {
        LARGE_INTEGER timeout, freq, t0 = KeQueryPerformanceCounter(NULL);
        KeClearEvent(&d->DoneEvent);
        WdfInterruptAcquireLock(d->Interrupt);
        d->IrqStatus = 0;
        d->Running = 1;
        BOOLEAN started;
        if (jpeg) {
            (void)SunxiVeEncAckIrq(&io);
            EncWrite32(d, SUNXI_VE_AVC_INT_CTRL, SUNXI_VE_AVC_INT_STATUS_MASK);
            EncWrite32(d, SUNXI_VE_AVC_TRIGGER, VE_JPEG_START);
            started = TRUE;
        } else {
            started = hevc ? SunxiVeEncHevcStart(&io,&f,hevcWork,parameterSets,headers) : SunxiVeEncStartPicture(&io, &f);
        }
        WdfInterruptReleaseLock(d->Interrupt);
        if (!started) {
            status = STATUS_INVALID_PARAMETER;
            goto fault;
        }
        timeout.QuadPart = -10000LL * (LONGLONG)(in->TimeoutMs ? in->TimeoutMs : ENC_DEFAULT_TIMEOUT_MS);
        status = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &timeout);
        LARGE_INTEGER t1 = KeQueryPerformanceCounter(&freq);
        EncDisarm(d, &io, FALSE);
        out->ElapsedUs += (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000LL / freq.QuadPart);
        out->IrqStatus = (ULONG)d->IrqStatus;
        out->AvcStatus = EncRead32(d, SUNXI_VE_AVC_INT_STATUS);
        out->LenBits = EncRead32(d, SUNXI_VE_AVC_BS_LEN_BITS);
        if (status != STATUS_SUCCESS || out->IrqStatus != ENC_STATUS_DONE ||
            !SunxiVeEncLengthValid(out->LenBits, headers, bs->Bytes)) {
            if (d->Translated && !gpuSource && !hevc && !jpeg && trace)
                EncTraceDmaFault(d, &f);
            status = status == STATUS_TIMEOUT ? STATUS_IO_TIMEOUT : STATUS_IO_DEVICE_ERROR;
            goto fault;
        }
        total = out->LenBits >> 3;
    }
    KeMemoryBarrier();
    if ((gap && RtlCompareMemory(gap,d->GuardPage,PAGE_SIZE) != PAGE_SIZE) ||
        !EncGuardsIntact(d, sequence || hevc) ||
        (sequence && !EncActiveGuards(d,guards,guardCount,FALSE,deep,&checked))) {
        d->Quarantined = TRUE;
        status = STATUS_DATA_ERROR;
        goto fault;
    }
    if (trace && !jpeg) {
        const ULONG clean = metaCheck ? (ULONG)RtlCompareMemory(metaGuard,d->GuardPage,metaCheck) : 0u;
        TraceLoggingWrite(SunxiTrace,"CedarVeMetadata",
            TraceLoggingUInt32(in->Width,"Width"), TraceLoggingUInt32(in->Height,"Height"),
            TraceLoggingUInt32(sideBytes,"Payload"), TraceLoggingUInt32(metaEnd,"Boundary"),
            TraceLoggingUInt32(metaCheck,"Checked"), TraceLoggingUInt32(clean,"Intact"));
    }
    if (traceSurfaces) {
        TraceLoggingWrite(SunxiTrace,"CedarVeActiveGuards",
            TraceLoggingUInt32(in->Width,"Width"),TraceLoggingUInt32(in->Height,"Height"),
            TraceLoggingBoolean(hevc,"Hevc"),TraceLoggingUInt32(guardCount,"Buffers"),
            TraceLoggingUInt32(checked,"Checked"));
        ENC_SURFACE_SAMPLE recAfter = EncSurfaceSample(d,FALSE,recY,recUv,sideBytes);
        ENC_SURFACE_SAMPLE refAfter = EncSurfaceSample(d,TRUE,recY,recUv,sideBytes);
        TraceLoggingWrite(SunxiTrace,"CedarVeSurfaces",
            TraceLoggingUInt32(predicted ? d->RefCount : 0u,"Position"),
            TraceLoggingUInt32(EncSurfaceChanges(recBefore,recAfter),"ReconstructionChanges"),
            TraceLoggingUInt32(EncSurfaceChanges(refBefore,refAfter),"ReferenceChanges"),
            TraceLoggingUInt32(EncSurfaceChanges(recAfter,refAfter),"DifferentPlanes"),
            TraceLoggingUInt32(total,"Bytes"));
    }
    /* At QP 51 a picture above the limit is late in a strict buffer model.
     * That is better than an error in the middle of a stream. */
    if (budget && total > limit && (qp < 51u || total > capacity)) {
        /* No swap, POC advancement or clock change until a picture fits.
         * Preserve the previous motion table and both reference planes. */
        if (qp == 51u) return STATUS_BUFFER_TOO_SMALL;
        qp = VeRateRetry(qp,total,limit,retries++);
        if (sequence) {
            RtlZeroMemory(d->Bufs[EncRec].Va,recPages);
            if (split) RtlZeroMemory(uv->Va,uvPages);
            RtlZeroMemory(d->Bufs[EncSide].Va,sidePages);
        }
        if (hevc) {
            for (ULONG i=0;i<(sequence ? 5u : 3u);++i) {
                ENC_BUF *buf=&d->Bufs[EncHevc0+i];
                if (!predicted || i!=3u) RtlZeroMemory(buf->Va,buf->Bytes);
            }
        }
        goto retryPicture;
    }
    if (jpeg) {
        total = SunxiVeEncJpegFinish(bs->Va, bs->Bytes, out->LenBits);
        if (!total) return STATUS_DATA_ERROR;
        KeMemoryBarrier();
    }
    if (predicted && !hevc && !SunxiVeEncFixPHeader((PUCHAR)bs->Va+headers,total-headers,f.FrameNum)) return STATUS_DATA_ERROR;
    if (budget) {
        const ULONG payload=total, least=VeRateMin(rate);
        if (total < least) {
            if (!VeRatePad(bs->Va,capacity,total,least,hevc!=FALSE)) return STATUS_BUFFER_TOO_SMALL;
            total=least;
        }
        VeRateCommit(rate,predicted!=FALSE,sequence!=FALSE,qp,payload,total);
        TraceLoggingWrite(SunxiTrace,"CedarVeCbr",
            TraceLoggingUInt32(payload,"Payload"),TraceLoggingUInt32(budget,"Budget"),
            TraceLoggingUInt32(limit,"Limit"),TraceLoggingInt64(rate->Debt,"Debt"),
            TraceLoggingUInt32(qp,"Qp"),TraceLoggingUInt32(retries,"Retries"));
    }
    if (!mapped) {
        if (total > outDataBytes) return STATUS_BUFFER_TOO_SMALL;
        if (hevc && (in->Flags & SUNXI_VE_ENC_TEST_HEADERS_ONLY))
            RtlCopyMemory(outData,parameterSets,headers);
        else RtlCopyMemory(outData,bs->Va,total);
    }
    if (sequence) {
        /* Only publish a reference after completion, intact guards and
         * successful delivery. Swap descriptors, never copy a surface. */
        ENC_BUF backup = d->Bufs[EncRec];
        d->Bufs[EncRec] = d->Bufs[EncRef];
        d->Bufs[EncRef] = backup;
        if (split) {
            backup = *uv;
            *uv = *refUv;
            *refUv = backup;
        }
        backup = d->Bufs[EncSide];
        d->Bufs[EncSide] = d->Bufs[EncRefSide];
        d->Bufs[EncRefSide] = backup;
        if (hevc) {
            backup = d->Bufs[EncHevc1];
            d->Bufs[EncHevc1] = d->Bufs[EncHevcPrev];
            d->Bufs[EncHevcPrev] = backup;
        }
        d->RefHevc = hevc;
        d->RefWidth = in->Width;
        d->RefHeight = in->Height;
        d->RefCabac = (BOOLEAN)in->Cabac;
        d->RefProfile = profile;
        d->RefNum = f.FrameNum;
        d->RefCount = predicted ? (UCHAR)(d->RefCount+1u) : (UCHAR)1;
        d->RefIntra = !predicted;
        d->ReferenceFile = file;
    }
    out->BitstreamBytes = total;
    if (total > headers) InterlockedIncrement(&d->Encoded);
    return STATUS_SUCCESS;

fault:
    EncDisarm(d, &io, TRUE);
    KeMemoryBarrier();
    /* An IRQ error can precede the normal post-DMA checks. Never inspect
     * a partially prepared guard list or replace the original error. */
    if (!d->Quarantined) {
        const BOOLEAN intact=EncGuardsIntact(d,TRUE);
        const BOOLEAN active=!guardsReady || EncActiveGuards(d,guards,guardCount,FALSE,deep,&checked);
        if (!intact || !active || status == STATUS_IO_TIMEOUT ||
            (gap && RtlCompareMemory(gap,d->GuardPage,PAGE_SIZE) != PAGE_SIZE)) d->Quarantined=TRUE;
    }
    TraceLoggingWrite(SunxiTrace,"CedarVePictureFault",
        TraceLoggingNTStatus(status,"Status"),
        TraceLoggingUInt32(in->Width,"Width"), TraceLoggingUInt32(in->Height,"Height"),
        TraceLoggingBoolean(hevc,"Hevc"),TraceLoggingBoolean(jpeg,"Jpeg"),
        TraceLoggingBoolean(predicted,"Predicted"),TraceLoggingBoolean(d->Quarantined,"Quarantined"),
        TraceLoggingUInt32(out->IrqStatus,"Irq"), TraceLoggingUInt32(out->LenBits,"LengthBits"));
    InterlockedIncrement(&d->Faults);
    EncError("encode failed %08lx irq %lx avc %lx bits %lu\n", status, out->IrqStatus, out->AvcStatus, out->LenBits);
    return status;
}

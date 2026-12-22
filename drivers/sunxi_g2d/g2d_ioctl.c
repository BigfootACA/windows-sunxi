/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_g2d: User-mode IOCTL dispatch and copy-in staging buffer management.
 */
#include "g2d_internal.h"

/*
 * The 4 MiB physically contiguous staging buffer of the copy-in ioctls, made
 * the first time one is used: at device start, under memory pressure, it
 * failed the whole device (Code 10, 0xC000009A) although the kernel interface
 * never needs it. The queue is sequential, so only one request is here.
 */
static BOOLEAN G2dEnsureStaging(G2D_DEVICE *d)
{
    if (d->DmaVa) return TRUE;
    if (!d->DmaEnabler) return FALSE;
    NTSTATUS status = WdfCommonBufferCreate(d->DmaEnabler, G2D_DMA_POOL_BYTES, WDF_NO_OBJECT_ATTRIBUTES, &d->CommonBuf);
    if (!NT_SUCCESS(status)) {
        d->CommonBuf = NULL;
        TraceLoggingWrite(SunxiTrace, "SunxiG2dStaging", TraceLoggingNTStatus(status, "Status"));
        return FALSE;
    }
    d->DmaPa = WdfCommonBufferGetAlignedLogicalAddress(d->CommonBuf);
    d->DmaVa = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(d->CommonBuf);
    RtlZeroMemory(d->DmaVa, G2D_DMA_POOL_BYTES);
    return TRUE;
}

VOID G2dIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    G2D_DEVICE *d = G2dDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->HardwareActive || d->Faulted) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    /* Every copy-in request stages through the common buffer, made on first use
     * (the kernel interface, which sunxi_gpu uses, takes addresses and needs none). */
    if (IoControlCode != IOCTL_SUNXI_G2D_QUERY && !G2dEnsureStaging(d)) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_SUNXI_G2D_QUERY: {
        SUNXI_G2D_QUERY_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            out->Version = d->IpVersion;
            out->MaxStagingBytes = G2D_STAGING_BYTES;
            out->Capabilities = SUNXI_G2D_CAP_FILL | SUNXI_G2D_CAP_BLIT | SUNXI_G2D_CAP_ROTATE |
                                SUNXI_G2D_CAP_BLEND | SUNXI_G2D_CAP_SCALE_CSC | SUNXI_G2D_CAP_VIDEO;
            out->JobsCompleted = (ULONG)InterlockedCompareExchange(&d->JobsCompleted, 0, 0);
            out->Timeouts = (ULONG)InterlockedCompareExchange(&d->Timeouts, 0, 0);
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_SUNXI_G2D_FILL: {
        SUNXI_G2D_FILL_REQ *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;

        ULONGLONG dstBytes = (ULONGLONG)req->Pitch * (ULONGLONG)req->Height;
        if (req->Width == 0u || req->Height == 0u || dstBytes == 0u ||
            dstBytes > G2D_STAGING_BYTES || dstBytes > OutputBufferLength) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)dstBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        InterlockedExchange(&d->CompletedMask, 0);
        KeClearEvent(&d->DoneEvent);

        SUNXI_G2D_FILL_DESC desc;
        RtlZeroMemory(&desc, sizeof(desc));
        desc.DstPhys = (uint64_t)(d->DmaPa.QuadPart + G2D_STAGING_BYTES);
        desc.Width = req->Width;
        desc.Height = req->Height;
        desc.DstPitch = req->Pitch;
        desc.Format = req->Format;
        desc.FillArgb = req->FillArgb;

        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        if (!G2dStartFill(d, &io, &desc)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = G2dWaitCompletion(d, 1u);
            if (NT_SUCCESS(status)) {
                KeMemoryBarrier();
                RtlCopyMemory(outBuf, d->DmaVa + G2D_STAGING_BYTES, (SIZE_T)dstBytes);
                info = (SIZE_T)dstBytes;
            }
        }
        KeReleaseMutex(&d->JobLock, FALSE);
        break;
    }

    case IOCTL_SUNXI_G2D_BLIT: {
        SUNXI_G2D_BLIT_REQ *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;

        ULONGLONG srcBytes = (ULONGLONG)req->SrcPitch * (ULONGLONG)req->Height;
        ULONGLONG dstBytes = (ULONGLONG)req->DstPitch * (ULONGLONG)req->Height;
        if (srcBytes == 0u || dstBytes == 0u || srcBytes > G2D_STAGING_BYTES ||
            dstBytes > G2D_STAGING_BYTES || req->SrcBytes < srcBytes ||
            sizeof(*req) + srcBytes > InputBufferLength || dstBytes > OutputBufferLength) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        BLIT_REQUEST vreq;
        RtlZeroMemory(&vreq, sizeof(vreq));
        vreq.src.backing = (const void *)1;
        vreq.src.bytes = srcBytes;
        vreq.src.width = req->Width;
        vreq.src.height = req->Height;
        vreq.src.stride = req->SrcPitch;
        vreq.src.format = req->Format;
        vreq.dst.backing = (const void *)2;
        vreq.dst.bytes = dstBytes;
        vreq.dst.width = req->Width;
        vreq.dst.height = req->Height;
        vreq.dst.stride = req->DstPitch;
        vreq.dst.format = req->Format;
        vreq.source.width = req->Width;
        vreq.source.height = req->Height;
        vreq.destination.width = req->Width;
        vreq.destination.height = req->Height;
        if (!BlitValidate(&vreq)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)dstBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        RtlCopyMemory(d->DmaVa, (const UCHAR *)req + sizeof(*req), (SIZE_T)srcBytes);
        KeMemoryBarrier();
        InterlockedExchange(&d->CompletedMask, 0);
        KeClearEvent(&d->DoneEvent);

        SUNXI_G2D_BLIT_DESC desc;
        RtlZeroMemory(&desc, sizeof(desc));
        desc.SrcPhys = (uint64_t)d->DmaPa.QuadPart;
        desc.DstPhys = (uint64_t)(d->DmaPa.QuadPart + G2D_STAGING_BYTES);
        desc.Width = req->Width;
        desc.Height = req->Height;
        desc.SrcPitch = req->SrcPitch;
        desc.DstPitch = req->DstPitch;
        desc.Format = req->Format;

        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        if (!G2dStartBlit(d, &io, &desc)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = G2dWaitCompletion(d, 1u);
            if (NT_SUCCESS(status)) {
                KeMemoryBarrier();
                RtlCopyMemory(outBuf, d->DmaVa + G2D_STAGING_BYTES, (SIZE_T)dstBytes);
                info = (SIZE_T)dstBytes;
            }
        }
        KeReleaseMutex(&d->JobLock, FALSE);
        break;
    }

    case IOCTL_SUNXI_G2D_ROTATE: {
        SUNXI_G2D_ROTATE_REQ *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;

        BOOLEAN swapDim = (req->Mode == SunxiG2dRot90 || req->Mode == SunxiG2dRot270);
        ULONG outH = swapDim ? req->SrcWidth : req->SrcHeight;
        ULONGLONG srcBytes = (ULONGLONG)req->SrcPitch * (ULONGLONG)req->SrcHeight;
        ULONGLONG dstBytes = (ULONGLONG)req->DstPitch * (ULONGLONG)outH;
        if (srcBytes == 0u || dstBytes == 0u || srcBytes > G2D_STAGING_BYTES ||
            dstBytes > G2D_STAGING_BYTES || req->SrcBytes < srcBytes ||
            sizeof(*req) + srcBytes > InputBufferLength || dstBytes > OutputBufferLength) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)dstBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        RtlCopyMemory(d->DmaVa, (const UCHAR *)req + sizeof(*req), (SIZE_T)srcBytes);
        KeMemoryBarrier();
        InterlockedExchange(&d->CompletedMask, 0);
        KeClearEvent(&d->DoneEvent);

        SUNXI_G2D_ROT_DESC desc;
        desc.SrcPhys = (uint64_t)d->DmaPa.QuadPart;
        desc.DstPhys = (uint64_t)(d->DmaPa.QuadPart + G2D_STAGING_BYTES);
        desc.SrcWidth = req->SrcWidth;
        desc.SrcHeight = req->SrcHeight;
        desc.SrcPitch = req->SrcPitch;
        desc.DstPitch = req->DstPitch;
        desc.Format = req->Format;
        desc.Mode = (SUNXI_G2D_ROT_MODE)req->Mode;

        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        if (!G2dStartRotate(d, &io, &desc)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = G2dWaitCompletion(d, 2u);
            if (NT_SUCCESS(status)) {
                KeMemoryBarrier();
                RtlCopyMemory(outBuf, d->DmaVa + G2D_STAGING_BYTES, (SIZE_T)dstBytes);
                info = (SIZE_T)dstBytes;
            }
        }
        KeReleaseMutex(&d->JobLock, FALSE);
        break;
    }

    case IOCTL_SUNXI_G2D_BLEND: {
        SUNXI_G2D_BLEND_REQ *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;

        ULONGLONG srcBytes = (ULONGLONG)req->SrcPitch * (ULONGLONG)req->Height;
        ULONGLONG bgBytes = (ULONGLONG)req->BgPitch * (ULONGLONG)req->Height;
        ULONGLONG dstBytes = (ULONGLONG)req->DstPitch * (ULONGLONG)req->Height;
        if (srcBytes == 0u || bgBytes == 0u || dstBytes == 0u ||
            srcBytes + bgBytes > G2D_STAGING_BYTES || dstBytes > G2D_STAGING_BYTES ||
            req->SrcBytes < srcBytes || req->BgBytes < bgBytes ||
            sizeof(*req) + srcBytes + bgBytes > InputBufferLength || dstBytes > OutputBufferLength) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)dstBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        RtlCopyMemory(d->DmaVa, (const UCHAR *)req + sizeof(*req), (SIZE_T)srcBytes);
        RtlCopyMemory(d->DmaVa + srcBytes, (const UCHAR *)req + sizeof(*req) + req->SrcBytes, (SIZE_T)bgBytes);
        KeMemoryBarrier();
        InterlockedExchange(&d->CompletedMask, 0);
        KeClearEvent(&d->DoneEvent);

        SUNXI_G2D_BLEND_DESC desc;
        RtlZeroMemory(&desc, sizeof(desc));
        desc.SrcPhys = (uint64_t)d->DmaPa.QuadPart;
        desc.BgPhys = (uint64_t)(d->DmaPa.QuadPart + srcBytes);
        desc.DstPhys = (uint64_t)(d->DmaPa.QuadPart + G2D_STAGING_BYTES);
        desc.Width = req->Width;
        desc.Height = req->Height;
        desc.SrcPitch = req->SrcPitch;
        desc.BgPitch = req->BgPitch;
        desc.DstPitch = req->DstPitch;
        desc.Format = req->Format;
        desc.Mode = (SUNXI_G2D_BLEND_MODE)req->Mode;
        desc.GlobalAlpha = (uint8_t)(req->GlobalAlpha & 0xFFu);
        desc.UseGlobalAlpha = (uint8_t)(req->UseGlobalAlpha & 0x3u);

        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        if (!G2dStartBlend(d, &io, &desc)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = G2dWaitCompletion(d, 1u);
            if (NT_SUCCESS(status)) {
                KeMemoryBarrier();
                RtlCopyMemory(outBuf, d->DmaVa + G2D_STAGING_BYTES, (SIZE_T)dstBytes);
                info = (SIZE_T)dstBytes;
            }
        }
        KeReleaseMutex(&d->JobLock, FALSE);
        break;
    }

    case IOCTL_SUNXI_G2D_SCALE_CSC: {
        SUNXI_G2D_SCALE_CSC_REQ *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;

        ULONGLONG inTotal = (ULONGLONG)req->SrcPlane0Bytes + (ULONGLONG)req->SrcPlane1Bytes;
        ULONGLONG dstBytes = (ULONGLONG)req->DstPitch0 * (ULONGLONG)req->DstHeight;
        if (req->SrcPlane0Bytes == 0u || inTotal > G2D_STAGING_BYTES ||
            dstBytes == 0u || dstBytes > G2D_STAGING_BYTES ||
            sizeof(*req) + inTotal > InputBufferLength || dstBytes > OutputBufferLength) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)dstBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        RtlCopyMemory(d->DmaVa, (const UCHAR *)req + sizeof(*req), (SIZE_T)inTotal);
        KeMemoryBarrier();
        InterlockedExchange(&d->CompletedMask, 0);
        KeClearEvent(&d->DoneEvent);

        SUNXI_G2D_SCALE_CSC_DESC desc;
        RtlZeroMemory(&desc, sizeof(desc));
        desc.SrcPhys0 = (uint64_t)d->DmaPa.QuadPart;
        desc.SrcPhys1 = req->SrcPlane1Bytes ? (uint64_t)(d->DmaPa.QuadPart + req->SrcPlane0Bytes) : 0ULL;
        desc.DstPhys0 = (uint64_t)(d->DmaPa.QuadPart + G2D_STAGING_BYTES);
        desc.SrcWidth = req->SrcWidth;
        desc.SrcHeight = req->SrcHeight;
        desc.DstWidth = req->DstWidth;
        desc.DstHeight = req->DstHeight;
        desc.SrcPitch0 = req->SrcPitch0;
        desc.SrcPitch1 = req->SrcPitch1;
        desc.DstPitch0 = req->DstPitch0;
        desc.SrcFormat = req->SrcFormat;
        desc.DstFormat = req->DstFormat;
        desc.Bt709 = (req->Bt709 != 0u);

        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        if (!G2dStartScaleCsc(d, &io, &desc)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = G2dWaitCompletion(d, 1u);
            if (NT_SUCCESS(status)) {
                KeMemoryBarrier();
                RtlCopyMemory(outBuf, d->DmaVa + G2D_STAGING_BYTES, (SIZE_T)dstBytes);
                info = (SIZE_T)dstBytes;
            }
        }
        KeReleaseMutex(&d->JobLock, FALSE);
        break;
    }

    case IOCTL_SUNXI_G2D_VIDEO: {
        SUNXI_G2D_VIDEO_REQ *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;

        ULONGLONG srcTotal = 0u, dstTotal = 0u;
        for (ULONG i = 0u; i < 3u; ++i) {
            srcTotal += req->Src.PlaneBytes[i];
            dstTotal += req->Dst.PlaneBytes[i];
        }
        if (srcTotal == 0u || srcTotal > G2D_STAGING_BYTES || dstTotal == 0u || dstTotal > G2D_STAGING_BYTES ||
            sizeof(*req) + srcTotal + dstTotal > InputBufferLength || dstTotal > OutputBufferLength) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)dstTotal, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        /* Plane 0 must hold Pitch x Height; a planar chroma plane its
         * Pitch x (subsampled) height, checked by the caller's tool. */
        if ((ULONGLONG)req->Src.Pitch[0] * req->Src.Height > req->Src.PlaneBytes[0] ||
            (ULONGLONG)req->Dst.Pitch[0] * req->Dst.Height > req->Dst.PlaneBytes[0]) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        const UCHAR *data = (const UCHAR *)req + sizeof(*req);
        RtlCopyMemory(d->DmaVa, data, (SIZE_T)srcTotal);
        RtlCopyMemory(d->DmaVa + G2D_STAGING_BYTES, data + srcTotal, (SIZE_T)dstTotal);
        KeMemoryBarrier();
        InterlockedExchange(&d->CompletedMask, 0);
        KeClearEvent(&d->DoneEvent);

        SUNXI_G2D_VIDEO_DESC desc;
        RtlZeroMemory(&desc, sizeof(desc));
        const SUNXI_G2D_VIDEO_SURFACE_REQ *rs[2] = { &req->Src, &req->Dst };
        SUNXI_G2D_VIDEO_SURFACE *ds[2] = { &desc.Src, &desc.Dst };
        for (ULONG k = 0u; k < 2u; ++k) {
            ULONGLONG off = k ? G2D_STAGING_BYTES : 0u;
            for (ULONG i = 0u; i < 3u; ++i) {
                ds[k]->Phys[i] = rs[k]->PlaneBytes[i] ? (uint64_t)(d->DmaPa.QuadPart + (LONGLONG)off) : 0u;
                ds[k]->Pitch[i] = rs[k]->Pitch[i];
                off += rs[k]->PlaneBytes[i];
            }
            ds[k]->Format = rs[k]->Format;
            ds[k]->Width = rs[k]->Width;
            ds[k]->Height = rs[k]->Height;
            ds[k]->X = rs[k]->X;
            ds[k]->Y = rs[k]->Y;
            ds[k]->W = rs[k]->W;
            ds[k]->H = rs[k]->H;
        }
        desc.ColorSpace = (SUNXI_G2D_COLOR_SPACE)req->ColorSpace;
        desc.Flags = req->Flags;

        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        if (!G2dStartVideo(d, &io, &desc)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = G2dWaitCompletion(d, 1u);
            if (NT_SUCCESS(status)) {
                KeMemoryBarrier();
                RtlCopyMemory(outBuf, d->DmaVa + G2D_STAGING_BYTES, (SIZE_T)dstTotal);
                info = (SIZE_T)dstTotal;
            }
        }
        KeReleaseMutex(&d->JobLock, FALSE);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ce_hw.h"
#include "ce_core.h"
#include "sunxi_crypto_ioctl.h"

#define CE_DMA_TIMEOUT_MS 2000

typedef struct _CE_DMA_MEM {
    SUNXI_CE_TASK_DESC Desc;
    UCHAR Pad0[64];
    UCHAR Key[64];
    UCHAR Iv[64];
    UCHAR CtrOut[64];
    UCHAR Digest[64];
    UCHAR Src[SUNXI_CE_MAX_IOCTL_DATA];
    UCHAR Dst[SUNXI_CE_MAX_IOCTL_DATA];
} CE_DMA_MEM;

typedef struct _CE_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    WDFCOMMONBUFFER DmaCommon;
    CE_DMA_MEM *DmaVa;
    PHYSICAL_ADDRESS DmaPa;
    PUCHAR Regs;
    SIZE_T RegBytes;
    ULONG HwVersion;
    KEVENT FlowDoneEvent;
    volatile LONG FlowError;
    BOOLEAN Quiesced;
} CE_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CE_DEVICE, CeDev)

static const SUNXI_VARIANT CeVariants[] = {
    { "allwinner,sunxi-ce", NULL }
};

static uint32_t CeMmioRead(void *ctx, uint32_t off)
{
    CE_DEVICE *d = (CE_DEVICE *)ctx;
    if (!d || !d->Regs || off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static void CeMmioWrite(void *ctx, uint32_t off, uint32_t val)
{
    CE_DEVICE *d = (CE_DEVICE *)ctx;
    if (!d || !d->Regs || off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

static SUNXI_CE_HW_IO MakeCeIo(CE_DEVICE *d)
{
    SUNXI_CE_HW_IO io = { d, CeMmioRead, CeMmioWrite };
    return io;
}

static uint64_t CePhysOf(const CE_DEVICE *d, const void *ptr)
{
    return (uint64_t)d->DmaPa.QuadPart + (uint64_t)((ULONG_PTR)ptr - (ULONG_PTR)d->DmaVa);
}

static EVT_WDF_INTERRUPT_ISR CeIsr;
static EVT_WDF_INTERRUPT_DPC CeDpc;

static BOOLEAN CeIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    CE_DEVICE *d = CeDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;
    uint32_t isr = CeMmioRead(d, SUNXI_CE_REG_ISR) & 0x0Fu;
    if (isr == 0u) return FALSE;

    SUNXI_CE_HW_IO io = MakeCeIo(d);
    uint32_t err = SunxiCeHwAckFlow(&io, 0u);
    InterlockedExchange(&d->FlowError, (LONG)err);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID CeDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    CE_DEVICE *d = CeDev(AssociatedObject);
    if (d) {
        KeSetEvent(&d->FlowDoneEvent, IO_NO_INCREMENT, FALSE);
    }
}

static NTSTATUS CeRunTaskAndWait(CE_DEVICE *d, uint32_t tlrType)
{
    KeClearEvent(&d->FlowDoneEvent);
    InterlockedExchange(&d->FlowError, 0);
    KeMemoryBarrier();

    SUNXI_CE_HW_IO io = MakeCeIo(d);
    SunxiCeHwSubmit(&io, 0u, CePhysOf(d, &d->DmaVa->Desc), tlrType);

    LARGE_INTEGER timeout;
    timeout.QuadPart = -(LONGLONG)CE_DMA_TIMEOUT_MS * 10000LL;
    NTSTATUS ws = KeWaitForSingleObject(&d->FlowDoneEvent, Executive, KernelMode, FALSE, &timeout);
    if (ws == STATUS_TIMEOUT) {
        SunxiCeHwQuiesce(&io);
        return STATUS_IO_TIMEOUT;
    }
    LONG err = InterlockedCompareExchange(&d->FlowError, 0, 0);
    return (err == 0) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL CeIoControl;

static VOID CeIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    CE_DEVICE *d = CeDev(WdfIoQueueGetDevice(Queue));
    if (!d || !d->Regs || !d->DmaVa) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T bytesOut = 0;

    switch (IoControlCode) {
    case IOCTL_SUNXI_CE_QUERY: {
        SUNXI_CE_QUERY_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            out->Version = 2u;
            out->HwVersion = d->HwVersion;
            out->Capabilities = SUNXI_CE_CAP_AES_CBC | SUNXI_CE_CAP_SHA256 | SUNXI_CE_CAP_TRNG |
                                SUNXI_CE_CAP_SHA1_384_512 | SUNXI_CE_CAP_HMAC_SHA256 |
                                SUNXI_CE_CAP_AES_ECB_CTR_XTS;
            out->MaxDataBytes = SUNXI_CE_MAX_IOCTL_DATA;
            bytesOut = sizeof(*out);
        }
        break;
    }
    case IOCTL_SUNXI_CE_TRNG: {
        if (OutputBufferLength == 0 || OutputBufferLength > SUNXI_CE_MAX_IOCTL_DATA) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, OutputBufferLength, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        uint32_t aligned = ((uint32_t)OutputBufferLength + 31u) & ~31u;
        if (aligned > SUNXI_CE_MAX_IOCTL_DATA) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        if (!SunxiCeBuildTrngDesc(&d->DmaVa->Desc, 0u, CePhysOf(d, d->DmaVa->Dst), aligned)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = CeRunTaskAndWait(d, SUNXI_CE_TLR_HASH_TYPE);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(outBuf, d->DmaVa->Dst, OutputBufferLength);
            bytesOut = OutputBufferLength;
        }
        RtlSecureZeroMemory(d->DmaVa->Dst, aligned);
        break;
    }
    case IOCTL_SUNXI_CE_SHA256: {
        if (InputBufferLength == 0 || InputBufferLength > SUNXI_CE_MAX_IOCTL_DATA || OutputBufferLength < 32) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        PVOID inBuf = NULL, outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, &inBuf, NULL);
        if (NT_SUCCESS(status)) status = WdfRequestRetrieveOutputBuffer(Request, 32, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        RtlCopyMemory(d->DmaVa->Src, inBuf, InputBufferLength);
        if (!SunxiCeBuildSha256Desc(&d->DmaVa->Desc, 0u, CePhysOf(d, d->DmaVa->Src),
                                    (uint32_t)InputBufferLength, CePhysOf(d, d->DmaVa->Digest))) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = CeRunTaskAndWait(d, SUNXI_CE_TLR_HASH_TYPE);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(outBuf, d->DmaVa->Digest, 32);
            bytesOut = 32;
        }
        RtlSecureZeroMemory(d->DmaVa->Src, InputBufferLength);
        RtlSecureZeroMemory(d->DmaVa->Digest, 32);
        break;
    }
    case IOCTL_SUNXI_CE_HASH: {
        if (InputBufferLength <= sizeof(SUNXI_CE_HASH_HEADER)) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        SUNXI_CE_HASH_HEADER *hdr = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, (PVOID *)&hdr, NULL);
        if (!NT_SUCCESS(status)) break;

        const uint32_t digestLen = SunxiCeHashDigestBytes(hdr->Method);
        const SIZE_T payloadBytes = InputBufferLength - sizeof(*hdr);
        if (digestLen == 0u || hdr->Method == SUNXI_CE_METHOD_HMAC_SHA256 ||
            hdr->DataBytes != payloadBytes || hdr->DataBytes == 0u ||
            hdr->DataBytes > SUNXI_CE_MAX_IOCTL_DATA || OutputBufferLength < digestLen) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, digestLen, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        RtlCopyMemory(d->DmaVa->Src, (const UCHAR *)(hdr + 1), hdr->DataBytes);
        if (!SunxiCeBuildHashDesc(&d->DmaVa->Desc, 0u, hdr->Method, CePhysOf(d, d->DmaVa->Src),
                                  hdr->DataBytes, CePhysOf(d, d->DmaVa->Digest))) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = CeRunTaskAndWait(d, SUNXI_CE_TLR_HASH_TYPE);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(outBuf, d->DmaVa->Digest, digestLen);
                bytesOut = digestLen;
            }
        }
        RtlSecureZeroMemory(d->DmaVa->Src, hdr->DataBytes);
        RtlSecureZeroMemory(d->DmaVa->Digest, digestLen);
        break;
    }
    case IOCTL_SUNXI_CE_HMAC_SHA256: {
        if (InputBufferLength <= sizeof(SUNXI_CE_HMAC_HEADER) || OutputBufferLength < 32) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        SUNXI_CE_HMAC_HEADER *hdr = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, (PVOID *)&hdr, NULL);
        if (NT_SUCCESS(status)) status = WdfRequestRetrieveOutputBuffer(Request, 32, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        const SIZE_T payloadBytes = InputBufferLength - sizeof(*hdr);
        if (hdr->KeyBytes == 0u || hdr->KeyBytes > 64u ||
            hdr->DataBytes != payloadBytes || hdr->DataBytes == 0u ||
            hdr->DataBytes > SUNXI_CE_MAX_IOCTL_DATA) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        RtlZeroMemory(d->DmaVa->Key, 64);
        RtlCopyMemory(d->DmaVa->Key, hdr->Key, hdr->KeyBytes);
        RtlCopyMemory(d->DmaVa->Src, (const UCHAR *)(hdr + 1), hdr->DataBytes);

        if (!SunxiCeBuildHmacSha256Desc(&d->DmaVa->Desc, 0u,
                                        CePhysOf(d, d->DmaVa->Key), hdr->KeyBytes,
                                        CePhysOf(d, d->DmaVa->Src), hdr->DataBytes,
                                        CePhysOf(d, d->DmaVa->Digest))) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = CeRunTaskAndWait(d, SUNXI_CE_TLR_HASH_TYPE);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(outBuf, d->DmaVa->Digest, 32);
                bytesOut = 32;
            }
        }
        RtlSecureZeroMemory(d->DmaVa->Key, 64);
        RtlSecureZeroMemory(d->DmaVa->Src, hdr->DataBytes);
        RtlSecureZeroMemory(d->DmaVa->Digest, 32);
        break;
    }
    case IOCTL_SUNXI_CE_AES_CBC: {
        if (InputBufferLength <= sizeof(SUNXI_CE_AES_CBC_HEADER)) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        SUNXI_CE_AES_CBC_HEADER *hdr = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, (PVOID *)&hdr, NULL);
        if (!NT_SUCCESS(status)) break;

        const SIZE_T payloadBytes = InputBufferLength - sizeof(*hdr);
        if (hdr->DataBytes != payloadBytes || hdr->DataBytes == 0u ||
            (hdr->DataBytes & 15u) != 0u || hdr->DataBytes > SUNXI_CE_MAX_IOCTL_DATA ||
            OutputBufferLength < hdr->DataBytes) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, hdr->DataBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        RtlCopyMemory(d->DmaVa->Key, hdr->Key, 32);
        RtlCopyMemory(d->DmaVa->Iv, hdr->Iv, 16);
        RtlCopyMemory(d->DmaVa->Src, (const UCHAR *)(hdr + 1), hdr->DataBytes);

        if (!SunxiCeBuildAesDesc(&d->DmaVa->Desc, 0u, hdr->Decrypt != 0u, TRUE,
                                 hdr->KeyBytes, CePhysOf(d, d->DmaVa->Key),
                                 CePhysOf(d, d->DmaVa->Iv), CePhysOf(d, d->DmaVa->Src),
                                 CePhysOf(d, d->DmaVa->Dst), hdr->DataBytes)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = CeRunTaskAndWait(d, SUNXI_CE_TLR_SYMM_TYPE);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(outBuf, d->DmaVa->Dst, hdr->DataBytes);
                bytesOut = hdr->DataBytes;
            }
        }
        RtlSecureZeroMemory(d->DmaVa->Key, 32);
        RtlSecureZeroMemory(d->DmaVa->Iv, 16);
        RtlSecureZeroMemory(d->DmaVa->Src, hdr->DataBytes);
        RtlSecureZeroMemory(d->DmaVa->Dst, hdr->DataBytes);
        break;
    }
    case IOCTL_SUNXI_CE_AES_CIPHER: {
        if (InputBufferLength <= sizeof(SUNXI_CE_AES_CIPHER_HEADER)) {
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        SUNXI_CE_AES_CIPHER_HEADER *hdr = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, (PVOID *)&hdr, NULL);
        if (!NT_SUCCESS(status)) break;

        const SIZE_T payloadBytes = InputBufferLength - sizeof(*hdr);
        if (hdr->DataBytes != payloadBytes || hdr->DataBytes == 0u ||
            (hdr->DataBytes & 15u) != 0u || hdr->DataBytes > SUNXI_CE_MAX_IOCTL_DATA ||
            hdr->KeyBytes > 64u || OutputBufferLength < hdr->DataBytes) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, hdr->DataBytes, &outBuf, NULL);
        if (!NT_SUCCESS(status)) break;

        RtlCopyMemory(d->DmaVa->Key, hdr->Key, hdr->KeyBytes);
        RtlCopyMemory(d->DmaVa->Iv, hdr->Iv, 16);
        RtlCopyMemory(d->DmaVa->Src, (const UCHAR *)(hdr + 1), hdr->DataBytes);

        uint64_t ctrOutPa = (hdr->Mode == SUNXI_CE_MODE_CTR) ? CePhysOf(d, d->DmaVa->CtrOut) : 0ULL;
        if (!SunxiCeBuildAesModeDesc(&d->DmaVa->Desc, 0u, hdr->Mode, hdr->Decrypt != 0u,
                                     hdr->KeyBytes, CePhysOf(d, d->DmaVa->Key),
                                     CePhysOf(d, d->DmaVa->Iv), ctrOutPa,
                                     CePhysOf(d, d->DmaVa->Src), CePhysOf(d, d->DmaVa->Dst),
                                     hdr->DataBytes)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = CeRunTaskAndWait(d, SUNXI_CE_TLR_SYMM_TYPE);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(outBuf, d->DmaVa->Dst, hdr->DataBytes);
                bytesOut = hdr->DataBytes;
            }
        }
        RtlSecureZeroMemory(d->DmaVa->Key, 64);
        RtlSecureZeroMemory(d->DmaVa->Iv, 16);
        RtlSecureZeroMemory(d->DmaVa->CtrOut, 16);
        RtlSecureZeroMemory(d->DmaVa->Src, hdr->DataBytes);
        RtlSecureZeroMemory(d->DmaVa->Dst, hdr->DataBytes);
        break;
    }
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesOut);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE CePrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE CeRelease;
static EVT_WDF_DEVICE_D0_EXIT CeD0Exit;

static NTSTATUS CePrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    CE_DEVICE *d = CeDev(Device);

    SUNXI_DSD dsd = NULL;
    const SUNXI_VARIANT *match = NULL;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(Device), &dsd);
    if (NT_SUCCESS(status)) {
        status = SunxiCheckInterface(dsd);
        if (NT_SUCCESS(status)) {
            status = SunxiMatchCompatible(dsd, CeVariants, RTL_NUMBER_OF(CeVariants), &match);
        }
        ExFreePool(dsd);
    }
    if (!NT_SUCCESS(status)) return status;

    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < SUNXI_CE_MMIO_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    SUNXI_CE_HW_IO io = MakeCeIo(d);
    SunxiCeHwQuiesce(&io);
    d->HwVersion = CeMmioRead(d, SUNXI_CE_REG_VER);

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, sizeof(CE_DMA_MEM));
    status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->DmaEnabler);
    if (NT_SUCCESS(status)) {
        status = WdfCommonBufferCreate(d->DmaEnabler, sizeof(CE_DMA_MEM), WDF_NO_OBJECT_ATTRIBUTES, &d->DmaCommon);
    }
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
        return status;
    }

    d->DmaVa = (CE_DMA_MEM *)WdfCommonBufferGetAlignedVirtualAddress(d->DmaCommon);
    d->DmaPa = WdfCommonBufferGetAlignedLogicalAddress(d->DmaCommon);
    RtlZeroMemory(d->DmaVa, sizeof(CE_DMA_MEM));
    return STATUS_SUCCESS;
}

static NTSTATUS CeD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    CE_DEVICE *d = CeDev(Device);
    if (d->Regs) {
        SUNXI_CE_HW_IO io = MakeCeIo(d);
        SunxiCeHwQuiesce(&io);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CeRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    CE_DEVICE *d = CeDev(Device);
    if (d->Regs) {
        SUNXI_CE_HW_IO io = MakeCeIo(d);
        SunxiCeHwQuiesce(&io);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    if (d->DmaCommon) { WdfObjectDelete(d->DmaCommon); d->DmaCommon = NULL; }
    if (d->DmaEnabler) { WdfObjectDelete(d->DmaEnabler); d->DmaEnabler = NULL; }
    d->DmaVa = NULL;
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD CeDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD CeUnload;

static NTSTATUS CeDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = CePrepare;
    pnp.EvtDeviceReleaseHardware = CeRelease;
    pnp.EvtDeviceD0Exit = CeD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, CE_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    CE_DEVICE *d = CeDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeEvent(&d->FlowDoneEvent, NotificationEvent, FALSE);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, CeIsr, CeDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = CeIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_CE, NULL);
}

static VOID CeUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, CeDeviceAdd);
    cfg.EvtDriverUnload = CeUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

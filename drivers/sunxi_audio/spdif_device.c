/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <windef.h>
#include <wdf.h>
#define NOBITMAP
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <acx.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "pcm_validate.h"

/* {F730A201-7300-4E12-8B02-557200000730} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_SPDIF,
    0xf730a201, 0x7300, 0x4e12, 0x8b, 0x02, 0x55, 0x72, 0x00, 0x00, 0x07, 0x30);

static const GUID SpdifRenderComponent =
    {0xf730a202, 0x7300, 0x4e12, {0x8b, 0x02, 0x55, 0x72, 0x00, 0x00, 0x07, 0x30}};

#define FILE_DEVICE_SUNXI_SPDIF       0x8026u
#define IOCTL_SUNXI_SPDIF_CONFIGURE   CTL_CODE(FILE_DEVICE_SUNXI_SPDIF, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_SPDIF_WRITE_PCM   CTL_CODE(FILE_DEVICE_SUNXI_SPDIF, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/* Allwinner OWA / SPDIF register offsets */
#define OWA_GEN_CTL                   0x00u
#define OWA_TXCFG                     0x04u
#define OWA_FCTL                      0x14u
#define OWA_FSTA                      0x18u
#define OWA_INT                       0x1Cu
#define OWA_TXFIFO                    0x20u
#define OWA_TXCH_STA0                 0x2Cu
#define OWA_TXCH_STA1                 0x30u
#define SPDIF_MAX_RT_BYTES            (512u * 1024u)

typedef struct _SPDIF_DEVICE {
    WDFDEVICE Device;
    ACXCIRCUIT Circuit;
    BOOLEAN CircuitPublished;
    PUCHAR Regs;
    SIZE_T RegBytes;
    KMUTEX Lock;
    ULONG Divider;
    BOOLEAN Configured;
} SPDIF_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPDIF_DEVICE, SpdifDev)

typedef struct _SPDIF_STREAM_CTX {
    SPDIF_DEVICE *Dev;
    PUCHAR RtBuf;
    PMDL RtMdl;
    SIZE_T RtBufBytes;
    ULONG PacketCount;
    ULONG PacketSize;
    ULONG ReadPos;
    ULONGLONG TotalBytes;
    ULONG SampleRateHz;
    ULONG ValidBits;
    ULONG FrameBytes;
    BOOLEAN Running;
    KTIMER PumpTimer;
    KDPC PumpDpc;
    KSPIN_LOCK PosLock;
} SPDIF_STREAM_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPDIF_STREAM_CTX, SpdifStreamCtx)

static ULONG SpdifRead32(SPDIF_DEVICE *d, ULONG off)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static VOID SpdifWrite32(SPDIF_DEVICE *d, ULONG off, ULONG val)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

static ULONG SpdifRateCsCode(ULONG rate)
{
    switch (rate) {
    case 44100u:  return 0x00u;
    case 48000u:  return 0x02u;
    case 96000u:  return 0x0Au;
    case 192000u: return 0x0Eu;
    default:      return 0x02u;
    }
}

static VOID SpdifHwConfigure(SPDIF_DEVICE *d, ULONG rate, ULONG validBits, ULONG div)
{
    SpdifWrite32(d, OWA_GEN_CTL, 0x02u); /* soft reset */
    SpdifWrite32(d, OWA_FCTL, (1u << 17) | (1u << 31) | (16u << 8));
    ULONG txRes = (validBits >= 24u) ? 2u : ((validBits >= 20u) ? 1u : 0u);
    SpdifWrite32(d, OWA_TXCFG, ((div - 1u) << 4) | (txRes << 2) | (1u << 1) | 1u);
    SpdifWrite32(d, OWA_TXCH_STA0, SpdifRateCsCode(rate) << 24);
    SpdifWrite32(d, OWA_TXCH_STA1, (validBits >= 24u) ? 0x0Bu : 0x02u);
    SpdifWrite32(d, OWA_GEN_CTL, 0x01u); /* global enable */
    d->Divider = div;
    d->Configured = TRUE;
}

static VOID SpdifPumpDpc(PKDPC dpc, PVOID ctx, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(arg1);
    UNREFERENCED_PARAMETER(arg2);
    SPDIF_STREAM_CTX *s = (SPDIF_STREAM_CTX *)ctx;
    if (!s || !s->Running || !s->RtBuf || !s->Dev || !s->Dev->Regs) return;

    ULONG empty = (SpdifRead32(s->Dev, OWA_FSTA) >> 8) & 0xFFu;
    if (empty == 0u) return;

    KIRQL oldIrql;
    KeAcquireSpinLock(&s->PosLock, &oldIrql);
    ULONG stepBytes = (s->ValidBits > 16u) ? 4u : 2u;
    for (ULONG i = 0; i < empty && s->RtBufBytes >= stepBytes; ++i) {
        ULONG word = 0u;
        if (stepBytes == 4u) {
            word = ((ULONG)s->RtBuf[s->ReadPos]) |
                   ((ULONG)s->RtBuf[(s->ReadPos + 1u) % (ULONG)s->RtBufBytes] << 8) |
                   ((ULONG)s->RtBuf[(s->ReadPos + 2u) % (ULONG)s->RtBufBytes] << 16) |
                   ((ULONG)s->RtBuf[(s->ReadPos + 3u) % (ULONG)s->RtBufBytes] << 24);
        } else {
            word = ((ULONG)s->RtBuf[s->ReadPos]) |
                   ((ULONG)s->RtBuf[(s->ReadPos + 1u) % (ULONG)s->RtBufBytes] << 8);
        }
        SpdifWrite32(s->Dev, OWA_TXFIFO, word);
        s->ReadPos = (s->ReadPos + stepBytes) % (ULONG)s->RtBufBytes;
        s->TotalBytes += stepBytes;
    }
    KeReleaseSpinLock(&s->PosLock, oldIrql);
}

/* --- ACX 1.1 Render Circuit --- */
static EVT_ACX_CIRCUIT_CREATE_STREAM SpdifCreateStream;
static EVT_ACX_STREAM_PREPARE_HARDWARE SpdifStreamPrepare;
static EVT_ACX_STREAM_RELEASE_HARDWARE SpdifStreamRelease;
static EVT_ACX_STREAM_RUN SpdifStreamRun;
static EVT_ACX_STREAM_PAUSE SpdifStreamPause;
static EVT_ACX_STREAM_ALLOCATE_RTPACKETS SpdifAllocRtPackets;
static EVT_ACX_STREAM_FREE_RTPACKETS SpdifFreeRtPackets;
static EVT_ACX_STREAM_GET_HW_LATENCY SpdifGetHwLatency;
static EVT_ACX_STREAM_GET_CURRENT_PACKET SpdifGetCurrentPacket;
static EVT_ACX_STREAM_GET_PRESENTATION_POSITION SpdifGetPresentationPosition;

static NTSTATUS SpdifAddPcmFormat(WDFDEVICE dev, ACXCIRCUIT circuit, ACXDATAFORMATLIST list,
    ULONG rate, USHORT containerBits, USHORT validBits)
{
    static const GUID pcmSub = { STATIC_KSDATAFORMAT_SUBTYPE_PCM };
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt;
    RtlZeroMemory(&fmt, sizeof(fmt));
    fmt.DataFormat.FormatSize = sizeof(fmt);
    fmt.DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    fmt.DataFormat.SubFormat = pcmSub;
    fmt.DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    fmt.DataFormat.SampleSize = (ULONG)((2u * containerBits) / 8u);
    fmt.WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.WaveFormatExt.Format.nChannels = 2u;
    fmt.WaveFormatExt.Format.nSamplesPerSec = rate;
    fmt.WaveFormatExt.Format.wBitsPerSample = containerBits;
    fmt.WaveFormatExt.Format.nBlockAlign = (WORD)((2u * containerBits) / 8u);
    fmt.WaveFormatExt.Format.nAvgBytesPerSec = rate * fmt.WaveFormatExt.Format.nBlockAlign;
    fmt.WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.WaveFormatExt.Samples.wValidBitsPerSample = validBits;
    fmt.WaveFormatExt.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    fmt.WaveFormatExt.SubFormat = pcmSub;

    ACX_DATAFORMAT_CONFIG cfg;
    ACX_DATAFORMAT_CONFIG_INIT_KS(&cfg, &fmt);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = circuit;
    ACXDATAFORMAT df = NULL;
    NTSTATUS status = AcxDataFormatCreate(dev, &attr, &cfg, &df);
    if (!NT_SUCCESS(status)) return status;
    return AcxDataFormatListAddDataFormat(list, df);
}

_Use_decl_annotations_
static NTSTATUS SpdifAllocRtPackets(ACXSTREAM stream, ULONG count, ULONG size, PACX_RTPACKET *packets)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    SIZE_T total = (SIZE_T)count * (SIZE_T)size;
    if (!s || !packets || count == 0u || size == 0u || total > SPDIF_MAX_RT_BYTES) {
        return STATUS_INVALID_PARAMETER;
    }
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, total, 'bpsS');
    if (!buf) return STATUS_INSUFFICIENT_RESOURCES;
    PMDL mdl = IoAllocateMdl(buf, (ULONG)total, FALSE, FALSE, NULL);
    if (!mdl) { ExFreePoolWithTag(buf, 'bpsS'); return STATUS_INSUFFICIENT_RESOURCES; }
    MmBuildMdlForNonPagedPool(mdl);

    PACX_RTPACKET arr = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * count, 'ppsS');
    if (!arr) { IoFreeMdl(mdl); ExFreePoolWithTag(buf, 'bpsS'); return STATUS_INSUFFICIENT_RESOURCES; }

    for (ULONG i = 0; i < count; ++i) {
        ACX_RTPACKET_INIT(&arr[i]);
        WDF_MEMORY_DESCRIPTOR_INIT_MDL(&arr[i].RtPacketBuffer, mdl, (ULONG)total);
        arr[i].RtPacketOffset = i * size;
        arr[i].RtPacketSize = size;
    }
    s->RtBuf = buf;
    s->RtMdl = mdl;
    s->RtBufBytes = total;
    s->PacketCount = count;
    s->PacketSize = size;
    s->ReadPos = 0u;
    s->TotalBytes = 0ULL;
    KeInitializeSpinLock(&s->PosLock);
    KeInitializeTimer(&s->PumpTimer);
    KeInitializeDpc(&s->PumpDpc, SpdifPumpDpc, s);
    *packets = arr;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID SpdifFreeRtPackets(ACXSTREAM stream, PACX_RTPACKET packets, ULONG count)
{
    UNREFERENCED_PARAMETER(count);
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (s) {
        s->Running = FALSE;
        KeCancelTimer(&s->PumpTimer);
        KeFlushQueuedDpcs();
        if (s->RtMdl) { IoFreeMdl(s->RtMdl); s->RtMdl = NULL; }
        if (s->RtBuf) { ExFreePoolWithTag(s->RtBuf, 'bpsS'); s->RtBuf = NULL; }
    }
    if (packets) ExFreePoolWithTag(packets, 'ppsS');
}

_Use_decl_annotations_
static NTSTATUS SpdifStreamPrepare(ACXSTREAM stream)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (!s || !s->Dev || !s->Dev->Regs) return STATUS_INVALID_DEVICE_STATE;
    SPDIF_PCM req = { 24576000u, s->SampleRateHz, 2u, s->ValidBits, (s->ValidBits > 16u ? 32u : 16u), 480u };
    uint32_t div = 1u;
    uint64_t frames = 0ULL;
    if (!SpdifValidate(&req, &div, &frames)) {
        div = 4u;
    }
    KeWaitForSingleObject(&s->Dev->Lock, Executive, KernelMode, FALSE, NULL);
    SpdifHwConfigure(s->Dev, s->SampleRateHz, s->ValidBits, div);
    KeReleaseMutex(&s->Dev->Lock, FALSE);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SpdifStreamRun(ACXSTREAM stream)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (!s || !s->Dev || !s->Dev->Regs) return STATUS_INVALID_DEVICE_STATE;
    s->Running = TRUE;
    LARGE_INTEGER due;
    due.QuadPart = -10000LL; /* 1 ms */
    KeSetTimerEx(&s->PumpTimer, due, 1, &s->PumpDpc);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SpdifStreamPause(ACXSTREAM stream)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (s) {
        s->Running = FALSE;
        KeCancelTimer(&s->PumpTimer);
        if (s->Dev && s->Dev->Regs) {
            SpdifWrite32(s->Dev, OWA_GEN_CTL, 0u);
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SpdifStreamRelease(ACXSTREAM stream)
{
    return SpdifStreamPause(stream);
}

_Use_decl_annotations_
static NTSTATUS SpdifGetHwLatency(ACXSTREAM stream, PULONG fifoSize, PULONG delay)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (fifoSize) *fifoSize = 64u * (s ? s->FrameBytes : 4u);
    if (delay) *delay = 0u;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SpdifGetCurrentPacket(ACXSTREAM stream, PULONG pkt)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (!s || !pkt) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->PosLock, &oldIrql);
    *pkt = (s->PacketSize > 0u) ? (s->ReadPos / s->PacketSize) : 0u;
    KeReleaseSpinLock(&s->PosLock, oldIrql);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SpdifGetPresentationPosition(ACXSTREAM stream, PULONGLONG posBlocks, PULONGLONG qpcOut)
{
    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    if (!s || !posBlocks || !qpcOut) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->PosLock, &oldIrql);
    ULONGLONG bytes = s->TotalBytes;
    KeReleaseSpinLock(&s->PosLock, oldIrql);
    *posBlocks = (s->FrameBytes > 0u) ? (bytes / s->FrameBytes) : 0ULL;
    *qpcOut = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SpdifCreateStream(WDFDEVICE dev, ACXCIRCUIT circuit, ACXPIN pin,
    PACXSTREAM_INIT init, ACXDATAFORMAT format, const GUID *mode, ACXOBJECTBAG args)
{
    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(mode);
    UNREFERENCED_PARAMETER(args);
    if (!format) return STATUS_INVALID_PARAMETER;

    ACX_STREAM_CALLBACKS cb;
    ACX_STREAM_CALLBACKS_INIT(&cb);
    cb.EvtAcxStreamPrepareHardware = SpdifStreamPrepare;
    cb.EvtAcxStreamReleaseHardware = SpdifStreamRelease;
    cb.EvtAcxStreamRun = SpdifStreamRun;
    cb.EvtAcxStreamPause = SpdifStreamPause;
    NTSTATUS status = AcxStreamInitAssignAcxStreamCallbacks(init, &cb);
    if (!NT_SUCCESS(status)) return status;

    ACX_RT_STREAM_CALLBACKS rt;
    ACX_RT_STREAM_CALLBACKS_INIT(&rt);
    rt.EvtAcxStreamAllocateRtPackets = SpdifAllocRtPackets;
    rt.EvtAcxStreamFreeRtPackets = SpdifFreeRtPackets;
    rt.EvtAcxStreamGetHwLatency = SpdifGetHwLatency;
    rt.EvtAcxStreamGetCurrentPacket = SpdifGetCurrentPacket;
    rt.EvtAcxStreamGetPresentationPosition = SpdifGetPresentationPosition;
    status = AcxStreamInitAssignAcxRtStreamCallbacks(init, &rt);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, SPDIF_STREAM_CTX);
    attr.ParentObject = circuit;
    ACXSTREAM stream = NULL;
    status = AcxRtStreamCreate(dev, circuit, &attr, &init, &stream);
    if (!NT_SUCCESS(status)) return status;

    SPDIF_STREAM_CTX *s = SpdifStreamCtx(stream);
    RtlZeroMemory(s, sizeof(*s));
    s->Dev = SpdifDev(dev);
    s->SampleRateHz = AcxDataFormatGetSampleRate(format);
    s->ValidBits = AcxDataFormatGetValidBitsPerSample(format);
    s->FrameBytes = AcxDataFormatGetBlockAlign(format);
    return STATUS_SUCCESS;
}

static NTSTATUS CreateSpdifCircuit(WDFDEVICE dev, ACXCIRCUIT *outCircuit)
{
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(dev);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;

    DECLARE_CONST_UNICODE_STRING(name, L"SunxiSpdifRender");
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    AcxCircuitInitSetComponentId(init, &SpdifRenderComponent);
    NTSTATUS status = AcxCircuitInitAssignName(init, &name);
    if (NT_SUCCESS(status)) status = AcxCircuitInitAssignAcxCreateStreamCallback(init, SpdifCreateStream);

    ACXCIRCUIT circuit = NULL;
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        status = AcxCircuitCreate(dev, &attr, &init, &circuit);
    }
    if (!NT_SUCCESS(status)) {
        if (init) AcxCircuitInitFree(init);
        return status;
    }

    ACXPIN pins[2] = { NULL, NULL };
    ACX_PIN_CONFIG pcfg;
    WDF_OBJECT_ATTRIBUTES pattr;

    ACX_PIN_CONFIG_INIT(&pcfg);
    pcfg.Type = AcxPinTypeSink;
    pcfg.Communication = AcxPinCommunicationSink;
    pcfg.Category = &KSCATEGORY_AUDIO;
    pcfg.MaxStreams = 1;
    pcfg.Id = 0u;
    WDF_OBJECT_ATTRIBUTES_INIT(&pattr);
    pattr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &pattr, &pcfg, &pins[0]);

    if (NT_SUCCESS(status)) {
        ACXDATAFORMATLIST dfl = AcxPinGetRawDataFormatList(pins[0]);
        if (!dfl) status = STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(status)) status = SpdifAddPcmFormat(dev, circuit, dfl, 48000u, 16u, 16u);
        if (NT_SUCCESS(status)) status = SpdifAddPcmFormat(dev, circuit, dfl, 48000u, 32u, 24u);
        if (NT_SUCCESS(status)) status = SpdifAddPcmFormat(dev, circuit, dfl, 44100u, 16u, 16u);
        if (NT_SUCCESS(status)) status = SpdifAddPcmFormat(dev, circuit, dfl, 96000u, 32u, 24u);
    }

    if (NT_SUCCESS(status)) {
        ACX_PIN_CONFIG_INIT(&pcfg);
        pcfg.Type = AcxPinTypeSource;
        pcfg.Communication = AcxPinCommunicationNone;
        pcfg.Category = &KSNODETYPE_SPDIF_INTERFACE;
        pcfg.Id = 1u;
        WDF_OBJECT_ATTRIBUTES_INIT(&pattr);
        pattr.ParentObject = circuit;
        status = AcxPinCreate(circuit, &pattr, &pcfg, &pins[1]);
    }
    if (NT_SUCCESS(status)) status = AcxCircuitAddPins(circuit, pins, RTL_NUMBER_OF(pins));
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }
    *outCircuit = circuit;
    return STATUS_SUCCESS;
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL SpdifIoControl;

static VOID SpdifIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    SPDIF_DEVICE *d = SpdifDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Regs) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_SUNXI_SPDIF_CONFIGURE: {
        SPDIF_PCM *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        uint32_t div = 0u;
        uint64_t frames = 0ULL;
        if (!SpdifValidate(req, &div, &frames)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        SpdifHwConfigure(d, req->rate, req->valid_bits, div);
        KeReleaseMutex(&d->Lock, FALSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_SPDIF_WRITE_PCM: {
        if (!d->Configured || InputBufferLength < sizeof(ULONG)) {
            status = d->Configured ? STATUS_INVALID_PARAMETER : STATUS_DEVICE_NOT_READY;
            break;
        }
        PULONG samples = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, (PVOID *)&samples, NULL);
        if (!NT_SUCCESS(status)) break;
        SIZE_T count = InputBufferLength / sizeof(ULONG);
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        for (SIZE_T i = 0; i < count; ++i) {
            for (ULONG wait = 0; wait < 200u; ++wait) {
                if ((SpdifRead32(d, OWA_FSTA) >> 8) & 0xFFu) break;
                KeStallExecutionProcessor(10);
            }
            SpdifWrite32(d, OWA_TXFIFO, samples[i]);
        }
        KeReleaseMutex(&d->Lock, FALSE);
        info = count * sizeof(ULONG);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE SpdifPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE SpdifRelease;
static EVT_WDF_DEVICE_D0_EXIT SpdifD0Exit;

static NTSTATUS SpdifPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    SPDIF_DEVICE *d = SpdifDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < 0x40u) return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;
    SpdifWrite32(d, OWA_GEN_CTL, 0u);

    NTSTATUS status = CreateSpdifCircuit(Device, &d->Circuit);
    if (NT_SUCCESS(status)) {
        status = AcxDeviceAddCircuit(Device, d->Circuit);
        if (NT_SUCCESS(status)) d->CircuitPublished = TRUE;
    }
    if (!NT_SUCCESS(status)) {
        if (d->Circuit) { WdfObjectDelete(d->Circuit); d->Circuit = NULL; }
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    return status;
}

static NTSTATUS SpdifD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    SPDIF_DEVICE *d = SpdifDev(Device);
    if (d->Regs) SpdifWrite32(d, OWA_GEN_CTL, 0u);
    return STATUS_SUCCESS;
}

static NTSTATUS SpdifRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    SPDIF_DEVICE *d = SpdifDev(Device);
    if (d->Regs) SpdifWrite32(d, OWA_GEN_CTL, 0u);
    if (d->Circuit) {
        if (d->CircuitPublished) {
            (void)AcxDeviceRemoveCircuit(Device, d->Circuit);
            d->CircuitPublished = FALSE;
        }
        WdfObjectDelete(d->Circuit);
        d->Circuit = NULL;
    }
    if (d->Regs) {
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS SunxiAudioSpdifAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    ACX_DEVICEINIT_CONFIG acxInit;
    ACX_DEVICEINIT_CONFIG_INIT(&acxInit);
    NTSTATUS status = AcxDeviceInitInitialize(Init, &acxInit);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = SpdifPrepare;
    pnp.EvtDeviceReleaseHardware = SpdifRelease;
    pnp.EvtDeviceD0Exit = SpdifD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, SPDIF_DEVICE);
    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    SPDIF_DEVICE *d = SpdifDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeMutex(&d->Lock, 0);

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = SpdifIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    ACX_DEVICE_CONFIG acx;
    ACX_DEVICE_CONFIG_INIT(&acx);
    status = AcxDeviceInitialize(device, &acx);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_SPDIF, NULL);
}

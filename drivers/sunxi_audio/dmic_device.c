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
#include "dmic_format.h"

/* {F720A101-7200-4E12-8B01-557200000720} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_DMIC,
    0xf720a101, 0x7200, 0x4e12, 0x8b, 0x01, 0x55, 0x72, 0x00, 0x00, 0x07, 0x20);

static const GUID DmicCaptureComponent =
    {0xf720a102, 0x7200, 0x4e12, {0x8b, 0x01, 0x55, 0x72, 0x00, 0x00, 0x07, 0x20}};

#define FILE_DEVICE_SUNXI_DMIC       0x8025u
#define IOCTL_SUNXI_DMIC_CONFIGURE   CTL_CODE(FILE_DEVICE_SUNXI_DMIC, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_DMIC_READ_PCM    CTL_CODE(FILE_DEVICE_SUNXI_DMIC, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_DMIC_STOP        CTL_CODE(FILE_DEVICE_SUNXI_DMIC, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/* Allwinner DMIC register offsets */
#define DMIC_EN                      0x00u
#define DMIC_SR                      0x04u
#define DMIC_CTR                     0x08u
#define DMIC_DATA                    0x10u
#define DMIC_INTC                    0x14u
#define DMIC_INTS                    0x18u
#define DMIC_RXFIFO_CTR              0x1Cu
#define DMIC_RXFIFO_STA              0x20u
#define DMIC_CH_NUM                  0x24u
#define DMIC_CH_MAP                  0x28u
#define DMIC_RING_SAMPLES            4096u
#define DMIC_MAX_RT_BYTES            (512u * 1024u)

typedef struct _DMIC_STREAM_CTX DMIC_STREAM_CTX;

typedef struct _DMIC_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    ACXCIRCUIT Circuit;
    BOOLEAN CircuitPublished;
    PUCHAR Regs;
    SIZE_T RegBytes;
    KSPIN_LOCK Lock;
    ULONG Ring[DMIC_RING_SAMPLES];
    ULONG RingHead;
    ULONG RingTail;
    SUNXI_DMIC_FORMAT Format;
    BOOLEAN Running;
    DMIC_STREAM_CTX *ActiveStream;
} DMIC_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DMIC_DEVICE, DmicDev)

struct _DMIC_STREAM_CTX {
    DMIC_DEVICE *Dev;
    PUCHAR RtBuf;
    PMDL RtMdl;
    SIZE_T RtBufBytes;
    ULONG PacketCount;
    ULONG PacketSize;
    ULONG WritePos;
    ULONGLONG TotalBytes;
    ULONG SampleRateHz;
    ULONG Channels;
    ULONG FrameBytes;
    BOOLEAN Running;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DMIC_STREAM_CTX, DmicStreamCtx)

static ULONG DmicRead32(DMIC_DEVICE *d, ULONG off)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static VOID DmicWrite32(DMIC_DEVICE *d, ULONG off, ULONG val)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

static VOID DmicHwStart(DMIC_DEVICE *d, const SUNXI_DMIC_FORMAT *fmt)
{
    DmicWrite32(d, DMIC_EN, 0u);
    DmicWrite32(d, DMIC_RXFIFO_CTR, (1u << 31) | (16u << 4));
    DmicWrite32(d, DMIC_SR, fmt->RateField);
    DmicWrite32(d, DMIC_CTR, fmt->HighOversample ? 0x01u : 0x00u);
    DmicWrite32(d, DMIC_CH_NUM, fmt->ChannelField);
    DmicWrite32(d, DMIC_CH_MAP, fmt->ChannelMap);
    DmicWrite32(d, DMIC_INTC, 0x01u);
    DmicWrite32(d, DMIC_EN, (1u << 8) | fmt->EnabledMask);
    d->Format = *fmt;
    d->Running = TRUE;
}

static VOID DmicHwStop(DMIC_DEVICE *d)
{
    DmicWrite32(d, DMIC_INTC, 0u);
    DmicWrite32(d, DMIC_EN, 0u);
    d->Running = FALSE;
}

static EVT_WDF_INTERRUPT_ISR DmicIsr;
static EVT_WDF_INTERRUPT_DPC DmicDpc;

static BOOLEAN DmicIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    DMIC_DEVICE *d = DmicDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;
    ULONG ints = DmicRead32(d, DMIC_INTS);
    if ((ints & 0x03u) == 0u) return FALSE;

    DmicWrite32(d, DMIC_INTS, ints & 0x03u);
    ULONG avail = DmicRead32(d, DMIC_RXFIFO_STA) & 0xFFu;
    KeAcquireSpinLockAtDpcLevel(&d->Lock);
    while (avail-- > 0u) {
        ULONG sample = DmicRead32(d, DMIC_DATA);
        ULONG next = (d->RingHead + 1u) & (DMIC_RING_SAMPLES - 1u);
        if (next != d->RingTail) {
            d->Ring[d->RingHead] = sample;
            d->RingHead = next;
        }
    }
    KeReleaseSpinLockFromDpcLevel(&d->Lock);
    if (d->ActiveStream) {
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID DmicDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    DMIC_DEVICE *d = DmicDev(AssociatedObject);
    if (!d) return;

    KIRQL oldIrql;
    KeAcquireSpinLock(&d->Lock, &oldIrql);
    DMIC_STREAM_CTX *s = d->ActiveStream;
    if (s && s->Running && s->RtBuf && s->RtBufBytes >= sizeof(SHORT)) {
        while (d->RingTail != d->RingHead) {
            ULONG sample = d->Ring[d->RingTail];
            d->RingTail = (d->RingTail + 1u) & (DMIC_RING_SAMPLES - 1u);
            SHORT pcm16 = (SHORT)(sample & 0xFFFFu);
            s->RtBuf[s->WritePos] = (UCHAR)(pcm16 & 0xFFu);
            s->WritePos = (s->WritePos + 1u) % (ULONG)s->RtBufBytes;
            s->RtBuf[s->WritePos] = (UCHAR)((pcm16 >> 8) & 0xFFu);
            s->WritePos = (s->WritePos + 1u) % (ULONG)s->RtBufBytes;
            s->TotalBytes += 2ULL;
        }
    }
    KeReleaseSpinLock(&d->Lock, oldIrql);
}

/* --- ACX 1.1 Capture Circuit --- */
static EVT_ACX_CIRCUIT_CREATE_STREAM DmicCreateStream;
static EVT_ACX_STREAM_PREPARE_HARDWARE DmicStreamPrepare;
static EVT_ACX_STREAM_RELEASE_HARDWARE DmicStreamRelease;
static EVT_ACX_STREAM_RUN DmicStreamRun;
static EVT_ACX_STREAM_PAUSE DmicStreamPause;
static EVT_ACX_STREAM_ALLOCATE_RTPACKETS DmicAllocRtPackets;
static EVT_ACX_STREAM_FREE_RTPACKETS DmicFreeRtPackets;
static EVT_ACX_STREAM_GET_HW_LATENCY DmicGetHwLatency;
static EVT_ACX_STREAM_GET_CURRENT_PACKET DmicGetCurrentPacket;
static EVT_ACX_STREAM_GET_PRESENTATION_POSITION DmicGetPresentationPosition;

static NTSTATUS DmicAddPcmFormat(WDFDEVICE dev, ACXCIRCUIT circuit, ACXDATAFORMATLIST list, ULONG rate, USHORT ch)
{
    static const GUID pcmSub = { STATIC_KSDATAFORMAT_SUBTYPE_PCM };
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt;
    RtlZeroMemory(&fmt, sizeof(fmt));
    fmt.DataFormat.FormatSize = sizeof(fmt);
    fmt.DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    fmt.DataFormat.SubFormat = pcmSub;
    fmt.DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    fmt.DataFormat.SampleSize = (ULONG)(ch * 2u);
    fmt.WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.WaveFormatExt.Format.nChannels = ch;
    fmt.WaveFormatExt.Format.nSamplesPerSec = rate;
    fmt.WaveFormatExt.Format.wBitsPerSample = 16u;
    fmt.WaveFormatExt.Format.nBlockAlign = (WORD)(ch * 2u);
    fmt.WaveFormatExt.Format.nAvgBytesPerSec = rate * fmt.WaveFormatExt.Format.nBlockAlign;
    fmt.WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.WaveFormatExt.Samples.wValidBitsPerSample = 16u;
    fmt.WaveFormatExt.dwChannelMask = (ch == 1u) ? SPEAKER_FRONT_CENTER : KSAUDIO_SPEAKER_STEREO;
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
static NTSTATUS DmicAllocRtPackets(ACXSTREAM stream, ULONG count, ULONG size, PACX_RTPACKET *packets)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    SIZE_T total = (SIZE_T)count * (SIZE_T)size;
    if (!s || !packets || count == 0u || size == 0u || total > DMIC_MAX_RT_BYTES) {
        return STATUS_INVALID_PARAMETER;
    }
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, total, 'bmdS');
    if (!buf) return STATUS_INSUFFICIENT_RESOURCES;
    PMDL mdl = IoAllocateMdl(buf, (ULONG)total, FALSE, FALSE, NULL);
    if (!mdl) { ExFreePoolWithTag(buf, 'bmdS'); return STATUS_INSUFFICIENT_RESOURCES; }
    MmBuildMdlForNonPagedPool(mdl);

    PACX_RTPACKET arr = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * count, 'pmdS');
    if (!arr) { IoFreeMdl(mdl); ExFreePoolWithTag(buf, 'bmdS'); return STATUS_INSUFFICIENT_RESOURCES; }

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
    s->WritePos = 0u;
    s->TotalBytes = 0ULL;
    *packets = arr;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID DmicFreeRtPackets(ACXSTREAM stream, PACX_RTPACKET packets, ULONG count)
{
    UNREFERENCED_PARAMETER(count);
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (s) {
        if (s->Dev) {
            KIRQL oldIrql;
            KeAcquireSpinLock(&s->Dev->Lock, &oldIrql);
            if (s->Dev->ActiveStream == s) s->Dev->ActiveStream = NULL;
            s->Running = FALSE;
            KeReleaseSpinLock(&s->Dev->Lock, oldIrql);
        }
        if (s->RtMdl) { IoFreeMdl(s->RtMdl); s->RtMdl = NULL; }
        if (s->RtBuf) { ExFreePoolWithTag(s->RtBuf, 'bmdS'); s->RtBuf = NULL; }
    }
    if (packets) ExFreePoolWithTag(packets, 'pmdS');
}

_Use_decl_annotations_
static NTSTATUS DmicStreamPrepare(ACXSTREAM stream)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (!s || !s->Dev || !s->Dev->Regs) return STATUS_INVALID_DEVICE_STATE;
    SUNXI_DMIC_FORMAT_REQUEST req = { s->SampleRateHz, s->Channels, 16u };
    SUNXI_DMIC_FORMAT fmt;
    if (SunxiDmicValidateFormat(&req, &fmt) != SunxiDmicValid) return STATUS_NOT_SUPPORTED;
    s->Dev->Format = fmt;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS DmicStreamRun(ACXSTREAM stream)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (!s || !s->Dev || !s->Dev->Regs) return STATUS_INVALID_DEVICE_STATE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->Dev->Lock, &oldIrql);
    s->Dev->RingHead = 0u;
    s->Dev->RingTail = 0u;
    s->Running = TRUE;
    s->Dev->ActiveStream = s;
    KeReleaseSpinLock(&s->Dev->Lock, oldIrql);
    DmicHwStart(s->Dev, &s->Dev->Format);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS DmicStreamPause(ACXSTREAM stream)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (!s || !s->Dev) return STATUS_SUCCESS;
    DmicHwStop(s->Dev);
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->Dev->Lock, &oldIrql);
    s->Running = FALSE;
    if (s->Dev->ActiveStream == s) s->Dev->ActiveStream = NULL;
    KeReleaseSpinLock(&s->Dev->Lock, oldIrql);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS DmicStreamRelease(ACXSTREAM stream)
{
    return DmicStreamPause(stream);
}

_Use_decl_annotations_
static NTSTATUS DmicGetHwLatency(ACXSTREAM stream, PULONG fifoSize, PULONG delay)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (fifoSize) *fifoSize = 32u * (s ? s->FrameBytes : 4u);
    if (delay) *delay = 0u;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS DmicGetCurrentPacket(ACXSTREAM stream, PULONG pkt)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (!s || !s->Dev || !pkt) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->Dev->Lock, &oldIrql);
    *pkt = (s->PacketSize > 0u) ? (s->WritePos / s->PacketSize) : 0u;
    KeReleaseSpinLock(&s->Dev->Lock, oldIrql);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS DmicGetPresentationPosition(ACXSTREAM stream, PULONGLONG posBlocks, PULONGLONG qpcOut)
{
    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    if (!s || !s->Dev || !posBlocks || !qpcOut) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->Dev->Lock, &oldIrql);
    ULONGLONG bytes = s->TotalBytes;
    KeReleaseSpinLock(&s->Dev->Lock, oldIrql);
    *posBlocks = (s->FrameBytes > 0u) ? (bytes / s->FrameBytes) : 0ULL;
    *qpcOut = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS DmicCreateStream(WDFDEVICE dev, ACXCIRCUIT circuit, ACXPIN pin,
    PACXSTREAM_INIT init, ACXDATAFORMAT format, const GUID *mode, ACXOBJECTBAG args)
{
    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(mode);
    UNREFERENCED_PARAMETER(args);
    if (!format) return STATUS_INVALID_PARAMETER;

    ACX_STREAM_CALLBACKS cb;
    ACX_STREAM_CALLBACKS_INIT(&cb);
    cb.EvtAcxStreamPrepareHardware = DmicStreamPrepare;
    cb.EvtAcxStreamReleaseHardware = DmicStreamRelease;
    cb.EvtAcxStreamRun = DmicStreamRun;
    cb.EvtAcxStreamPause = DmicStreamPause;
    NTSTATUS status = AcxStreamInitAssignAcxStreamCallbacks(init, &cb);
    if (!NT_SUCCESS(status)) return status;

    ACX_RT_STREAM_CALLBACKS rt;
    ACX_RT_STREAM_CALLBACKS_INIT(&rt);
    rt.EvtAcxStreamAllocateRtPackets = DmicAllocRtPackets;
    rt.EvtAcxStreamFreeRtPackets = DmicFreeRtPackets;
    rt.EvtAcxStreamGetHwLatency = DmicGetHwLatency;
    rt.EvtAcxStreamGetCurrentPacket = DmicGetCurrentPacket;
    rt.EvtAcxStreamGetPresentationPosition = DmicGetPresentationPosition;
    status = AcxStreamInitAssignAcxRtStreamCallbacks(init, &rt);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DMIC_STREAM_CTX);
    attr.ParentObject = circuit;
    ACXSTREAM stream = NULL;
    status = AcxRtStreamCreate(dev, circuit, &attr, &init, &stream);
    if (!NT_SUCCESS(status)) return status;

    DMIC_STREAM_CTX *s = DmicStreamCtx(stream);
    RtlZeroMemory(s, sizeof(*s));
    s->Dev = DmicDev(dev);
    s->SampleRateHz = AcxDataFormatGetSampleRate(format);
    s->Channels = AcxDataFormatGetChannelsCount(format);
    s->FrameBytes = AcxDataFormatGetBlockAlign(format);
    return STATUS_SUCCESS;
}

static NTSTATUS CreateDmicCircuit(WDFDEVICE dev, ACXCIRCUIT *outCircuit)
{
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(dev);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;

    DECLARE_CONST_UNICODE_STRING(name, L"SunxiDmicCapture");
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeCapture);
    AcxCircuitInitSetComponentId(init, &DmicCaptureComponent);
    NTSTATUS status = AcxCircuitInitAssignName(init, &name);
    if (NT_SUCCESS(status)) status = AcxCircuitInitAssignAcxCreateStreamCallback(init, DmicCreateStream);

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
    pcfg.Communication = AcxPinCommunicationNone;
    pcfg.Category = &KSNODETYPE_MICROPHONE;
    pcfg.Id = 0u;
    WDF_OBJECT_ATTRIBUTES_INIT(&pattr);
    pattr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &pattr, &pcfg, &pins[0]);

    if (NT_SUCCESS(status)) {
        ACX_PIN_CONFIG_INIT(&pcfg);
        pcfg.Type = AcxPinTypeSource;
        pcfg.Communication = AcxPinCommunicationSink;
        pcfg.Category = &KSCATEGORY_AUDIO;
        pcfg.MaxStreams = 1;
        pcfg.Id = 1u;
        WDF_OBJECT_ATTRIBUTES_INIT(&pattr);
        pattr.ParentObject = circuit;
        status = AcxPinCreate(circuit, &pattr, &pcfg, &pins[1]);
    }
    if (NT_SUCCESS(status)) {
        ACXDATAFORMATLIST dfl = AcxPinGetRawDataFormatList(pins[1]);
        if (!dfl) status = STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(status)) status = DmicAddPcmFormat(dev, circuit, dfl, 48000u, 2u);
        if (NT_SUCCESS(status)) status = DmicAddPcmFormat(dev, circuit, dfl, 16000u, 2u);
        if (NT_SUCCESS(status)) status = DmicAddPcmFormat(dev, circuit, dfl, 16000u, 1u);
    }
    if (NT_SUCCESS(status)) status = AcxCircuitAddPins(circuit, pins, RTL_NUMBER_OF(pins));
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }
    *outCircuit = circuit;
    return STATUS_SUCCESS;
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL DmicIoControl;

static VOID DmicIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(InputBufferLength);
    DMIC_DEVICE *d = DmicDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Regs) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_SUNXI_DMIC_CONFIGURE: {
        SUNXI_DMIC_FORMAT_REQUEST *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        SUNXI_DMIC_FORMAT fmt;
        if (SunxiDmicValidateFormat(req, &fmt) != SunxiDmicValid) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        DmicHwStart(d, &fmt);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_DMIC_STOP:
        DmicHwStop(d);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_SUNXI_DMIC_READ_PCM: {
        PULONG out = NULL;
        SIZE_T maxSamples = OutputBufferLength / sizeof(ULONG);
        if (maxSamples == 0u) { status = STATUS_BUFFER_TOO_SMALL; break; }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) break;

        KIRQL oldIrql;
        KeAcquireSpinLock(&d->Lock, &oldIrql);
        SIZE_T copied = 0u;
        while (copied < maxSamples && d->RingTail != d->RingHead) {
            out[copied++] = d->Ring[d->RingTail];
            d->RingTail = (d->RingTail + 1u) & (DMIC_RING_SAMPLES - 1u);
        }
        KeReleaseSpinLock(&d->Lock, oldIrql);
        info = copied * sizeof(ULONG);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE DmicPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE DmicRelease;
static EVT_WDF_DEVICE_D0_EXIT DmicD0Exit;

static NTSTATUS DmicPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    DMIC_DEVICE *d = DmicDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < 0x40u) return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;
    DmicHwStop(d);

    NTSTATUS status = CreateDmicCircuit(Device, &d->Circuit);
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

static NTSTATUS DmicD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    DMIC_DEVICE *d = DmicDev(Device);
    if (d->Regs) DmicHwStop(d);
    return STATUS_SUCCESS;
}

static NTSTATUS DmicRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    DMIC_DEVICE *d = DmicDev(Device);
    if (d->Regs) DmicHwStop(d);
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

NTSTATUS SunxiAudioDmicAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    ACX_DEVICEINIT_CONFIG acxInit;
    ACX_DEVICEINIT_CONFIG_INIT(&acxInit);
    NTSTATUS status = AcxDeviceInitInitialize(Init, &acxInit);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = DmicPrepare;
    pnp.EvtDeviceReleaseHardware = DmicRelease;
    pnp.EvtDeviceD0Exit = DmicD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DMIC_DEVICE);
    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    DMIC_DEVICE *d = DmicDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeSpinLock(&d->Lock);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, DmicIsr, DmicDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = DmicIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    ACX_DEVICE_CONFIG acx;
    ACX_DEVICE_CONFIG_INIT(&acx);
    status = AcxDeviceInitialize(device, &acx);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_DMIC, NULL);
}

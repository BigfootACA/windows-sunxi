/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../lib/sunxi_common/sunxi_common.h"
#include <initguid.h>
#include <windef.h>
#define NOBITMAP
#include <mmreg.h>
#include <ksguid.h>
#include <ks.h>
#include <ksmedia.h>
#include <acx.h>
#include "i2s_render.h"
#include "i2s_hw.h"
#include "i2s_dma.h"
#include "hdmi_bridge.h"

#define I2S_TARGET_SAMPLE_HZ   48000u
#define I2S_DEFAULT_INPUT_HZ   24576000u
#define I2S_MAX_CODEC_PATH     120u
#define I2S_PIN_HOST_SINK      0u
#define I2S_PIN_BRIDGE_SOURCE  1u
#define I2S_FIFO_LATENCY_FRAMES 64u

typedef struct {
    ULONG RegisterBytes;
    ULONG Slots;
    ULONG SlotWidth;
} I2S_LAYOUT;

typedef struct {
    ULONG InputClockHz;
    ULONG CodecMclkHz;
    ULONG Slots;
    ULONG SlotWidth;
    ULONG TxRequest;             /* DMA request line of the TX FIFO */
    BOOLEAN HdmiHub;
    BOOLEAN SupportsRender;
    BOOLEAN SupportsCapture;
    CHAR CodecPath[I2S_MAX_CODEC_PATH + 1];
} I2S_LINK;

typedef struct {
    ACXCIRCUIT Circuit;
    BOOLEAN CircuitPublished;
    ACXJACK HdmiJack;
    ACXMUTE HdmiMute;
    BOOLEAN UserMuted;
    ACXCIRCUIT CaptureCircuit;
    BOOLEAN CaptureCircuitPublished;
    PUCHAR Regs;
    SIZE_T RegBytes;
    PHYSICAL_ADDRESS RegPhys;
    PHYSICAL_ADDRESS DmaPhys;    /* 0: the firmware handed over no DMA channel */
    PUCHAR DmaRegs;
    I2S_LINK Link;
} I2S_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(I2S_DEVICE, I2sDevice);

typedef struct {
    I2S_DEVICE *Dev;
} I2S_HDMI_ELEM_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(I2S_HDMI_ELEM_CTX, I2sHdmiElemCtx);

typedef struct {
    I2S_DEVICE *Dev;
    SUNXI_I2S_DMA_STREAM Dma;
    SUNXI_I2S_HW_PARAMS HwParams;
    SUNXI_I2S_REG_PLAN RegPlan;
    ULONG SampleRateHz;
    ULONG Channels;
    ULONG FrameBytes;
    BOOLEAN IsCapture;
    BOOLEAN DmaAllocated;
    BOOLEAN HardwarePrepared;
    BOOLEAN Running;
    /* RX PIO ring for capture streams */
    PUCHAR RxBuf;
    PMDL RxMdl;
    SIZE_T RxBufBytes;
    ULONG RxPacketCount;
    ULONG RxPacketSize;
    ULONG RxWritePos;
    ULONGLONG RxTotalBytes;
    KTIMER RxTimer;
    KDPC RxDpc;
    KSPIN_LOCK RxLock;
} I2S_STREAM_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(I2S_STREAM_CTX, I2sStreamCtx);

static const I2S_LAYOUT I2sPcmLayout = {SUNXI_I2S_REG_SIZE, 2, 32};
static const SUNXI_VARIANT I2sVariants[] = {
    {"allwinner,sunxi-snd-plat-i2s", &I2sPcmLayout}
};
static const GUID I2sRenderComponent =
    {0xbabad1a4, 0xd4ae, 0x4321, {0xbe, 0x82, 0x65, 0x89, 0xa3, 0x93, 0xd3, 0x72}};
static const GUID I2sCaptureComponent =
    {0xbabad1a5, 0xd4ae, 0x4321, {0xbe, 0x82, 0x65, 0x89, 0xa3, 0x93, 0xd3, 0x72}};

NTSTATUS SunxiAudioI2sAdd(_In_ WDFDRIVER driver, _Inout_ PWDFDEVICE_INIT init);
static EVT_WDF_DEVICE_PREPARE_HARDWARE I2sPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE I2sRelease;
static EVT_ACX_CIRCUIT_CREATE_STREAM I2sCreateStream;
static EVT_ACX_STREAM_PREPARE_HARDWARE I2sStreamPrepareHardware;
static EVT_ACX_STREAM_RELEASE_HARDWARE I2sStreamReleaseHardware;
static EVT_ACX_STREAM_RUN I2sStreamRun;
static EVT_ACX_STREAM_PAUSE I2sStreamPause;
static EVT_ACX_STREAM_ALLOCATE_RTPACKETS I2sStreamAllocateRtPackets;
static EVT_ACX_STREAM_FREE_RTPACKETS I2sStreamFreeRtPackets;
static EVT_ACX_STREAM_GET_HW_LATENCY I2sStreamGetHwLatency;
static EVT_ACX_STREAM_SET_RENDER_PACKET I2sStreamSetRenderPacket;
static EVT_ACX_STREAM_GET_CURRENT_PACKET I2sStreamGetCurrentPacket;
static EVT_ACX_STREAM_GET_CAPTURE_PACKET I2sStreamGetCapturePacket;
static EVT_ACX_STREAM_GET_PRESENTATION_POSITION I2sStreamGetPresentationPosition;
static EVT_ACX_JACK_RETRIEVE_PRESENCE_STATE I2sHdmiJackRetrievePresence;
static EVT_ACX_MUTE_ASSIGN_STATE I2sHdmiMuteAssign;
static EVT_ACX_MUTE_RETRIEVE_STATE I2sHdmiMuteRetrieve;

_Use_decl_annotations_
static NTSTATUS I2sHdmiJackRetrievePresence(ACXJACK jack, PBOOLEAN isConnected)
{
    UNREFERENCED_PARAMETER(jack);
    if (!isConnected) return STATUS_INVALID_PARAMETER;
    *isConnected = SunxiHdmiBridgeIsConnected();
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sHdmiMuteAssign(ACXMUTE mute, ULONG channel, ULONG state)
{
    UNREFERENCED_PARAMETER(channel);
    I2S_HDMI_ELEM_CTX *ctx = I2sHdmiElemCtx(mute);
    if (ctx && ctx->Dev) {
        ctx->Dev->UserMuted = (state != 0u) ? TRUE : FALSE;
        (void)SunxiHdmiBridgeSetMute(ctx->Dev->UserMuted);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sHdmiMuteRetrieve(ACXMUTE mute, ULONG channel, ULONG *state)
{
    UNREFERENCED_PARAMETER(channel);
    if (!state) return STATUS_INVALID_PARAMETER;
    I2S_HDMI_ELEM_CTX *ctx = I2sHdmiElemCtx(mute);
    *state = (ctx && ctx->Dev && ctx->Dev->UserMuted) ? 1u : 0u;
    return STATUS_SUCCESS;
}

static uint32_t I2sMmioRead32(void *ctx, uint32_t offset)
{
    I2S_DEVICE *dev = (I2S_DEVICE *)ctx;
    if (!dev || !dev->Regs || offset + 4u > dev->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(dev->Regs + offset));
}

static void I2sMmioWrite32(void *ctx, uint32_t offset, uint32_t val)
{
    I2S_DEVICE *dev = (I2S_DEVICE *)ctx;
    if (!dev || !dev->Regs || offset + 4u > dev->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(dev->Regs + offset), val);
}

static SUNXI_I2S_HW_IO MakeI2sIo(I2S_DEVICE *dev)
{
    SUNXI_I2S_HW_IO io;
    io.Context = dev;
    io.Read32 = I2sMmioRead32;
    io.Write32 = I2sMmioWrite32;
    return io;
}

NTSTATUS SunxiAudioI2sAdd(_In_ WDFDRIVER driver, _Inout_ PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    ACX_DEVICEINIT_CONFIG acxInit;
    ACX_DEVICEINIT_CONFIG_INIT(&acxInit);
    NTSTATUS status = AcxDeviceInitInitialize(init, &acxInit);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = I2sPrepare;
    pnp.EvtDeviceReleaseHardware = I2sRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, I2S_DEVICE);
    WDFDEVICE device;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;

    ACX_DEVICE_CONFIG acx;
    ACX_DEVICE_CONFIG_INIT(&acx);
    return AcxDeviceInitialize(device, &acx);
}

static NTSTATUS RequireToken(SUNXI_DSD dsd, PCSTR key, PCSTR token)
{
    SUNXI_ARG value = NULL;
    PCSTR text = NULL;
    NTSTATUS status = SunxiProperty(dsd, key, &value);
    if (NT_SUCCESS(status)) status = SunxiString(value, &text);
    if (!NT_SUCCESS(status)) return status;
    return text && strcmp(text, token) == 0 ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS ReadInteger(SUNXI_DSD dsd, PCSTR key, PULONG number, BOOLEAN optional)
{
    SUNXI_ARG value = NULL;
    ULONGLONG integer = 0;
    NTSTATUS status = SunxiProperty(dsd, key, &value);
    if (optional && status == STATUS_NOT_FOUND) return STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = SunxiInteger(value, &integer);
    if (!NT_SUCCESS(status)) return status;
    if (integer > MAXULONG || (optional && integer == 0)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    *number = (ULONG)integer;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadCodecPath(SUNXI_DSD dsd, CHAR path[I2S_MAX_CODEC_PATH + 1])
{
    SUNXI_ARG value = NULL;
    PCSTR name = NULL;
    NTSTATUS status = SunxiProperty(dsd, "sunxi,i2s-codec", &value);
    if (status == STATUS_NOT_FOUND) return STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = SunxiReference(value, &name);
    if (!NT_SUCCESS(status)) return status;
    if (!name || name[0] != '\\') return STATUS_DEVICE_CONFIGURATION_ERROR;

    ULONG segment = 0;
    for (ULONG i = 1; i <= I2S_MAX_CODEC_PATH; ++i) {
        CHAR c = name[i];
        if (c == '\0') {
            if (!segment) return STATUS_DEVICE_CONFIGURATION_ERROR;
            RtlCopyMemory(path, name, i + 1);
            return STATUS_SUCCESS;
        }
        if (c == '.') {
            if (!segment) return STATUS_DEVICE_CONFIGURATION_ERROR;
            segment = 0;
        } else {
            BOOLEAN lead = (c >= 'A' && c <= 'Z') || c == '_';
            BOOLEAN digit = c >= '0' && c <= '9';
            if (!(lead || (digit && segment)) || segment == 4)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            ++segment;
        }
    }
    return STATUS_NAME_TOO_LONG;
}

static NTSTATUS ReadLink(SUNXI_DSD dsd, const I2S_LAYOUT *layout, I2S_LINK *link)
{
    NTSTATUS status = RequireToken(dsd, "sunxi,i2s-link-format", "i2s");
    if (NT_SUCCESS(status)) {
        SUNXI_ARG dirVal = NULL;
        PCSTR dirText = NULL;
        status = SunxiProperty(dsd, "sunxi,i2s-direction", &dirVal);
        if (NT_SUCCESS(status)) status = SunxiString(dirVal, &dirText);
        if (NT_SUCCESS(status) && dirText) {
            if (strcmp(dirText, "render") == 0) {
                link->SupportsRender = TRUE;
                link->SupportsCapture = FALSE;
            } else if (strcmp(dirText, "capture") == 0) {
                link->SupportsRender = FALSE;
                link->SupportsCapture = TRUE;
            } else if (strcmp(dirText, "duplex") == 0) {
                link->SupportsRender = TRUE;
                link->SupportsCapture = TRUE;
            } else {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
    }
    if (NT_SUCCESS(status)) status = RequireToken(dsd, "sunxi,i2s-clock-master", "cpu");
    if (NT_SUCCESS(status)) status = ReadInteger(dsd, "sunxi,i2s-slots", &link->Slots, FALSE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd, "sunxi,i2s-slot-width", &link->SlotWidth, FALSE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd, "sunxi,i2s-mclk-hz", &link->CodecMclkHz, FALSE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd, "sunxi,input-clock-hz", &link->InputClockHz, TRUE);
    if (NT_SUCCESS(status)) status = ReadCodecPath(dsd, link->CodecPath);
    if (!NT_SUCCESS(status)) return status;

    ULONG hdmiHub = 1u;
    (void)ReadInteger(dsd, "sunxi,i2s-hdmi-hub", &hdmiHub, TRUE);
    link->HdmiHub = (hdmiHub != 0u);
    link->TxRequest = 0u;
    (void)ReadInteger(dsd, "sunxi,i2s-tx-drq", &link->TxRequest, TRUE);
    if (link->InputClockHz == 0u) {
        link->InputClockHz = I2S_DEFAULT_INPUT_HZ;
    }
    if (link->Slots != layout->Slots || link->SlotWidth != layout->SlotWidth) {
        return STATUS_NOT_SUPPORTED;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS VerifyFirmware(
    WDFDEVICE device,
    WDFCMRESLIST resources,
    I2S_LINK *link,
    PHYSICAL_ADDRESS *outRegPhys,
    SIZE_T *outRegBytes,
    PHYSICAL_ADDRESS *outDmaPhys)
{
    SUNXI_DSD dsd = NULL;
    const SUNXI_VARIANT *found = NULL;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &dsd);
    if (!NT_SUCCESS(status)) return status;

    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status))
        status = SunxiMatchCompatible(dsd, I2sVariants, RTL_NUMBER_OF(I2sVariants), &found);
    if (NT_SUCCESS(status) && !found) status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(status)) {
        const I2S_LAYOUT *layout = found->Data;
        PCM_PARTIAL_RESOURCE_DESCRIPTOR memory = SunxiResource(resources, CmResourceTypeMemory, 0, 0);
        if (!memory || memory->u.Memory.Length < layout->RegisterBytes ||
            memory->u.Memory.Start.QuadPart <= 0 || (memory->u.Memory.Start.LowPart & 3)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            *outRegPhys = memory->u.Memory.Start;
            *outRegBytes = layout->RegisterBytes;
            status = ReadLink(dsd, layout, link);
            PCM_PARTIAL_RESOURCE_DESCRIPTOR dma = SunxiResource(resources, CmResourceTypeMemory, 0, 1);
            outDmaPhys->QuadPart = 0;
            if (dma && link->TxRequest != 0u && dma->u.Memory.Length >= SUNXI_I2S_DMA_CHANNEL_BYTES) {
                *outDmaPhys = dma->u.Memory.Start;
            }
        }
        if (NT_SUCCESS(status)) SunxiLogBinding(found->Compatible, 1);
    }
    ExFreePool(dsd);
    return status;
}

static NTSTATUS AddPcmFormat(
    WDFDEVICE device,
    ACXCIRCUIT circuit,
    ACXDATAFORMATLIST list,
    ULONG sampleRateHz,
    USHORT channels,
    USHORT containerBits,
    USHORT validBits,
    BOOLEAN assignDefault)
{
    static const GUID pcmSubFormat = { STATIC_KSDATAFORMAT_SUBTYPE_PCM };
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt;
    RtlZeroMemory(&fmt, sizeof(fmt));
    fmt.DataFormat.FormatSize = sizeof(fmt);
    fmt.DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    fmt.DataFormat.SubFormat = pcmSubFormat;
    fmt.DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    fmt.DataFormat.SampleSize = (ULONG)((channels * containerBits) / 8u);

    fmt.WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.WaveFormatExt.Format.nChannels = channels;
    fmt.WaveFormatExt.Format.nSamplesPerSec = sampleRateHz;
    fmt.WaveFormatExt.Format.wBitsPerSample = containerBits;
    fmt.WaveFormatExt.Format.nBlockAlign = (WORD)((channels * containerBits) / 8u);
    fmt.WaveFormatExt.Format.nAvgBytesPerSec = sampleRateHz * fmt.WaveFormatExt.Format.nBlockAlign;
    fmt.WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.WaveFormatExt.Samples.wValidBitsPerSample = validBits;
    fmt.WaveFormatExt.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    fmt.WaveFormatExt.SubFormat = pcmSubFormat;

    ACX_DATAFORMAT_CONFIG cfg;
    ACX_DATAFORMAT_CONFIG_INIT_KS(&cfg, &fmt);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = circuit;

    ACXDATAFORMAT df = NULL;
    NTSTATUS status = AcxDataFormatCreate(device, &attr, &cfg, &df);
    if (!NT_SUCCESS(status)) return status;
    status = AcxDataFormatListAddDataFormat(list, df);
    if (NT_SUCCESS(status) && assignDefault) {
        status = AcxDataFormatListAssignDefaultDataFormat(list, df);
    }
    return status;
}

static NTSTATUS PopulateI2sPcmFormats(
    WDFDEVICE device,
    ACXCIRCUIT circuit,
    ACXDATAFORMATLIST list,
    BOOLEAN multiRate)
{
    static const ULONG kRenderRates[] = { 48000u, 96000u, 192000u };
    const ULONG count = multiRate ? RTL_NUMBER_OF(kRenderRates) : 1u;
    NTSTATUS status = STATUS_SUCCESS;
    for (ULONG r = 0; r < count && NT_SUCCESS(status); ++r) {
        BOOLEAN isDefault = (kRenderRates[r] == 48000u);
        status = AddPcmFormat(device, circuit, list, kRenderRates[r], 2u, 16u, 16u, isDefault);
        if (NT_SUCCESS(status)) {
            status = AddPcmFormat(device, circuit, list, kRenderRates[r], 2u, 32u, 24u, FALSE);
        }
    }
    return status;
}

static NTSTATUS AssignI2sPinFormats(
    WDFDEVICE device,
    ACXCIRCUIT circuit,
    ACXPIN pin,
    BOOLEAN multiRate)
{
    ACXDATAFORMATLIST rawList = AcxPinGetRawDataFormatList(pin);
    if (!rawList) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = PopulateI2sPcmFormats(device, circuit, rawList, multiRate);
    if (!NT_SUCCESS(status)) return status;

    ACX_DATAFORMAT_LIST_CONFIG listCfg;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&listCfg);
    WDF_OBJECT_ATTRIBUTES listAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&listAttr);
    listAttr.ParentObject = pin;

    ACXDATAFORMATLIST defaultList = NULL;
    status = AcxDataFormatListCreate(device, &listAttr, &listCfg, &defaultList);
    if (!NT_SUCCESS(status)) return status;

    status = PopulateI2sPcmFormats(device, circuit, defaultList, multiRate);
    if (!NT_SUCCESS(status)) return status;

    return AcxPinAssignModeDataFormatList(pin, &AUDIO_SIGNALPROCESSINGMODE_DEFAULT, defaultList);
}

static NTSTATUS CreateRenderCircuit(WDFDEVICE device, I2S_DEVICE *dev, ACXCIRCUIT *circuitOut)
{
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(device);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;

    DECLARE_CONST_UNICODE_STRING(name, L"SunxiI2sRender");
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    AcxCircuitInitSetComponentId(init, &I2sRenderComponent);
    NTSTATUS status = AcxCircuitInitAssignName(init, &name);
    if (NT_SUCCESS(status)) {
        status = AcxCircuitInitAssignAcxCreateStreamCallback(init, I2sCreateStream);
    }

    ACXCIRCUIT circuit = NULL;
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        status = AcxCircuitCreate(device, &attr, &init, &circuit);
    }
    if (!NT_SUCCESS(status)) {
        if (init) AcxCircuitInitFree(init);
        return status;
    }

    /* Pin 0: Host streaming sink pin; Pin 1: Bridge output pin */
    ACXPIN pins[2] = { NULL, NULL };

    ACX_PIN_CONFIG pinCfg;
    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams = 1;
    pinCfg.Id = I2S_PIN_HOST_SINK;
    WDF_OBJECT_ATTRIBUTES pinAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttr);
    pinAttr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &pinAttr, &pinCfg, &pins[0]);

    if (NT_SUCCESS(status)) {
        status = AssignI2sPinFormats(device, circuit, pins[0], TRUE);
    }

    if (NT_SUCCESS(status)) {
        ACX_PIN_CONFIG_INIT(&pinCfg);
        pinCfg.Type = AcxPinTypeSource;
        pinCfg.Communication = AcxPinCommunicationNone;
        pinCfg.Category = &KSNODETYPE_HDMI_INTERFACE;
        pinCfg.Id = I2S_PIN_BRIDGE_SOURCE;
        WDF_OBJECT_ATTRIBUTES_INIT(&pinAttr);
        pinAttr.ParentObject = circuit;
        status = AcxPinCreate(circuit, &pinAttr, &pinCfg, &pins[1]);
    }

    ACXJACK jack = NULL;
    if (NT_SUCCESS(status) && dev->Link.HdmiHub) {
        ACX_JACK_CALLBACKS jcb;
        ACX_JACK_CALLBACKS_INIT(&jcb);
        jcb.EvtAcxJackRetrievePresenceState = I2sHdmiJackRetrievePresence;

        ACX_JACK_CONFIG jcfg;
        ACX_JACK_CONFIG_INIT(&jcfg);
        jcfg.Description.ChannelMapping = KSAUDIO_SPEAKER_STEREO;
        jcfg.Description.Color = 0u;
        jcfg.Description.ConnectionType = AcxConnTypeAtapiInternal;
        jcfg.Description.GeoLocation = AcxGeoLocHDMI;
        jcfg.Description.GenLocation = AcxGenLocPrimaryBox;
        jcfg.Description.PortConnection = AcxPortConnIntegratedDevice;
        jcfg.Flags = AcxJackConfigJackDetection;
        jcfg.Callbacks = &jcb;

        WDF_OBJECT_ATTRIBUTES jattr;
        WDF_OBJECT_ATTRIBUTES_INIT(&jattr);
        jattr.ParentObject = pins[1];
        status = AcxJackCreate(pins[1], &jattr, &jcfg, &jack);
        if (NT_SUCCESS(status)) {
            status = AcxPinAddJacks(pins[1], &jack, 1);
        }
    }

    ACXMUTE muteElem = NULL;
    if (NT_SUCCESS(status) && dev->Link.HdmiHub) {
        ACX_MUTE_CALLBACKS mcb;
        ACX_MUTE_CALLBACKS_INIT(&mcb);
        mcb.EvtAcxMuteAssignState = I2sHdmiMuteAssign;
        mcb.EvtAcxMuteRetrieveState = I2sHdmiMuteRetrieve;

        ACX_MUTE_CONFIG mcfg;
        ACX_MUTE_CONFIG_INIT(&mcfg);
        mcfg.ChannelsCount = 2;
        mcfg.Callbacks = &mcb;
        mcfg.Name = &KSAUDFNAME_WAVE_MUTE;

        WDF_OBJECT_ATTRIBUTES mattr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&mattr, I2S_HDMI_ELEM_CTX);
        mattr.ParentObject = circuit;
        status = AcxMuteCreate(circuit, &mattr, &mcfg, &muteElem);
        if (NT_SUCCESS(status)) {
            I2sHdmiElemCtx(muteElem)->Dev = dev;
            ACXELEMENT elem = (ACXELEMENT)muteElem;
            status = AcxCircuitAddElements(circuit, &elem, 1);
        }
    }

    if (NT_SUCCESS(status)) {
        status = AcxCircuitAddPins(circuit, pins, RTL_NUMBER_OF(pins));
    }
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    dev->HdmiJack = jack;
    dev->HdmiMute = muteElem;
    *circuitOut = circuit;
    return STATUS_SUCCESS;
}

static VOID I2sRxTimerDpc(PKDPC dpc, PVOID ctx, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(arg1);
    UNREFERENCED_PARAMETER(arg2);
    I2S_STREAM_CTX *sctx = (I2S_STREAM_CTX *)ctx;
    if (!sctx || !sctx->Running || !sctx->RxBuf || !sctx->Dev || !sctx->Dev->Regs) return;

    SUNXI_I2S_HW_IO io = MakeI2sIo(sctx->Dev);
    uint32_t words[64];
    uint32_t got = SunxiI2sHwReadFifoPio(&io, words, 64u);
    if (got == 0u) return;

    KIRQL oldIrql;
    KeAcquireSpinLock(&sctx->RxLock, &oldIrql);
    SIZE_T byteCount = (SIZE_T)got * sizeof(uint32_t);
    const PUCHAR src = (const PUCHAR)words;
    for (SIZE_T i = 0; i < byteCount; ++i) {
        sctx->RxBuf[sctx->RxWritePos] = src[i];
        sctx->RxWritePos = (sctx->RxWritePos + 1u) % (ULONG)sctx->RxBufBytes;
    }
    sctx->RxTotalBytes += byteCount;
    KeReleaseSpinLock(&sctx->RxLock, oldIrql);
}

static NTSTATUS CreateCaptureCircuit(WDFDEVICE device, ACXCIRCUIT *circuitOut)
{
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(device);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;

    DECLARE_CONST_UNICODE_STRING(name, L"SunxiI2sCapture");
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeCapture);
    AcxCircuitInitSetComponentId(init, &I2sCaptureComponent);
    NTSTATUS status = AcxCircuitInitAssignName(init, &name);
    if (NT_SUCCESS(status)) {
        status = AcxCircuitInitAssignAcxCreateStreamCallback(init, I2sCreateStream);
    }

    ACXCIRCUIT circuit = NULL;
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        status = AcxCircuitCreate(device, &attr, &init, &circuit);
    }
    if (!NT_SUCCESS(status)) {
        if (init) AcxCircuitInitFree(init);
        return status;
    }

    ACXPIN pins[2] = { NULL, NULL };
    ACX_PIN_CONFIG pinCfg;
    WDF_OBJECT_ATTRIBUTES pinAttr;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category = &KSNODETYPE_LINE_CONNECTOR;
    pinCfg.Id = 0u;
    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttr);
    pinAttr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &pinAttr, &pinCfg, &pins[0]);

    if (NT_SUCCESS(status)) {
        ACX_PIN_CONFIG_INIT(&pinCfg);
        pinCfg.Type = AcxPinTypeSource;
        pinCfg.Communication = AcxPinCommunicationSink;
        pinCfg.Category = &KSCATEGORY_AUDIO;
        pinCfg.MaxStreams = 1;
        pinCfg.Id = 1u;
        WDF_OBJECT_ATTRIBUTES_INIT(&pinAttr);
        pinAttr.ParentObject = circuit;
        status = AcxPinCreate(circuit, &pinAttr, &pinCfg, &pins[1]);
    }

    if (NT_SUCCESS(status)) {
        status = AssignI2sPinFormats(device, circuit, pins[1], FALSE);
    }

    if (NT_SUCCESS(status)) {
        status = AcxCircuitAddPins(circuit, pins, RTL_NUMBER_OF(pins));
    }
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    *circuitOut = circuit;
    return STATUS_SUCCESS;
}

static VOID I2sPacketDone(_In_ PVOID context, _In_ ULONGLONG completedPacket)
{
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    (void)AcxRtStreamNotifyPacketComplete((ACXSTREAM)context, completedPacket, (ULONGLONG)qpc.QuadPart);
}

_Use_decl_annotations_
static NTSTATUS I2sStreamAllocateRtPackets(
    ACXSTREAM stream,
    ULONG packetCount,
    ULONG packetSize,
    PACX_RTPACKET *packets)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (!sctx || !sctx->Dev || !packets || packetCount == 0u || packetSize == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((SIZE_T)packetCount * (SIZE_T)packetSize > SUNXI_I2S_MAX_RING_BYTES) {
        return STATUS_INVALID_PARAMETER;
    }

    if (sctx->IsCapture) {
        const SIZE_T totalBytes = (SIZE_T)packetCount * (SIZE_T)packetSize;
        /* Mapped to user mode: whole pages. Allocations of a page and more start on a page. */
        const SIZE_T allocBytes = ROUND_TO_PAGES(totalBytes);
        PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, allocBytes, 'r2iS');
        if (!buf) return STATUS_INSUFFICIENT_RESOURCES;
        PMDL mdl = IoAllocateMdl(buf, (ULONG)allocBytes, FALSE, FALSE, NULL);
        if (!mdl) {
            ExFreePoolWithTag(buf, 'r2iS');
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(mdl);

        PACX_RTPACKET arr = (PACX_RTPACKET)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * packetCount, 'p2iS');
        if (!arr) {
            IoFreeMdl(mdl);
            ExFreePoolWithTag(buf, 'r2iS');
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        for (ULONG i = 0; i < packetCount; ++i) {
            ACX_RTPACKET_INIT(&arr[i]);
            /* One buffer for all: only the first packet describes it. */
            if (i == 0u) {
                WDF_MEMORY_DESCRIPTOR_INIT_MDL(&arr[i].RtPacketBuffer, mdl, MmGetMdlByteCount(mdl));
            }
            arr[i].RtPacketOffset = i * packetSize;
            arr[i].RtPacketSize = packetSize;
        }
        sctx->RxBuf = buf;
        sctx->RxMdl = mdl;
        sctx->RxBufBytes = totalBytes;
        sctx->RxPacketCount = packetCount;
        sctx->RxPacketSize = packetSize;
        sctx->RxWritePos = 0u;
        sctx->RxTotalBytes = 0ULL;
        KeInitializeSpinLock(&sctx->RxLock);
        KeInitializeTimer(&sctx->RxTimer);
        KeInitializeDpc(&sctx->RxDpc, I2sRxTimerDpc, sctx);
        sctx->DmaAllocated = TRUE;
        *packets = arr;
        return STATUS_SUCCESS;
    }

    WDFDEVICE device = AcxCircuitGetWdfDevice(AcxStreamGetCircuit(stream));
    SUNXI_I2S_DMA_CONFIG config;
    RtlZeroMemory(&config, sizeof(config));
    config.HwIo = MakeI2sIo(sctx->Dev);
    config.TxFifoPhys.QuadPart = sctx->Dev->RegPhys.QuadPart + SUNXI_I2S_TXFIFO;
    config.ChannelRegs = sctx->Dev->DmaRegs;
    config.RequestLine = sctx->Dev->Link.TxRequest;
    config.SampleBytes = sctx->FrameBytes / sctx->Channels;
    config.PacketCount = packetCount;
    config.PacketBytes = packetSize;
    config.PacketDone = I2sPacketDone;
    config.PacketDoneContext = stream;

    NTSTATUS status = SunxiI2sDmaCreate(device, &config, &sctx->Dma);
    TraceLoggingWrite(SunxiTrace, "I2sStreamAllocRt",
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingUInt32(packetCount, "PacketCount"),
        TraceLoggingUInt32(packetSize, "PacketSize"),
        TraceLoggingBoolean(sctx->Dma.ChannelRegs != NULL, "UsingDma"));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PACX_RTPACKET arr = (PACX_RTPACKET)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * packetCount, 'p2iS');
    if (!arr) {
        SunxiI2sDmaDestroy(&sctx->Dma);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (ULONG i = 0; i < packetCount; ++i) {
        ACX_RTPACKET_INIT(&arr[i]);
        /* One buffer for all: only the first packet describes it. */
        if (i == 0u) {
            WDF_MEMORY_DESCRIPTOR_INIT_MDL(&arr[i].RtPacketBuffer, sctx->Dma.BufferMdl,
                MmGetMdlByteCount(sctx->Dma.BufferMdl));
        }
        arr[i].RtPacketOffset = i * packetSize;
        arr[i].RtPacketSize = packetSize;
    }

    sctx->DmaAllocated = TRUE;
    *packets = arr;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID I2sStreamFreeRtPackets(ACXSTREAM stream, PACX_RTPACKET packets, ULONG packetCount)
{
    UNREFERENCED_PARAMETER(packetCount);
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (sctx && sctx->DmaAllocated) {
        if (sctx->IsCapture) {
            KeCancelTimer(&sctx->RxTimer);
            KeFlushQueuedDpcs();
            if (sctx->RxMdl) { IoFreeMdl(sctx->RxMdl); sctx->RxMdl = NULL; }
            if (sctx->RxBuf) { ExFreePoolWithTag(sctx->RxBuf, 'r2iS'); sctx->RxBuf = NULL; }
        } else {
            SunxiI2sDmaDestroy(&sctx->Dma);
        }
        sctx->DmaAllocated = FALSE;
    }
    if (packets) {
        ExFreePoolWithTag(packets, 'p2iS');
    }
}

_Use_decl_annotations_
static NTSTATUS I2sStreamPrepareHardware(ACXSTREAM stream)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (!sctx || !sctx->Dev || !sctx->Dev->Regs) return STATUS_INVALID_DEVICE_STATE;

    if (!SunxiI2sComputeRegs(&sctx->HwParams, &sctx->RegPlan)) {
        return STATUS_NOT_SUPPORTED;
    }
    SUNXI_I2S_HW_IO io = MakeI2sIo(sctx->Dev);
    if (!SunxiI2sHwConfigure(&io, &sctx->RegPlan)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    if (sctx->Dev->Link.HdmiHub && !sctx->IsCapture) {
        SUNXI_HDMI_AUDIO_CONFIG hcfg;
        RtlZeroMemory(&hcfg, sizeof(hcfg));
        hcfg.SampleRateHz = sctx->SampleRateHz;
        hcfg.Channels = sctx->Channels;
        hcfg.SampleBits = sctx->HwParams.SampleBits;
        hcfg.SlotBits = sctx->HwParams.SlotBits;
        hcfg.NonPcm = FALSE;
        (void)SunxiHdmiBridgeConfigure(&hcfg);
    }
    sctx->HardwarePrepared = TRUE;
    TraceLoggingWrite(SunxiTrace, "I2sStreamState",
        TraceLoggingString("PrepareHardware", "State"),
        TraceLoggingUInt32(sctx->SampleRateHz, "SampleRateHz"),
        TraceLoggingUInt32(sctx->Channels, "Channels"),
        TraceLoggingUInt32(sctx->HwParams.SampleBits, "SampleBits"));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamReleaseHardware(ACXSTREAM stream)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (sctx) {
        if (sctx->Dev && sctx->Dev->Link.HdmiHub && !sctx->IsCapture) {
            (void)SunxiHdmiBridgeSetMute(TRUE);
        }
        if (sctx->IsCapture) {
            KeCancelTimer(&sctx->RxTimer);
            if (sctx->Dev && sctx->Dev->Regs) {
                SUNXI_I2S_HW_IO io = MakeI2sIo(sctx->Dev);
                SunxiI2sHwStopRx(&io);
            }
        } else if (sctx->DmaAllocated) {
            SunxiI2sDmaStop(&sctx->Dma);
        }
        sctx->Running = FALSE;
        sctx->HardwarePrepared = FALSE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamRun(ACXSTREAM stream)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (!sctx || !sctx->HardwarePrepared || !sctx->DmaAllocated) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (sctx->IsCapture) {
        SUNXI_I2S_HW_IO io = MakeI2sIo(sctx->Dev);
        sctx->Running = TRUE;
        SunxiI2sHwStartRx(&io, FALSE);
        LARGE_INTEGER due;
        due.QuadPart = -10000LL; /* 1 ms */
        KeSetTimerEx(&sctx->RxTimer, due, 1, &sctx->RxDpc);
        return STATUS_SUCCESS;
    }
    NTSTATUS status = SunxiI2sDmaStart(&sctx->Dma);
    if (NT_SUCCESS(status)) {
        sctx->Running = TRUE;
        if (sctx->Dev->Link.HdmiHub) {
            (void)SunxiHdmiBridgeSetMute(sctx->Dev->UserMuted);
        }
    }
    TraceLoggingWrite(SunxiTrace, "I2sStreamState",
        TraceLoggingString("Run", "State"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingBoolean(sctx->Dma.ChannelRegs != NULL, "UsingDma"));
    return status;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamPause(ACXSTREAM stream)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (sctx && sctx->DmaAllocated) {
        if (sctx->IsCapture) {
            sctx->Running = FALSE;
            KeCancelTimer(&sctx->RxTimer);
            if (sctx->Dev && sctx->Dev->Regs) {
                SUNXI_I2S_HW_IO io = MakeI2sIo(sctx->Dev);
                SunxiI2sHwStopRx(&io);
            }
        } else {
            if (sctx->Dev && sctx->Dev->Link.HdmiHub) {
                (void)SunxiHdmiBridgeSetMute(TRUE);
            }
            SunxiI2sDmaPause(&sctx->Dma);
            {
                const SHORT *pcm = (const SHORT *)sctx->Dma.BufferVa;
                LONG peak = 0;
                for (SIZE_T i = 0; pcm && i < sctx->Dma.BufferBytes / sizeof(SHORT); ++i) {
                    const LONG v = pcm[i] < 0 ? -(LONG)pcm[i] : pcm[i];
                    if (v > peak) peak = v;
                }
                const PUCHAR regs = sctx->Dev->Regs;
                TraceLoggingWrite(SunxiTrace, "I2sStreamPause",
                    TraceLoggingUInt64(sctx->Dma.SamplesSent, "SamplesSent"),
                    TraceLoggingUInt64(sctx->Dma.SamplesPlayed, "SamplesPlayed"),
                    TraceLoggingUInt32(READ_REGISTER_ULONG((PULONG)(regs + SUNXI_I2S_TXCNT)), "TxCnt"),
                    TraceLoggingInt32(peak, "BufferPeak"),
                    TraceLoggingHexUInt32(READ_REGISTER_ULONG((PULONG)(regs + SUNXI_I2S_CTL)), "Ctl"),
                    TraceLoggingHexUInt32(READ_REGISTER_ULONG((PULONG)(regs + SUNXI_I2S_FMT0)), "Fmt0"),
                    TraceLoggingHexUInt32(READ_REGISTER_ULONG((PULONG)(regs + SUNXI_I2S_FIFOCTL)), "FifoCtl"),
                    TraceLoggingHexUInt32(READ_REGISTER_ULONG((PULONG)(regs + SUNXI_I2S_CLKDIV)), "ClkDiv"));
            }
            sctx->Running = FALSE;
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamGetHwLatency(ACXSTREAM stream, PULONG fifoSize, PULONG delay)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (fifoSize) *fifoSize = I2S_FIFO_LATENCY_FRAMES * (sctx ? sctx->FrameBytes : 8u);
    if (delay) *delay = 0u;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamSetRenderPacket(
    ACXSTREAM stream,
    ULONG packet,
    ULONG flags,
    ULONG eosPacketLength)
{
    UNREFERENCED_PARAMETER(stream);
    UNREFERENCED_PARAMETER(packet);
    UNREFERENCED_PARAMETER(flags);
    UNREFERENCED_PARAMETER(eosPacketLength);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamGetCapturePacket(
    ACXSTREAM stream,
    PULONG lastCapturePacket,
    PULONGLONG qpcPacketStart,
    PBOOLEAN moreData)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (!sctx || !lastCapturePacket || !qpcPacketStart || !moreData) {
        return STATUS_INVALID_PARAMETER;
    }
    KIRQL oldIrql;
    KeAcquireSpinLock(&sctx->RxLock, &oldIrql);
    *lastCapturePacket = (sctx->RxPacketSize > 0u) ? (sctx->RxWritePos / sctx->RxPacketSize) : 0u;
    KeReleaseSpinLock(&sctx->RxLock, oldIrql);
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    *qpcPacketStart = (ULONGLONG)qpc.QuadPart;
    *moreData = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamGetCurrentPacket(ACXSTREAM stream, PULONG currentPacket)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (!sctx || !currentPacket) return STATUS_INVALID_PARAMETER;
    if (sctx->IsCapture) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&sctx->RxLock, &oldIrql);
        *currentPacket = (sctx->RxPacketSize > 0u) ? (sctx->RxWritePos / sctx->RxPacketSize) : 0u;
        KeReleaseSpinLock(&sctx->RxLock, oldIrql);
        return STATUS_SUCCESS;
    }
    ULONGLONG bytes = 0ULL;
    SunxiI2sDmaQueryPosition(&sctx->Dma, currentPacket, &bytes);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sStreamGetPresentationPosition(
    ACXSTREAM stream,
    PULONGLONG positionInBlocks,
    PULONGLONG qpcPosition)
{
    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    if (!sctx || !positionInBlocks || !qpcPosition) return STATUS_INVALID_PARAMETER;
    ULONGLONG bytes = 0ULL;
    if (sctx->IsCapture) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&sctx->RxLock, &oldIrql);
        bytes = sctx->RxTotalBytes;
        KeReleaseSpinLock(&sctx->RxLock, oldIrql);
    } else {
        ULONG pkt = 0u;
        SunxiI2sDmaQueryPosition(&sctx->Dma, &pkt, &bytes);
    }
    *positionInBlocks = (sctx->FrameBytes > 0u) ? (bytes / sctx->FrameBytes) : 0ULL;
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    *qpcPosition = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS I2sCreateStream(WDFDEVICE device, ACXCIRCUIT circuit, ACXPIN pin,
    PACXSTREAM_INIT streamInit, ACXDATAFORMAT format, const GUID *mode, ACXOBJECTBAG arguments)
{
    static const GUID audio = {0x73647561, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    static const GUID pcmSubtype = {1, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};

    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(mode);
    UNREFERENCED_PARAMETER(arguments);
    if (!format) return STATUS_INVALID_PARAMETER;

    I2S_DEVICE *dev = I2sDevice(device);
    if (!dev || !dev->Regs) return STATUS_DEVICE_NOT_READY;

    const GUID major = AcxDataFormatGetMajorFormat(format);
    const GUID subtype = AcxDataFormatGetSubFormat(format);
    const BOOLEAN isPcm = RtlEqualMemory(&major, &audio, sizeof(GUID)) &&
                          RtlEqualMemory(&subtype, &pcmSubtype, sizeof(GUID));
    const ULONG rate = AcxDataFormatGetSampleRate(format);
    const ULONG channels = AcxDataFormatGetChannelsCount(format);
    const ULONG containerBits = AcxDataFormatGetBitsPerSample(format);
    const ULONG validBits = AcxDataFormatGetValidBitsPerSample(format);
    const ULONG frameBytes = AcxDataFormatGetBlockAlign(format);
    const ULONGLONG channelMask = AcxDataFormatGetChannelMask(format);

    if (!isPcm || channels != 2u ||
        (channelMask != 0ULL && channelMask != SUNXI_I2S_PCM_STEREO_MASK) ||
        (rate != 48000u && rate != 44100u && rate != 96000u && rate != 192000u) ||
        !((containerBits == 32u && validBits == 24u) || (containerBits == 16u && validBits == 16u))) {
        TraceLoggingWrite(SunxiTrace, "I2sStreamCreateReject",
            TraceLoggingBoolean(isPcm, "IsPcm"),
            TraceLoggingUInt32(rate, "Rate"),
            TraceLoggingUInt32(channels, "Channels"),
            TraceLoggingUInt32(containerBits, "ContainerBits"),
            TraceLoggingUInt32(validBits, "ValidBits"),
            TraceLoggingHexUInt64(channelMask, "ChannelMask"));
        return STATUS_NOT_SUPPORTED;
    }

    ACX_STREAM_CALLBACKS cb;
    ACX_STREAM_CALLBACKS_INIT(&cb);
    cb.EvtAcxStreamPrepareHardware = I2sStreamPrepareHardware;
    cb.EvtAcxStreamReleaseHardware = I2sStreamReleaseHardware;
    cb.EvtAcxStreamRun = I2sStreamRun;
    cb.EvtAcxStreamPause = I2sStreamPause;
    NTSTATUS status = AcxStreamInitAssignAcxStreamCallbacks(streamInit, &cb);
    if (!NT_SUCCESS(status)) return status;

    BOOLEAN isCapture = (circuit == dev->CaptureCircuit) ? TRUE : FALSE;

    ACX_RT_STREAM_CALLBACKS rtCb;
    ACX_RT_STREAM_CALLBACKS_INIT(&rtCb);
    rtCb.EvtAcxStreamAllocateRtPackets = I2sStreamAllocateRtPackets;
    rtCb.EvtAcxStreamFreeRtPackets = I2sStreamFreeRtPackets;
    rtCb.EvtAcxStreamGetHwLatency = I2sStreamGetHwLatency;
    rtCb.EvtAcxStreamGetCurrentPacket = I2sStreamGetCurrentPacket;
    rtCb.EvtAcxStreamGetPresentationPosition = I2sStreamGetPresentationPosition;
    if (isCapture) {
        rtCb.EvtAcxStreamGetCapturePacket = I2sStreamGetCapturePacket;
    } else {
        rtCb.EvtAcxStreamSetRenderPacket = I2sStreamSetRenderPacket;
    }
    status = AcxStreamInitAssignAcxRtStreamCallbacks(streamInit, &rtCb);
    if (!NT_SUCCESS(status)) {
        TraceLoggingWrite(SunxiTrace, "I2sCreateStreamResult",
            TraceLoggingString("AssignRtCallbacks", "Step"),
            TraceLoggingNTStatus(status, "Status"));
        return status;
    }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, I2S_STREAM_CTX);
    attr.ParentObject = circuit;

    ACXSTREAM stream = NULL;
    status = AcxRtStreamCreate(device, circuit, &attr, &streamInit, &stream);
    TraceLoggingWrite(SunxiTrace, "I2sCreateStreamResult",
        TraceLoggingString("CreateRtStream", "Step"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingUInt32(rate, "Rate"),
        TraceLoggingUInt32(channels, "Channels"),
        TraceLoggingUInt32(containerBits, "ContainerBits"),
        TraceLoggingUInt32(validBits, "ValidBits"));
    if (!NT_SUCCESS(status)) return status;

    I2S_STREAM_CTX *sctx = I2sStreamCtx(stream);
    RtlZeroMemory(sctx, sizeof(*sctx));
    sctx->Dev = dev;
    sctx->IsCapture = isCapture;
    sctx->SampleRateHz = rate;
    sctx->Channels = channels;
    sctx->FrameBytes = frameBytes;
    sctx->HwParams.InputClockHz = dev->Link.InputClockHz;
    sctx->HwParams.SampleRateHz = rate;
    sctx->HwParams.Channels = channels;
    sctx->HwParams.Slots = dev->Link.Slots;
    sctx->HwParams.SlotBits = dev->Link.SlotWidth;
    sctx->HwParams.SampleBits = validBits;
    sctx->HwParams.CodecMclkHz = dev->Link.CodecMclkHz;
    sctx->HwParams.Master = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS I2sPrepare(_In_ WDFDEVICE device, _In_ WDFCMRESLIST raw, _In_ WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(raw);
    I2S_DEVICE *dev = I2sDevice(device);
    RtlZeroMemory(dev, sizeof(*dev));

    NTSTATUS status = VerifyFirmware(
        device, resources, &dev->Link,
        &dev->RegPhys, &dev->RegBytes,
        &dev->DmaPhys);
    if (!NT_SUCCESS(status)) return status;

    dev->Regs = (PUCHAR)MmMapIoSpaceEx(
        dev->RegPhys, dev->RegBytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (!dev->Regs) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Quiesce hardware TX/RX on attach */
    SUNXI_I2S_HW_IO io = MakeI2sIo(dev);
    SunxiI2sHwStopTx(&io);
    SunxiI2sHwStopRx(&io);
    if (dev->DmaPhys.QuadPart != 0) {
        dev->DmaRegs = (PUCHAR)MmMapIoSpaceEx(
            dev->DmaPhys, SUNXI_I2S_DMA_CHANNEL_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
        if (dev->DmaRegs) SunxiI2sDmaQuiesceChannel(dev->DmaRegs);
    }

    status = STATUS_SUCCESS;
    if (dev->Link.SupportsRender) {
        status = CreateRenderCircuit(device, dev, &dev->Circuit);
        if (NT_SUCCESS(status)) {
            status = AcxDeviceAddCircuit(device, dev->Circuit);
            if (NT_SUCCESS(status)) {
                dev->CircuitPublished = TRUE;
                if (dev->HdmiJack) {
                    SunxiHdmiBridgeRegisterJack(dev->HdmiJack);
                }
            }
        }
    }
    if (NT_SUCCESS(status) && dev->Link.SupportsCapture) {
        status = CreateCaptureCircuit(device, &dev->CaptureCircuit);
        if (NT_SUCCESS(status)) {
            status = AcxDeviceAddCircuit(device, dev->CaptureCircuit);
            if (NT_SUCCESS(status)) dev->CaptureCircuitPublished = TRUE;
        }
    }

    TraceLoggingWrite(SunxiTrace, "I2sHardwarePrepare",
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingHexUInt64((ULONGLONG)dev->RegPhys.QuadPart, "RegPhys"),
        TraceLoggingHexUInt64((ULONGLONG)dev->DmaPhys.QuadPart, "DmaChannelPhys"),
        TraceLoggingUInt32(dev->Link.TxRequest, "DmaDrq"),
        TraceLoggingUInt32(dev->Link.InputClockHz, "ModuleClockHz"),
        TraceLoggingString(dev->Link.CodecPath, "CodecPath"));

    if (!NT_SUCCESS(status)) {
        if (dev->HdmiJack) {
        SunxiHdmiBridgeUnregisterJack(dev->HdmiJack);
        dev->HdmiJack = NULL;
    }
    if (dev->Circuit) {
            WdfObjectDelete(dev->Circuit);
            dev->Circuit = NULL;
        }
        MmUnmapIoSpace(dev->Regs, dev->RegBytes);
        dev->Regs = NULL;
        if (dev->DmaRegs) {
            MmUnmapIoSpace(dev->DmaRegs, SUNXI_I2S_DMA_CHANNEL_BYTES);
            dev->DmaRegs = NULL;
        }
    }
    return status;
}

static NTSTATUS I2sRelease(_In_ WDFDEVICE device, _In_ WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(resources);
    I2S_DEVICE *dev = I2sDevice(device);
    if (dev->Regs) {
        SUNXI_I2S_HW_IO io = MakeI2sIo(dev);
        if (dev->DmaRegs) SunxiI2sDmaQuiesceChannel(dev->DmaRegs);
        SunxiI2sHwStopTx(&io);
        SunxiI2sHwStopRx(&io);
    }
    if (dev->CaptureCircuit) {
        if (dev->CaptureCircuitPublished) {
            (void)AcxDeviceRemoveCircuit(device, dev->CaptureCircuit);
            dev->CaptureCircuitPublished = FALSE;
        }
        WdfObjectDelete(dev->CaptureCircuit);
        dev->CaptureCircuit = NULL;
    }
    if (dev->HdmiJack) {
        SunxiHdmiBridgeUnregisterJack(dev->HdmiJack);
        dev->HdmiJack = NULL;
    }
    if (dev->Circuit) {
        if (dev->CircuitPublished) {
            (void)AcxDeviceRemoveCircuit(device, dev->Circuit);
            dev->CircuitPublished = FALSE;
        }
        WdfObjectDelete(dev->Circuit);
        dev->Circuit = NULL;
    }
    if (dev->Regs) {
        MmUnmapIoSpace(dev->Regs, dev->RegBytes);
        dev->Regs = NULL;
    }
    if (dev->DmaRegs) {
        MmUnmapIoSpace(dev->DmaRegs, SUNXI_I2S_DMA_CHANNEL_BYTES);
        dev->DmaRegs = NULL;
    }
    return STATUS_SUCCESS;
}

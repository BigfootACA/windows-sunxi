/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "hdmi_audio_provider.hxx"
#include "adapter.hxx"
extern "C" {
#include "../../sunxi_audio/dw_hdmi_audio.h"
}

namespace {

uint8_t AdapterHdmiReadByte(void *ctx, uint32_t reg)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !a->Pipeline.HdmiRegs || reg >= a->Pipeline.HdmiBytes) return 0u;
    return READ_REGISTER_UCHAR(a->Pipeline.HdmiRegs + reg);
}

void AdapterHdmiWriteByte(void *ctx, uint32_t reg, uint8_t val)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !a->Pipeline.HdmiRegs || reg >= a->Pipeline.HdmiBytes) return;
    WRITE_REGISTER_UCHAR(a->Pipeline.HdmiRegs + reg, val);
}

VOID FillSinkInfoLocked(SUNXI_HDMI_AUDIO_PROVIDER *prov, SUNXI_HDMI_AUDIO_SINK_INFO *out)
{
    RtlZeroMemory(out, sizeof(*out));
    out->Size = sizeof(*out);
    out->Version = SUNXI_HDMI_AUDIO_INTERFACE_VERSION;
    if (!prov || !prov->Owner) return;

    Adapter *a = prov->Owner;
    if (a->HdmiTargetId >= a->OutputCount) return;
    const OutputSlot &slot = a->Outputs[a->HdmiTargetId];
    out->Generation = slot.EdidGeneration ? slot.EdidGeneration : 1ULL;
    out->Connected = slot.Connected ? TRUE : FALSE;
    out->IsHdmi = slot.IsHdmi ? TRUE : FALSE;
    out->PixelClockHz = slot.CurrentTiming.PixelClockHz;
    if (slot.Connected && slot.IsHdmi && slot.EdidLength >= 128u) {
        out->EldLength = DwHdmiBuildEldFromEdid(
            slot.Edid,
            static_cast<uint32_t>(slot.EdidLength),
            out->Eld,
            sizeof(out->Eld));
        out->AudioSupported = (out->EldLength >= 20u) ? TRUE : FALSE;
    }
}

VOID ProvRef(PVOID ctx)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (p) InterlockedIncrement(&p->RefCount);
}

VOID ProvDeref(PVOID ctx)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (p) InterlockedDecrement(&p->RefCount);
}

NTSTATUS ProvQuerySink(PVOID ctx, SUNXI_HDMI_AUDIO_SINK_INFO *sinkInfo)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (!p || !p->Initialized || !sinkInfo) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&p->Lock, Executive, KernelMode, FALSE, nullptr);
    FillSinkInfoLocked(p, sinkInfo);
    KeReleaseMutex(&p->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS ProvConfigureAudio(PVOID ctx, const SUNXI_HDMI_AUDIO_CONFIG *cfg)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (!p || !p->Initialized || !p->Owner || !cfg) return STATUS_INVALID_PARAMETER;
    Adapter *a = p->Owner;
    if (!a->Pipeline.HdmiRegs) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&p->Lock, Executive, KernelMode, FALSE, nullptr);
    SUNXI_HDMI_AUDIO_SINK_INFO sink = {};
    FillSinkInfoLocked(p, &sink);
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    if (sink.Connected && sink.IsHdmi && sink.PixelClockHz >= 25000000u) {
        DW_HDMI_AUDIO_IO io = { a, AdapterHdmiReadByte, AdapterHdmiWriteByte };
        DW_HDMI_AUDIO_PARAMS params = {};
        params.PixelClockHz = sink.PixelClockHz;
        params.SampleRateHz = cfg->SampleRateHz;
        params.Channels = cfg->Channels;
        params.SampleBits = cfg->SampleBits;
        params.NonPcm = cfg->NonPcm ? true : false;
        status = DwHdmiAudioConfigure(&io, &params) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }
    KeReleaseMutex(&p->Lock, FALSE);
    return status;
}

NTSTATUS ProvSetAudioMute(PVOID ctx, BOOLEAN mute)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (!p || !p->Initialized || !p->Owner) return STATUS_INVALID_PARAMETER;
    Adapter *a = p->Owner;
    if (!a->Pipeline.HdmiRegs) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&p->Lock, Executive, KernelMode, FALSE, nullptr);
    DW_HDMI_AUDIO_IO io = { a, AdapterHdmiReadByte, AdapterHdmiWriteByte };
    NTSTATUS status = DwHdmiAudioSetMute(&io, mute ? true : false)
                          ? STATUS_SUCCESS
                          : STATUS_IO_DEVICE_ERROR;
    KeReleaseMutex(&p->Lock, FALSE);
    return status;
}

NTSTATUS ProvRegisterNotify(
    PVOID ctx,
    PFN_SUNXI_HDMI_AUDIO_NOTIFY cb,
    PVOID cbCtx,
    PVOID *cookie)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (!p || !p->Initialized || !cb || !cookie) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&p->Lock, Executive, KernelMode, FALSE, nullptr);
    if (p->NotifyCb) {
        KeReleaseMutex(&p->Lock, FALSE);
        return STATUS_DEVICE_BUSY;
    }
    p->NotifyCb = cb;
    p->NotifyCtx = cbCtx;
    *cookie = p;
    KeReleaseMutex(&p->Lock, FALSE);
    return STATUS_SUCCESS;
}

VOID ProvUnregisterNotify(PVOID ctx, PVOID cookie)
{
    auto *p = static_cast<SUNXI_HDMI_AUDIO_PROVIDER *>(ctx);
    if (!p || !p->Initialized || cookie != p) return;
    KeWaitForSingleObject(&p->Lock, Executive, KernelMode, FALSE, nullptr);
    p->NotifyCb = nullptr;
    p->NotifyCtx = nullptr;
    KeReleaseMutex(&p->Lock, FALSE);
}

} // namespace

VOID SunxiHdmiAudioProviderInit(SUNXI_HDMI_AUDIO_PROVIDER *prov, Adapter *owner)
{
    if (!prov) return;
    RtlZeroMemory(prov, sizeof(*prov));
    KeInitializeMutex(&prov->Lock, 0);
    prov->Owner = owner;
    prov->Initialized = TRUE;
}

VOID SunxiHdmiAudioProviderPublish(SUNXI_HDMI_AUDIO_PROVIDER *prov, PDEVICE_OBJECT pdo)
{
    if (!prov || !prov->Initialized || !pdo || prov->InterfacePublished) return;
    NTSTATUS st = IoRegisterDeviceInterface(
        pdo, &GUID_SUNXI_HDMI_AUDIO_INTERFACE, nullptr, &prov->SymLink);
    if (NT_SUCCESS(st)) {
        (void)IoSetDeviceInterfaceState(&prov->SymLink, TRUE);
        prov->InterfacePublished = TRUE;
    }
}

VOID SunxiHdmiAudioProviderUnpublish(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Initialized) return;
    if (prov->InterfacePublished && prov->SymLink.Buffer) {
        (void)IoSetDeviceInterfaceState(&prov->SymLink, FALSE);
        RtlFreeUnicodeString(&prov->SymLink);
        prov->InterfacePublished = FALSE;
    }
}

VOID SunxiHdmiAudioProviderNotifySinkChange(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Initialized) return;
    SUNXI_HDMI_AUDIO_SINK_INFO sink = {};
    PFN_SUNXI_HDMI_AUDIO_NOTIFY cb = nullptr;
    PVOID cbCtx = nullptr;

    KeWaitForSingleObject(&prov->Lock, Executive, KernelMode, FALSE, nullptr);
    FillSinkInfoLocked(prov, &sink);
    cb = prov->NotifyCb;
    cbCtx = prov->NotifyCtx;
    KeReleaseMutex(&prov->Lock, FALSE);

    if (cb) {
        cb(cbCtx, &sink);
    }
}

NTSTATUS SunxiHdmiAudioProviderQueryInterface(
    SUNXI_HDMI_AUDIO_PROVIDER *prov,
    const GUID *ifaceType,
    USHORT size,
    USHORT version,
    PINTERFACE outIface)
{
    if (!prov || !prov->Initialized || !ifaceType || !outIface) return STATUS_INVALID_PARAMETER;
    if (!IsEqualGUID(*ifaceType, GUID_SUNXI_HDMI_AUDIO_INTERFACE)) return STATUS_NOT_SUPPORTED;
    if (version != SUNXI_HDMI_AUDIO_INTERFACE_VERSION ||
        size < sizeof(SUNXI_HDMI_AUDIO_INTERFACE)) {
        return STATUS_INVALID_PARAMETER;
    }

    auto *out = reinterpret_cast<SUNXI_HDMI_AUDIO_INTERFACE *>(outIface);
    RtlZeroMemory(out, sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_HDMI_AUDIO_INTERFACE_VERSION;
    out->Header.Context = prov;
    out->Header.InterfaceReference = ProvRef;
    out->Header.InterfaceDereference = ProvDeref;
    out->QuerySink = ProvQuerySink;
    out->ConfigureAudio = ProvConfigureAudio;
    out->SetAudioMute = ProvSetAudioMute;
    out->RegisterNotify = ProvRegisterNotify;
    out->UnregisterNotify = ProvUnregisterNotify;
    ProvRef(prov);
    return STATUS_SUCCESS;
}

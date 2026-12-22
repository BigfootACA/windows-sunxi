/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "hdmi_audio_provider.hxx"
#include "adapter.hxx"
extern "C" {
#include "../../sunxi_audio/sunxi_hdmi_audio_interface.h"
#include "../../sunxi_audio/dw_hdmi_audio.h"
}

struct SUNXI_HDMI_AUDIO_PROVIDER_OBJ {
    KMUTEX Lock;
    Adapter *Owner;
    BOOLEAN Active;
    volatile LONG ActiveAtomic;
    BOOLEAN InterfacePublished;
    UNICODE_STRING SymLink;
    PCALLBACK_OBJECT CallbackObj;
    PVOID CallbackReg;
    PFN_SUNXI_HDMI_AUDIO_NOTIFY NotifyCb;
    PVOID NotifyCtx;
    volatile LONG RefCount;
    KEVENT ZeroRefsEvent;

    /* Cached HDMI sink snapshot protected by Lock. */
    UINT64 Generation;
    BOOLEAN Connected;
    BOOLEAN IsHdmi;
    UINT32 PixelClockHz;
    UCHAR Edid[512];
    SIZE_T EdidLength;
};

namespace {

static constexpr ULONG kHdmiAudioPoolTag = 'AdHS';

uint8_t AdapterHdmiReadByte(void *ctx, uint32_t reg)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !a->Pipe.Hdmi || reg >= a->Pipe.Lengths[3]) return 0u;
    return READ_REGISTER_UCHAR(a->Pipe.Hdmi + reg);
}

void AdapterHdmiWriteByte(void *ctx, uint32_t reg, uint8_t val)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !a->Pipe.Hdmi || reg >= a->Pipe.Lengths[3]) return;
    WRITE_REGISTER_UCHAR(a->Pipe.Hdmi + reg, val);
}

VOID FillSinkInfoLocked(const SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj, SUNXI_HDMI_AUDIO_SINK_INFO *out)
{
    RtlZeroMemory(out, sizeof(*out));
    out->Size = sizeof(*out);
    out->Version = SUNXI_HDMI_AUDIO_INTERFACE_VERSION;
    if (!obj || !obj->Active) return;

    out->Generation = obj->Generation ? obj->Generation : 1ULL;
    out->Connected = obj->Connected;
    out->IsHdmi = obj->IsHdmi;
    out->PixelClockHz = obj->PixelClockHz;
    if (obj->Connected && obj->IsHdmi && obj->EdidLength >= 128u) {
        out->EldLength = DwHdmiBuildEldFromEdid(
            obj->Edid,
            static_cast<uint32_t>(obj->EdidLength),
            out->Eld,
            sizeof(out->Eld));
        out->AudioSupported = (out->EldLength >= 20u) ? TRUE : FALSE;
    }
}

VOID ProvRef(PVOID ctx)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj) return;
    if (InterlockedIncrement(&obj->RefCount) == 2) {
        KeClearEvent(&obj->ZeroRefsEvent);
    }
}

VOID ProvDeref(PVOID ctx)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj) return;
    const LONG rem = InterlockedDecrement(&obj->RefCount);
    if (rem == 1) {
        KeSetEvent(&obj->ZeroRefsEvent, IO_NO_INCREMENT, FALSE);
    } else if (rem == 0) {
        if (obj->SymLink.Buffer) {
            RtlFreeUnicodeString(&obj->SymLink);
        }
        ExFreePoolWithTag(obj, kHdmiAudioPoolTag);
    }
}

NTSTATUS ProvQuerySink(PVOID ctx, SUNXI_HDMI_AUDIO_SINK_INFO *sinkInfo)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj || !sinkInfo) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    if (!obj->Active || !obj->Owner) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    FillSinkInfoLocked(obj, sinkInfo);
    KeReleaseMutex(&obj->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS ProvConfigureAudio(PVOID ctx, const SUNXI_HDMI_AUDIO_CONFIG *cfg)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj || !cfg) return STATUS_INVALID_PARAMETER;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    Adapter *a = obj->Owner;
    if (!obj->Active || !a || !a->Pipe.Hdmi || a->Pipe.Lengths[3] == 0u) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    SUNXI_HDMI_AUDIO_SINK_INFO sink = {};
    FillSinkInfoLocked(obj, &sink);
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
    KeReleaseMutex(&obj->Lock, FALSE);
    return status;
}

NTSTATUS ProvSetAudioMute(PVOID ctx, BOOLEAN mute)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj) return STATUS_INVALID_PARAMETER;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    Adapter *a = obj->Owner;
    if (!obj->Active || !a || !a->Pipe.Hdmi || a->Pipe.Lengths[3] == 0u) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    DW_HDMI_AUDIO_IO io = { a, AdapterHdmiReadByte, AdapterHdmiWriteByte };
    NTSTATUS status = DwHdmiAudioSetMute(&io, mute ? true : false)
                          ? STATUS_SUCCESS
                          : STATUS_IO_DEVICE_ERROR;
    KeReleaseMutex(&obj->Lock, FALSE);
    return status;
}

NTSTATUS ProvRegisterNotify(
    PVOID ctx,
    PFN_SUNXI_HDMI_AUDIO_NOTIFY cb,
    PVOID cbCtx,
    PVOID *cookie)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj || !cb || !cookie) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    if (!obj->Active || !obj->Owner) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    if (obj->NotifyCb) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return STATUS_DEVICE_BUSY;
    }
    obj->NotifyCb = cb;
    obj->NotifyCtx = cbCtx;
    *cookie = obj;
    KeReleaseMutex(&obj->Lock, FALSE);
    return STATUS_SUCCESS;
}

VOID ProvUnregisterNotify(PVOID ctx, PVOID cookie)
{
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(ctx);
    if (!obj || cookie != obj) return;
    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    obj->NotifyCb = nullptr;
    obj->NotifyCtx = nullptr;
    KeReleaseMutex(&obj->Lock, FALSE);
}

VOID PopulateInterfaceStruct(SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj, SUNXI_HDMI_AUDIO_INTERFACE *out)
{
    RtlZeroMemory(out, sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_HDMI_AUDIO_INTERFACE_VERSION;
    out->Header.Context = obj;
    out->Header.InterfaceReference = ProvRef;
    out->Header.InterfaceDereference = ProvDeref;
    out->QuerySink = ProvQuerySink;
    out->ConfigureAudio = ProvConfigureAudio;
    out->SetAudioMute = ProvSetAudioMute;
    out->RegisterNotify = ProvRegisterNotify;
    out->UnregisterNotify = ProvUnregisterNotify;
}

/*
 * ExNotifyCallback runs at DISPATCH_LEVEL: only touch non-paged fields and
 * interlocked operations here (never acquire KMUTEX).
 */
VOID NTAPI HdmiAudioQueryCallback(PVOID context, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(arg2);
    auto *obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(context);
    auto *req = static_cast<SUNXI_HDMI_AUDIO_QUERY_REQ *>(arg1);
    if (!obj || !req || req->Magic != SUNXI_HDMI_AUDIO_QUERY_MAGIC) return;
    if (!req->InterfaceType || !req->OutInterface) {
        req->Status = STATUS_INVALID_PARAMETER;
        return;
    }
    if (!IsEqualGUID(*req->InterfaceType, GUID_SUNXI_HDMI_AUDIO_INTERFACE)) {
        return;
    }
    if (req->Version != SUNXI_HDMI_AUDIO_INTERFACE_VERSION ||
        req->Size < sizeof(SUNXI_HDMI_AUDIO_INTERFACE)) {
        req->Status = STATUS_INVALID_PARAMETER;
        return;
    }
    if (InterlockedCompareExchange(&obj->ActiveAtomic, 1, 1) != 1) {
        req->Status = STATUS_DEVICE_NOT_READY;
        return;
    }
    ProvRef(obj);
    PopulateInterfaceStruct(obj, req->OutInterface);
    req->Status = STATUS_SUCCESS;
}

} // namespace

VOID SunxiHdmiAudioProviderInit(SUNXI_HDMI_AUDIO_PROVIDER *prov, Adapter *owner)
{
    if (!prov) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    if (!obj) {
        obj = static_cast<SUNXI_HDMI_AUDIO_PROVIDER_OBJ *>(
            ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*obj), kHdmiAudioPoolTag));
        if (!obj) return;
        KeInitializeMutex(&obj->Lock, 0);
        KeInitializeEvent(&obj->ZeroRefsEvent, NotificationEvent, TRUE);
        obj->RefCount = 1;
        prov->Obj = obj;
    }
    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    obj->Owner = owner;
    obj->Active = (owner != nullptr) ? TRUE : FALSE;
    InterlockedExchange(&obj->ActiveAtomic, (owner != nullptr) ? 1 : 0);
    KeReleaseMutex(&obj->Lock, FALSE);
}

VOID SunxiHdmiAudioProviderPublish(SUNXI_HDMI_AUDIO_PROVIDER *prov, PDEVICE_OBJECT pdo)
{
    if (!prov || !prov->Obj || !pdo) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    UNICODE_STRING symLink = {};
    BOOLEAN shouldEnable = FALSE;
    BOOLEAN needCallback = FALSE;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    if (obj->Active) {
        if (!obj->CallbackReg) {
            needCallback = TRUE;
        }
        if (!obj->InterfacePublished) {
            if (!obj->SymLink.Buffer) {
                NTSTATUS st = IoRegisterDeviceInterface(
                    pdo, &GUID_SUNXI_HDMI_AUDIO_INTERFACE, nullptr, &obj->SymLink);
                if (!NT_SUCCESS(st)) {
                    KeReleaseMutex(&obj->Lock, FALSE);
                    return;
                }
            }
            symLink = obj->SymLink;
            obj->InterfacePublished = TRUE;
            shouldEnable = TRUE;
        }
    }
    KeReleaseMutex(&obj->Lock, FALSE);

    if (needCallback) {
        UNICODE_STRING cbName;
        RtlInitUnicodeString(&cbName, SUNXI_HDMI_AUDIO_CALLBACK_NAME);
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(
            &oa, &cbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, nullptr, nullptr);
        PCALLBACK_OBJECT cbObj = nullptr;
        NTSTATUS cst = ExCreateCallback(&cbObj, &oa, TRUE, TRUE);
        if (NT_SUCCESS(cst) && cbObj) {
            PVOID reg = ExRegisterCallback(cbObj, HdmiAudioQueryCallback, obj);
            KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
            if (obj->Active && !obj->CallbackReg && reg) {
                obj->CallbackObj = cbObj;
                obj->CallbackReg = reg;
                cbObj = nullptr;
                reg = nullptr;
            }
            KeReleaseMutex(&obj->Lock, FALSE);
            if (reg) ExUnregisterCallback(reg);
            if (cbObj) ObDereferenceObject(cbObj);
        }
    }

    if (shouldEnable && symLink.Buffer) {
        (void)IoSetDeviceInterfaceState(&symLink, TRUE);
    }
}

VOID SunxiHdmiAudioProviderDetach(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Obj) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    PVOID cbReg = nullptr;
    PCALLBACK_OBJECT cbObj = nullptr;

    InterlockedExchange(&obj->ActiveAtomic, 0);

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    cbReg = obj->CallbackReg;
    cbObj = obj->CallbackObj;
    obj->CallbackReg = nullptr;
    obj->CallbackObj = nullptr;
    KeReleaseMutex(&obj->Lock, FALSE);

    /* Wait for any in-flight ExNotifyCallback to complete before clearing Owner. */
    if (cbReg) ExUnregisterCallback(cbReg);
    if (cbObj) ObDereferenceObject(cbObj);

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    obj->Active = FALSE;
    obj->Owner = nullptr;
    obj->Connected = FALSE;
    KeReleaseMutex(&obj->Lock, FALSE);
}

VOID SunxiHdmiAudioProviderUnpublish(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Obj) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    UNICODE_STRING symLink = {};
    BOOLEAN wasPublished = FALSE;
    PFN_SUNXI_HDMI_AUDIO_NOTIFY cb = nullptr;
    PVOID cbCtx = nullptr;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    cb = obj->NotifyCb;
    cbCtx = obj->NotifyCtx;
    obj->NotifyCb = nullptr;
    obj->NotifyCtx = nullptr;
    if (obj->InterfacePublished && obj->SymLink.Buffer) {
        symLink = obj->SymLink;
        obj->InterfacePublished = FALSE;
        wasPublished = TRUE;
    }
    KeReleaseMutex(&obj->Lock, FALSE);

    /* Synchronously notify consumer to drop interface pointers before driver unload. */
    if (cb) {
        SUNXI_HDMI_AUDIO_SINK_INFO detachInfo = {};
        detachInfo.Size = sizeof(detachInfo);
        detachInfo.Version = SUNXI_HDMI_AUDIO_VERSION_DETACHED;
        cb(cbCtx, &detachInfo);
    }

    if (wasPublished && symLink.Buffer) {
        (void)IoSetDeviceInterfaceState(&symLink, FALSE);
    }
}

VOID SunxiHdmiAudioProviderDestroy(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Obj) return;
    SunxiHdmiAudioProviderDetach(prov);
    SunxiHdmiAudioProviderUnpublish(prov);
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    LARGE_INTEGER timeout;
    timeout.QuadPart = -50000000LL; /* 5 seconds */
    (void)KeWaitForSingleObject(&obj->ZeroRefsEvent, Executive, KernelMode, FALSE, &timeout);
    prov->Obj = nullptr;
    ProvDeref(obj);
}

VOID SunxiHdmiAudioProviderSyncFromAdapter(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Obj) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    Adapter *a = obj->Owner;
    if (!obj->Active || !a || a->HdmiTargetId >= a->OutputCount) {
        obj->Connected = FALSE;
        obj->IsHdmi = FALSE;
        obj->PixelClockHz = 0u;
        obj->EdidLength = 0u;
        KeReleaseMutex(&obj->Lock, FALSE);
        return;
    }
    const OutputSlot &slot = a->Outputs[a->HdmiTargetId];
    obj->Generation = slot.EdidGeneration ? slot.EdidGeneration : 1ULL;
    obj->Connected = slot.Connected ? TRUE : FALSE;
    obj->IsHdmi = slot.IsHdmi ? TRUE : FALSE;
    obj->PixelClockHz = slot.CurrentTiming.hz;
    const SIZE_T copyLen = (slot.EdidLength <= sizeof(obj->Edid)) ? slot.EdidLength : sizeof(obj->Edid);
    if (copyLen > 0u) {
        RtlCopyMemory(obj->Edid, slot.Edid, copyLen);
    }
    obj->EdidLength = copyLen;
    KeReleaseMutex(&obj->Lock, FALSE);
}

VOID SunxiHdmiAudioProviderUpdateFromHotplug(
    SUNXI_HDMI_AUDIO_PROVIDER *prov,
    UINT64 generation,
    BOOLEAN connected,
    BOOLEAN isHdmi,
    UINT32 pixelClockHz,
    const UCHAR *edid,
    SIZE_T edidLen)
{
    if (!prov || !prov->Obj) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    if (!obj->Active) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return;
    }
    obj->Generation = generation ? generation : 1ULL;
    obj->Connected = connected;
    obj->IsHdmi = isHdmi;
    if (pixelClockHz > 0u) {
        obj->PixelClockHz = pixelClockHz;
    }
    if (connected && edid && edidLen > 0u) {
        const SIZE_T copyLen = (edidLen <= sizeof(obj->Edid)) ? edidLen : sizeof(obj->Edid);
        RtlCopyMemory(obj->Edid, edid, copyLen);
        obj->EdidLength = copyLen;
    } else if (!connected) {
        obj->EdidLength = 0u;
    }
    KeReleaseMutex(&obj->Lock, FALSE);
}

VOID SunxiHdmiAudioProviderNotifySinkChange(SUNXI_HDMI_AUDIO_PROVIDER *prov)
{
    if (!prov || !prov->Obj) return;
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    SUNXI_HDMI_AUDIO_SINK_INFO sink = {};
    PFN_SUNXI_HDMI_AUDIO_NOTIFY cb = nullptr;
    PVOID cbCtx = nullptr;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    if (obj->Active) {
        FillSinkInfoLocked(obj, &sink);
        cb = obj->NotifyCb;
        cbCtx = obj->NotifyCtx;
    }
    KeReleaseMutex(&obj->Lock, FALSE);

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
    if (!prov || !ifaceType || !outIface) return STATUS_INVALID_PARAMETER;
    if (!IsEqualGUID(*ifaceType, GUID_SUNXI_HDMI_AUDIO_INTERFACE)) return STATUS_NOT_SUPPORTED;
    if (version != SUNXI_HDMI_AUDIO_INTERFACE_VERSION ||
        size < sizeof(SUNXI_HDMI_AUDIO_INTERFACE)) {
        return STATUS_INVALID_PARAMETER;
    }

    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *obj = prov->Obj;
    if (!obj) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&obj->Lock, Executive, KernelMode, FALSE, nullptr);
    if (!obj->Active || !obj->Owner) {
        KeReleaseMutex(&obj->Lock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    ProvRef(obj);
    KeReleaseMutex(&obj->Lock, FALSE);

    auto *out = reinterpret_cast<SUNXI_HDMI_AUDIO_INTERFACE *>(outIface);
    PopulateInterfaceStruct(obj, out);
    return STATUS_SUCCESS;
}

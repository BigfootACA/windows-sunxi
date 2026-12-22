/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdmguid.h>
#include <windef.h>
#include <wdf.h>
#define NOBITMAP
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <acx.h>
#include <ntstrsafe.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "sunxi_hdmi_audio_interface.h"
#include "hdmi_bridge.h"
#include "readiness.h"

#define HDMI_PIN_BRIDGE_SINK   0u
#define HDMI_PIN_SPEAKER_OUT   1u

static const GUID HdmiCodecComponent =
    {0x5e71a9c2, 0x4b12, 0x4837, {0x9d, 0x2a, 0x81, 0x3b, 0x40, 0x71, 0x0a, 0x10}};

typedef struct _HDMI_CODEC {
    CHAR I2sPath[128];
    CHAR DisplayPath[128];
    BOOLEAN Prepared;
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    PVOID PnpNotifyEntry;
    WDFIOTARGET DisplayTarget;
    SUNXI_HDMI_AUDIO_INTERFACE DisplayIface;
    BOOLEAN DisplayBound;
    PVOID DisplayNotifyCookie;
    SUNXI_HDMI_AUDIO_SINK_INFO SinkInfo;
    HDMI_SNAPSHOT Snapshot;
    ACXCIRCUIT Circuit;
    ACXJACK Jack;
    ACXMUTE Mute;
    BOOLEAN UserMuted;
    ULONG SupportedRateMask; /* CEA-861 SAD rate mask: bit1=44.1k, bit2=48k, bit4=96k, bit6=192k */
    BOOLEAN CircuitPublished;
} HDMI_CODEC;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HDMI_CODEC, Codec)

static KSPIN_LOCK g_HdmiBridgeSpin;
static volatile LONG g_HdmiBridgeLockInit = 0;
static HDMI_CODEC *g_ActiveHdmiCodec = NULL;
static ACXJACK g_I2sHdmiJack = NULL;

static VOID EnsureBridgeLock(VOID)
{
    if (InterlockedCompareExchange(&g_HdmiBridgeLockInit, 1, 0) == 0) {
        KeInitializeSpinLock(&g_HdmiBridgeSpin);
        InterlockedExchange(&g_HdmiBridgeLockInit, 2);
    } else {
        while (InterlockedCompareExchange(&g_HdmiBridgeLockInit, 2, 2) != 2) {
            KeStallExecutionProcessor(1);
        }
    }
}

static VOID NotifyI2sJack(VOID)
{
    EnsureBridgeLock();
    KIRQL irql;
    KeAcquireSpinLock(&g_HdmiBridgeSpin, &irql);
    ACXJACK jack = g_I2sHdmiJack;
    if (jack) WdfObjectReference(jack);
    KeReleaseSpinLock(&g_HdmiBridgeSpin, irql);
    if (jack) {
        AcxJackChangeStateNotification(jack);
        WdfObjectDereference(jack);
    }
}

VOID SunxiHdmiBridgeRegisterJack(_In_ ACXJACK Jack)
{
    if (!Jack) return;
    EnsureBridgeLock();
    KIRQL irql;
    KeAcquireSpinLock(&g_HdmiBridgeSpin, &irql);
    g_I2sHdmiJack = Jack;
    KeReleaseSpinLock(&g_HdmiBridgeSpin, irql);
    AcxJackChangeStateNotification(Jack);
}

VOID SunxiHdmiBridgeUnregisterJack(_In_ ACXJACK Jack)
{
    EnsureBridgeLock();
    KIRQL irql;
    KeAcquireSpinLock(&g_HdmiBridgeSpin, &irql);
    if (g_I2sHdmiJack == Jack) {
        g_I2sHdmiJack = NULL;
    }
    KeReleaseSpinLock(&g_HdmiBridgeSpin, irql);
}

static HDMI_CODEC *AcquireActiveCodec(VOID)
{
    EnsureBridgeLock();
    KIRQL irql;
    KeAcquireSpinLock(&g_HdmiBridgeSpin, &irql);
    HDMI_CODEC *c = g_ActiveHdmiCodec;
    if (c && c->Device) {
        WdfObjectReference(c->Device);
    } else {
        c = NULL;
    }
    KeReleaseSpinLock(&g_HdmiBridgeSpin, irql);
    return c;
}

BOOLEAN SunxiHdmiBridgeIsConnected(VOID)
{
    HDMI_CODEC *c = AcquireActiveCodec();
    if (!c) return FALSE;
    WdfWaitLockAcquire(c->Lock, NULL);
    BOOLEAN connected = c->Snapshot.connected ? TRUE : FALSE;
    WdfWaitLockRelease(c->Lock);
    WdfObjectDereference(c->Device);
    return connected;
}

NTSTATUS SunxiHdmiBridgeConfigure(_In_ const SUNXI_HDMI_AUDIO_CONFIG *Config)
{
    if (!Config) return STATUS_INVALID_PARAMETER;
    HDMI_CODEC *c = AcquireActiveCodec();
    if (!c) return STATUS_DEVICE_NOT_READY;
    WdfWaitLockAcquire(c->Lock, NULL);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (c->DisplayBound && c->DisplayIface.ConfigureAudio) {
        st = c->DisplayIface.ConfigureAudio(c->DisplayIface.Header.Context, Config);
    }
    WdfWaitLockRelease(c->Lock);
    WdfObjectDereference(c->Device);
    TraceLoggingWrite(SunxiTrace, "HdmiAudioConfigure",
        TraceLoggingNTStatus(st, "Status"),
        TraceLoggingUInt32(Config->SampleRateHz, "SampleRateHz"),
        TraceLoggingUInt32(Config->Channels, "Channels"),
        TraceLoggingUInt32(Config->SampleBits, "SampleBits"));
    return st;
}

NTSTATUS SunxiHdmiBridgeSetMute(_In_ BOOLEAN Mute)
{
    HDMI_CODEC *c = AcquireActiveCodec();
    if (!c) return STATUS_DEVICE_NOT_READY;
    WdfWaitLockAcquire(c->Lock, NULL);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (c->DisplayBound && c->DisplayIface.SetAudioMute) {
        st = c->DisplayIface.SetAudioMute(c->DisplayIface.Header.Context, Mute);
    }
    WdfWaitLockRelease(c->Lock);
    WdfObjectDereference(c->Device);
    TraceLoggingWrite(SunxiTrace, "HdmiAudioSetMute",
        TraceLoggingNTStatus(st, "Status"),
        TraceLoggingBoolean(Mute, "Mute"));
    return st;
}

typedef struct _HDMI_MUTE_CTX {
    HDMI_CODEC *Codec;
} HDMI_MUTE_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HDMI_MUTE_CTX, HdmiMuteCtx)

typedef struct _HDMI_STREAM_CTX {
    HDMI_CODEC *Codec;
    SUNXI_HDMI_AUDIO_CONFIG Config;
    BOOLEAN Configured;
} HDMI_STREAM_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HDMI_STREAM_CTX, HdmiStreamCtx)

typedef struct _HDMI_JACK_CTX {
    HDMI_CODEC *Codec;
} HDMI_JACK_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HDMI_JACK_CTX, HdmiJackCtx)

NTSTATUS SunxiAudioHdmiAdd(_In_ WDFDRIVER driver, _Inout_ PWDFDEVICE_INIT init);
static EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
static EVT_WDF_DEVICE_D0_ENTRY Enter;
static EVT_WDF_DEVICE_D0_EXIT Exit;
static EVT_ACX_CIRCUIT_CREATE_STREAM HdmiCreateStream;
static EVT_ACX_STREAM_PREPARE_HARDWARE HdmiStreamPrepareHardware;
static EVT_ACX_STREAM_RELEASE_HARDWARE HdmiStreamReleaseHardware;
static EVT_ACX_STREAM_RUN HdmiStreamRun;
static EVT_ACX_STREAM_PAUSE HdmiStreamPause;
static EVT_ACX_JACK_RETRIEVE_PRESENCE_STATE HdmiJackRetrievePresence;
static EVT_ACX_MUTE_ASSIGN_STATE HdmiMuteAssignState;
static EVT_ACX_MUTE_RETRIEVE_STATE HdmiMuteRetrieveState;

static ULONG ParseEldLpcmRates(const UCHAR *eld, ULONG len)
{
    ULONG mask = (1u << 2); /* default 48 kHz */
    if (!eld || len < 20u) return mask;
    ULONG mnLen = eld[4] & 0x1Fu;
    ULONG sadCount = (eld[5] >> 4) & 0x0Fu;
    ULONG sadOff = 20u + mnLen;
    for (ULONG i = 0u; i < sadCount && sadOff + 3u <= len; ++i, sadOff += 3u) {
        UCHAR fmtCode = (eld[sadOff] >> 3) & 0x0Fu;
        if (fmtCode == 1u) { /* LPCM */
            mask |= eld[sadOff + 1u];
        }
    }
    return mask;
}

static VOID UpdateSnapshotLocked(HDMI_CODEC *c)
{
    RtlZeroMemory(&c->Snapshot, sizeof(c->Snapshot));
    c->Snapshot.version = HDMI_SNAPSHOT_VERSION;
    c->Snapshot.size = sizeof(c->Snapshot);
    c->Snapshot.generation = c->SinkInfo.Generation;
    c->Snapshot.i2s_provider = (c->I2sPath[0] != '\0') ? (const void *)c->I2sPath : NULL;
    c->Snapshot.display_provider = c->DisplayBound ? (const void *)&c->DisplayIface : NULL;
    c->Snapshot.connected = c->DisplayBound && c->SinkInfo.Connected && c->SinkInfo.IsHdmi;
    c->Snapshot.eld_verified = c->DisplayBound && c->SinkInfo.EldLength >= 20u;
    c->Snapshot.lpcm_verified = c->DisplayBound && c->SinkInfo.AudioSupported;
    c->Snapshot.clock_verified = c->DisplayBound && c->SinkInfo.PixelClockHz >= 25000000u;
    c->SupportedRateMask = ParseEldLpcmRates(c->SinkInfo.Eld, c->SinkInfo.EldLength);
    c->Snapshot.channels = 2u;
    c->Snapshot.sample_rate = 48000u;
    c->Snapshot.sample_bits = 24u;
    c->Snapshot.slot_bits = 32u;
    c->Snapshot.slots = 2u;
}

_Use_decl_annotations_
static NTSTATUS HdmiMuteAssignState(ACXMUTE mute, ULONG channel, ULONG state)
{
    UNREFERENCED_PARAMETER(channel);
    HDMI_MUTE_CTX *mctx = HdmiMuteCtx(mute);
    HDMI_CODEC *c = mctx ? mctx->Codec : NULL;
    if (!c) return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(c->Lock, NULL);
    c->UserMuted = (state != 0u) ? TRUE : FALSE;
    if (c->DisplayBound && c->DisplayIface.SetAudioMute) {
        (void)c->DisplayIface.SetAudioMute(c->DisplayIface.Header.Context, c->UserMuted);
    }
    WdfWaitLockRelease(c->Lock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS HdmiMuteRetrieveState(ACXMUTE mute, ULONG channel, ULONG *state)
{
    UNREFERENCED_PARAMETER(channel);
    if (!state) return STATUS_INVALID_PARAMETER;
    HDMI_MUTE_CTX *mctx = HdmiMuteCtx(mute);
    HDMI_CODEC *c = mctx ? mctx->Codec : NULL;
    if (!c) {
        *state = 0u;
        return STATUS_SUCCESS;
    }
    WdfWaitLockAcquire(c->Lock, NULL);
    *state = c->UserMuted ? 1u : 0u;
    WdfWaitLockRelease(c->Lock);
    return STATUS_SUCCESS;
}

static VOID DetachDisplayProviderLocked(HDMI_CODEC *c);

static VOID HdmiDisplaySinkNotify(
    _In_ PVOID Context,
    _In_ const SUNXI_HDMI_AUDIO_SINK_INFO *SinkInfo)
{
    HDMI_CODEC *c = (HDMI_CODEC *)Context;
    if (!c || !SinkInfo) return;

    if (SinkInfo->Version == SUNXI_HDMI_AUDIO_VERSION_DETACHED) {
        WdfWaitLockAcquire(c->Lock, NULL);
        c->DisplayNotifyCookie = NULL;
        DetachDisplayProviderLocked(c);
        ACXJACK jack = c->Jack;
        WdfWaitLockRelease(c->Lock);
        if (jack) {
            AcxJackChangeStateNotification(jack);
        }
        NotifyI2sJack();
        TraceLoggingWrite(SunxiTrace, "HdmiAudioBind",
            TraceLoggingString("SyncDetach", "Step"),
            TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
        return;
    }

    WdfWaitLockAcquire(c->Lock, NULL);
    c->SinkInfo = *SinkInfo;
    UpdateSnapshotLocked(c);
    ACXJACK jack = c->Jack;
    WdfWaitLockRelease(c->Lock);

    if (jack) {
        AcxJackChangeStateNotification(jack);
    }
    NotifyI2sJack();
    TraceLoggingWrite(SunxiTrace, "HdmiAudioSinkNotify",
        TraceLoggingBoolean(SinkInfo->Connected, "Connected"),
        TraceLoggingBoolean(SinkInfo->IsHdmi, "IsHdmi"),
        TraceLoggingBoolean(SinkInfo->AudioSupported, "AudioSupported"),
        TraceLoggingUInt32(SinkInfo->PixelClockHz, "PixelClockHz"),
        TraceLoggingUInt32(SinkInfo->EldLength, "EldLength"));
}

static VOID DetachDisplayProviderLocked(HDMI_CODEC *c)
{
    if (c->DisplayBound) {
        if (c->DisplayNotifyCookie && c->DisplayIface.UnregisterNotify) {
            c->DisplayIface.UnregisterNotify(c->DisplayIface.Header.Context, c->DisplayNotifyCookie);
            c->DisplayNotifyCookie = NULL;
        }
        if (c->DisplayIface.Header.InterfaceDereference) {
            c->DisplayIface.Header.InterfaceDereference(c->DisplayIface.Header.Context);
        }
        RtlZeroMemory(&c->DisplayIface, sizeof(c->DisplayIface));
        c->DisplayBound = FALSE;
    }
    if (c->DisplayTarget) {
        WdfIoTargetClose(c->DisplayTarget);
        WdfObjectDelete(c->DisplayTarget);
        c->DisplayTarget = NULL;
    }
    RtlZeroMemory(&c->SinkInfo, sizeof(c->SinkInfo));
    HdmiInvalidate(&c->Snapshot);
}

typedef struct _HDMI_TARGET_CTX {
    HDMI_CODEC *Codec;
} HDMI_TARGET_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HDMI_TARGET_CTX, HdmiTargetCtx)

static NTSTATUS HdmiDisplayTargetQueryRemove(_In_ WDFIOTARGET IoTarget)
{
    HDMI_TARGET_CTX *tctx = HdmiTargetCtx(IoTarget);
    HDMI_CODEC *c = tctx ? tctx->Codec : NULL;
    if (c) {
        WdfWaitLockAcquire(c->Lock, NULL);
        if (c->DisplayBound) {
            if (c->DisplayNotifyCookie && c->DisplayIface.UnregisterNotify) {
                c->DisplayIface.UnregisterNotify(c->DisplayIface.Header.Context, c->DisplayNotifyCookie);
                c->DisplayNotifyCookie = NULL;
            }
            if (c->DisplayIface.Header.InterfaceDereference) {
                c->DisplayIface.Header.InterfaceDereference(c->DisplayIface.Header.Context);
            }
            RtlZeroMemory(&c->DisplayIface, sizeof(c->DisplayIface));
            c->DisplayBound = FALSE;
        }
        RtlZeroMemory(&c->SinkInfo, sizeof(c->SinkInfo));
        HdmiInvalidate(&c->Snapshot);
        ACXJACK jack = c->Jack;
        WdfWaitLockRelease(c->Lock);
        if (jack) AcxJackChangeStateNotification(jack);
        NotifyI2sJack();
    }
    WdfIoTargetCloseForQueryRemove(IoTarget);
    return STATUS_SUCCESS;
}

static VOID HdmiDisplayTargetRemoveComplete(_In_ WDFIOTARGET IoTarget)
{
    WdfIoTargetClose(IoTarget);
}

static NTSTATUS AttachDisplayProviderBySymLink(HDMI_CODEC *c, PUNICODE_STRING symLink)
{
    if (!c || !symLink || !symLink->Buffer) return STATUS_INVALID_PARAMETER;

    WdfWaitLockAcquire(c->Lock, NULL);
    if (c->DisplayBound) {
        WdfWaitLockRelease(c->Lock);
        return STATUS_SUCCESS;
    }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, HDMI_TARGET_CTX);
    attr.ParentObject = c->Device;
    WDFIOTARGET target = NULL;
    NTSTATUS status = WdfIoTargetCreate(c->Device, &attr, &target);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(c->Lock);
        return status;
    }
    HdmiTargetCtx(target)->Codec = c;

    WDF_IO_TARGET_OPEN_PARAMS openParams;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, symLink, FILE_READ_ATTRIBUTES);
    openParams.EvtIoTargetQueryRemove = HdmiDisplayTargetQueryRemove;
    openParams.EvtIoTargetRemoveComplete = HdmiDisplayTargetRemoveComplete;
    status = WdfIoTargetOpen(target, &openParams);
    if (!NT_SUCCESS(status)) {
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, symLink, FILE_READ_DATA);
        openParams.EvtIoTargetQueryRemove = HdmiDisplayTargetQueryRemove;
        openParams.EvtIoTargetRemoveComplete = HdmiDisplayTargetRemoveComplete;
        status = WdfIoTargetOpen(target, &openParams);
    }
    if (!NT_SUCCESS(status)) {
        TraceLoggingWrite(SunxiTrace, "HdmiAudioBind",
            TraceLoggingString("OpenTarget", "Step"),
            TraceLoggingNTStatus(status, "Status"));
        WdfObjectDelete(target);
        WdfWaitLockRelease(c->Lock);
        return status;
    }

    SUNXI_HDMI_AUDIO_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    BOOLEAN usedCallback = FALSE;
    status = WdfIoTargetQueryForInterface(
        target,
        &GUID_SUNXI_HDMI_AUDIO_INTERFACE,
        (PINTERFACE)&iface,
        sizeof(iface),
        SUNXI_HDMI_AUDIO_INTERFACE_VERSION,
        NULL);
    if (!NT_SUCCESS(status)) {
        /* Fallback via kernel callback object when dxgkrnl does not forward custom FDO GUIDs. */
        UNICODE_STRING cbName;
        RtlInitUnicodeString(&cbName, SUNXI_HDMI_AUDIO_CALLBACK_NAME);
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &cbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        PCALLBACK_OBJECT cbObj = NULL;
        NTSTATUS cst = ExCreateCallback(&cbObj, &oa, TRUE, TRUE);
        if (NT_SUCCESS(cst) && cbObj) {
            SUNXI_HDMI_AUDIO_QUERY_REQ req;
            RtlZeroMemory(&req, sizeof(req));
            req.Magic = SUNXI_HDMI_AUDIO_QUERY_MAGIC;
            req.Size = sizeof(iface);
            req.Version = SUNXI_HDMI_AUDIO_INTERFACE_VERSION;
            req.InterfaceType = &GUID_SUNXI_HDMI_AUDIO_INTERFACE;
            req.OutInterface = &iface;
            req.Status = STATUS_NOT_FOUND;
            ExNotifyCallback(cbObj, &req, NULL);
            ObDereferenceObject(cbObj);
            status = req.Status;
            usedCallback = NT_SUCCESS(status);
        } else {
            TraceLoggingWrite(SunxiTrace, "HdmiAudioBind",
                TraceLoggingString("ExCreateCallback", "Step"),
                TraceLoggingNTStatus(cst, "Status"));
        }
    }
    if (!NT_SUCCESS(status) || !iface.QuerySink || !iface.ConfigureAudio || !iface.SetAudioMute) {
        TraceLoggingWrite(SunxiTrace, "HdmiAudioBind",
            TraceLoggingString("QueryInterface", "Step"),
            TraceLoggingNTStatus(status, "Status"));
        if (NT_SUCCESS(status) && iface.Header.InterfaceDereference) {
            iface.Header.InterfaceDereference(iface.Header.Context);
        }
        WdfIoTargetClose(target);
        WdfObjectDelete(target);
        WdfWaitLockRelease(c->Lock);
        return NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    }

    if (usedCallback) {
        /* Do not hold an open FILE_OBJECT on dxgkrnl FDO across StopDevice/restart. */
        WdfIoTargetClose(target);
        WdfObjectDelete(target);
        target = NULL;
    }

    c->DisplayTarget = target;
    c->DisplayIface = iface;
    c->DisplayBound = TRUE;

    RtlZeroMemory(&c->SinkInfo, sizeof(c->SinkInfo));
    c->SinkInfo.Size = sizeof(c->SinkInfo);
    c->SinkInfo.Version = SUNXI_HDMI_AUDIO_INTERFACE_VERSION;
    NTSTATUS qst = c->DisplayIface.QuerySink(c->DisplayIface.Header.Context, &c->SinkInfo);
    UpdateSnapshotLocked(c);
    TraceLoggingWrite(SunxiTrace, "HdmiAudioBind",
        TraceLoggingString("Bound", "Step"),
        TraceLoggingNTStatus(qst, "Status"),
        TraceLoggingBoolean(c->SinkInfo.Connected, "Connected"),
        TraceLoggingBoolean(c->SinkInfo.IsHdmi, "IsHdmi"),
        TraceLoggingBoolean(c->SinkInfo.AudioSupported, "AudioSupported"),
        TraceLoggingUInt32(c->SinkInfo.PixelClockHz, "PixelClockHz"),
        TraceLoggingUInt32(c->SinkInfo.EldLength, "EldLength"),
        TraceLoggingBoolean(c->Snapshot.connected ? TRUE : FALSE, "SnapConnected"));

    if (c->DisplayIface.RegisterNotify) {
        (void)c->DisplayIface.RegisterNotify(
            c->DisplayIface.Header.Context,
            HdmiDisplaySinkNotify,
            c,
            &c->DisplayNotifyCookie);
    }
    ACXJACK jack = c->Jack;
    WdfWaitLockRelease(c->Lock);

    if (jack) {
        AcxJackChangeStateNotification(jack);
    }
    NotifyI2sJack();
    return STATUS_SUCCESS;
}

static NTSTATUS HdmiDisplayInterfaceCallback(
    _In_ PVOID NotificationStructure,
    _Inout_opt_ PVOID Context)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION note =
        (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)NotificationStructure;
    HDMI_CODEC *c = (HDMI_CODEC *)Context;
    if (!note || !c) return STATUS_SUCCESS;

    if (IsEqualGUID(&note->Event, &GUID_DEVICE_INTERFACE_ARRIVAL)) {
        (void)AttachDisplayProviderBySymLink(c, note->SymbolicLinkName);
    } else if (IsEqualGUID(&note->Event, &GUID_DEVICE_INTERFACE_REMOVAL)) {
        WdfWaitLockAcquire(c->Lock, NULL);
        DetachDisplayProviderLocked(c);
        ACXJACK jack = c->Jack;
        WdfWaitLockRelease(c->Lock);
        if (jack) {
            AcxJackChangeStateNotification(jack);
        }
        NotifyI2sJack();
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS HdmiJackRetrievePresence(ACXJACK jack, PBOOLEAN isConnected)
{
    if (!isConnected) return STATUS_INVALID_PARAMETER;
    HDMI_JACK_CTX *jctx = HdmiJackCtx(jack);
    HDMI_CODEC *c = jctx ? jctx->Codec : NULL;
    if (!c) {
        *isConnected = FALSE;
        return STATUS_SUCCESS;
    }
    WdfWaitLockAcquire(c->Lock, NULL);
    *isConnected = c->Snapshot.connected ? TRUE : FALSE;
    WdfWaitLockRelease(c->Lock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS HdmiStreamPrepareHardware(ACXSTREAM stream)
{
    HDMI_STREAM_CTX *sctx = HdmiStreamCtx(stream);
    if (!sctx || !sctx->Codec) return STATUS_INVALID_DEVICE_STATE;
    HDMI_CODEC *c = sctx->Codec;

    WdfWaitLockAcquire(c->Lock, NULL);
    if (!c->DisplayBound || !c->DisplayIface.ConfigureAudio) {
        WdfWaitLockRelease(c->Lock);
        return STATUS_DEVICE_NOT_READY;
    }
    NTSTATUS st = c->DisplayIface.ConfigureAudio(c->DisplayIface.Header.Context, &sctx->Config);
    if (NT_SUCCESS(st)) {
        sctx->Configured = TRUE;
    }
    WdfWaitLockRelease(c->Lock);
    return st;
}

_Use_decl_annotations_
static NTSTATUS HdmiStreamRun(ACXSTREAM stream)
{
    HDMI_STREAM_CTX *sctx = HdmiStreamCtx(stream);
    if (!sctx || !sctx->Codec) return STATUS_INVALID_DEVICE_STATE;
    HDMI_CODEC *c = sctx->Codec;

    WdfWaitLockAcquire(c->Lock, NULL);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (c->DisplayBound && c->DisplayIface.SetAudioMute) {
        st = c->DisplayIface.SetAudioMute(c->DisplayIface.Header.Context, c->UserMuted);
    }
    WdfWaitLockRelease(c->Lock);
    return st;
}

_Use_decl_annotations_
static NTSTATUS HdmiStreamPause(ACXSTREAM stream)
{
    HDMI_STREAM_CTX *sctx = HdmiStreamCtx(stream);
    if (!sctx || !sctx->Codec) return STATUS_SUCCESS;
    HDMI_CODEC *c = sctx->Codec;

    WdfWaitLockAcquire(c->Lock, NULL);
    if (c->DisplayBound && c->DisplayIface.SetAudioMute) {
        (void)c->DisplayIface.SetAudioMute(c->DisplayIface.Header.Context, TRUE);
    }
    WdfWaitLockRelease(c->Lock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS HdmiStreamReleaseHardware(ACXSTREAM stream)
{
    return HdmiStreamPause(stream);
}

_Use_decl_annotations_
static NTSTATUS HdmiCreateStream(
    WDFDEVICE device,
    ACXCIRCUIT circuit,
    ACXPIN pin,
    PACXSTREAM_INIT streamInit,
    ACXDATAFORMAT format,
    const GUID *mode,
    ACXOBJECTBAG arguments)
{
    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(mode);
    UNREFERENCED_PARAMETER(arguments);
    if (!format) return STATUS_INVALID_PARAMETER;

    HDMI_CODEC *c = Codec(device);
    WdfWaitLockAcquire(c->Lock, NULL);
    const BOOLEAN ready = HdmiEligible(&c->Snapshot, c->Snapshot.generation) ? TRUE : FALSE;
    WdfWaitLockRelease(c->Lock);
    if (!ready) {
        return STATUS_DEVICE_NOT_READY;
    }

    ACX_STREAM_CALLBACKS cb;
    ACX_STREAM_CALLBACKS_INIT(&cb);
    cb.EvtAcxStreamPrepareHardware = HdmiStreamPrepareHardware;
    cb.EvtAcxStreamReleaseHardware = HdmiStreamReleaseHardware;
    cb.EvtAcxStreamRun = HdmiStreamRun;
    cb.EvtAcxStreamPause = HdmiStreamPause;
    NTSTATUS status = AcxStreamInitAssignAcxStreamCallbacks(streamInit, &cb);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, HDMI_STREAM_CTX);
    attr.ParentObject = circuit;

    ACXSTREAM stream = NULL;
    status = AcxStreamCreate(device, circuit, &attr, &streamInit, &stream);
    if (!NT_SUCCESS(status)) return status;

    HDMI_STREAM_CTX *sctx = HdmiStreamCtx(stream);
    RtlZeroMemory(sctx, sizeof(*sctx));
    sctx->Codec = c;
    sctx->Config.SampleRateHz = AcxDataFormatGetSampleRate(format);
    sctx->Config.Channels = AcxDataFormatGetChannelsCount(format);
    sctx->Config.SampleBits = AcxDataFormatGetValidBitsPerSample(format);
    sctx->Config.SlotBits = AcxDataFormatGetBitsPerSample(format);
    sctx->Config.NonPcm = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS CreateHdmiCodecCircuit(WDFDEVICE device, HDMI_CODEC *c)
{
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(device);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;

    DECLARE_CONST_UNICODE_STRING(name, L"SunxiHdmiAudioCodec");
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    AcxCircuitInitSetComponentId(init, &HdmiCodecComponent);
    NTSTATUS status = AcxCircuitInitAssignName(init, &name);
    if (NT_SUCCESS(status)) {
        status = AcxCircuitInitAssignAcxCreateStreamCallback(init, HdmiCreateStream);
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
    pinCfg.Category = &KSCATEGORY_AUDIO;
    pinCfg.Id = HDMI_PIN_BRIDGE_SINK;
    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttr);
    pinAttr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &pinAttr, &pinCfg, &pins[0]);

    if (NT_SUCCESS(status)) {
        ACX_PIN_CONFIG_INIT(&pinCfg);
        pinCfg.Type = AcxPinTypeSource;
        pinCfg.Communication = AcxPinCommunicationNone;
        pinCfg.Category = &KSNODETYPE_HDMI_INTERFACE;
        pinCfg.Id = HDMI_PIN_SPEAKER_OUT;
        WDF_OBJECT_ATTRIBUTES_INIT(&pinAttr);
        pinAttr.ParentObject = circuit;
        status = AcxPinCreate(circuit, &pinAttr, &pinCfg, &pins[1]);
    }

    ACXJACK jack = NULL;
    if (NT_SUCCESS(status)) {
        ACX_JACK_CALLBACKS jcb;
        ACX_JACK_CALLBACKS_INIT(&jcb);
        jcb.EvtAcxJackRetrievePresenceState = HdmiJackRetrievePresence;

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
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&jattr, HDMI_JACK_CTX);
        jattr.ParentObject = pins[1];
        status = AcxJackCreate(pins[1], &jattr, &jcfg, &jack);
        if (NT_SUCCESS(status)) {
            HdmiJackCtx(jack)->Codec = c;
            status = AcxPinAddJacks(pins[1], &jack, 1);
        }
    }

    ACXMUTE muteElem = NULL;
    if (NT_SUCCESS(status)) {
        ACX_MUTE_CALLBACKS mcb;
        ACX_MUTE_CALLBACKS_INIT(&mcb);
        mcb.EvtAcxMuteAssignState = HdmiMuteAssignState;
        mcb.EvtAcxMuteRetrieveState = HdmiMuteRetrieveState;

        ACX_MUTE_CONFIG mcfg;
        ACX_MUTE_CONFIG_INIT(&mcfg);
        mcfg.ChannelsCount = 2;
        mcfg.Callbacks = &mcb;
        mcfg.Name = &KSAUDFNAME_WAVE_MUTE;

        WDF_OBJECT_ATTRIBUTES mattr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&mattr, HDMI_MUTE_CTX);
        mattr.ParentObject = circuit;
        status = AcxMuteCreate(circuit, &mattr, &mcfg, &muteElem);
        if (NT_SUCCESS(status)) {
            HdmiMuteCtx(muteElem)->Codec = c;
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

    c->Circuit = circuit;
    c->Jack = jack;
    c->Mute = muteElem;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadPath(SUNXI_DSD dsd, PCSTR name, BOOLEAN optional, PCHAR destination, SIZE_T capacity)
{
    SUNXI_ARG item = NULL;
    PCSTR path = NULL;
    NTSTATUS status = SunxiProperty(dsd, name, &item);
    if (optional && status == STATUS_NOT_FOUND) { destination[0] = 0; return STATUS_SUCCESS; }
    if (!NT_SUCCESS(status)) return status;
    status = SunxiString(item, &path);
    if (!NT_SUCCESS(status)) return status;
    if (*path != '\\') return STATUS_ACPI_INVALID_DATA;
    ULONG count = 0;
    for (PCSTR p = path + 1; ; ++p) {
        CHAR ch = *p;
        if (!ch || ch == '.') {
            if (!count) return STATUS_ACPI_INVALID_DATA;
            if (!ch) break;
            count = 0;
        } else {
            if (!(ch == '_' || (ch >= 'A' && ch <= 'Z') || (count && ch >= '0' && ch <= '9')) ||
                ++count > 4) return STATUS_ACPI_INVALID_DATA;
        }
    }
    return RtlStringCchCopyA(destination, capacity, path);
}

static NTSTATUS Prepare(_In_ WDFDEVICE dev, _In_ WDFCMRESLIST raw, _In_ WDFCMRESLIST translated)
{
    if ((raw && WdfCmResourceListGetCount(raw)) || (translated && WdfCmResourceListGetCount(translated)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    static const SUNXI_VARIANT variants[] = {{"allwinner,sunxi-snd-codec-hdmi", NULL}};
    const SUNXI_VARIANT *match = NULL;
    SUNXI_DSD dsd = NULL;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(dev), &dsd);
    if (!NT_SUCCESS(status)) return status;

    HDMI_CODEC *c = Codec(dev);
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd, variants, RTL_NUMBER_OF(variants), &match);
    if (NT_SUCCESS(status)) status = ReadPath(dsd, "sunxi,i2s-controller", FALSE, c->I2sPath, sizeof(c->I2sPath));
    if (NT_SUCCESS(status)) status = ReadPath(dsd, "sunxi,hdmi-controller", TRUE, c->DisplayPath, sizeof(c->DisplayPath));
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) return status;

    c->Prepared = TRUE;
    status = CreateHdmiCodecCircuit(dev, c);
    if (NT_SUCCESS(status)) {
        status = AcxDeviceAddCircuit(dev, c->Circuit);
        if (NT_SUCCESS(status)) {
            c->CircuitPublished = TRUE;
        }
    }

    if (NT_SUCCESS(status)) {
        EnsureBridgeLock();
        KIRQL irql;
        KeAcquireSpinLock(&g_HdmiBridgeSpin, &irql);
        g_ActiveHdmiCodec = c;
        KeReleaseSpinLock(&g_HdmiBridgeSpin, irql);

        (void)IoRegisterPlugPlayNotification(
            EventCategoryDeviceInterfaceChange,
            PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
            (PVOID)&GUID_SUNXI_HDMI_AUDIO_INTERFACE,
            WdfDriverWdmGetDriverObject(WdfGetDriver()),
            HdmiDisplayInterfaceCallback,
            c,
            &c->PnpNotifyEntry);
    }
    return status;
}

static NTSTATUS Enter(_In_ WDFDEVICE dev, _In_ WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    return Codec(dev)->Prepared ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static NTSTATUS Exit(_In_ WDFDEVICE dev, _In_ WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    HDMI_CODEC *c = Codec(dev);
    WdfWaitLockAcquire(c->Lock, NULL);
    if (c->DisplayBound && c->DisplayIface.SetAudioMute) {
        (void)c->DisplayIface.SetAudioMute(c->DisplayIface.Header.Context, TRUE);
    }
    WdfWaitLockRelease(c->Lock);
    return STATUS_SUCCESS;
}

static NTSTATUS Release(_In_ WDFDEVICE dev, _In_ WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    HDMI_CODEC *c = Codec(dev);
    EnsureBridgeLock();
    {
        KIRQL irql;
        KeAcquireSpinLock(&g_HdmiBridgeSpin, &irql);
        if (g_ActiveHdmiCodec == c) {
            g_ActiveHdmiCodec = NULL;
        }
        KeReleaseSpinLock(&g_HdmiBridgeSpin, irql);
    }
    if (c->PnpNotifyEntry) {
        IoUnregisterPlugPlayNotificationEx(c->PnpNotifyEntry);
        c->PnpNotifyEntry = NULL;
    }
    WdfWaitLockAcquire(c->Lock, NULL);
    DetachDisplayProviderLocked(c);
    WdfWaitLockRelease(c->Lock);
    NotifyI2sJack();

    if (c->Circuit) {
        if (c->CircuitPublished) {
            (void)AcxDeviceRemoveCircuit(dev, c->Circuit);
            c->CircuitPublished = FALSE;
        }
        WdfObjectDelete(c->Circuit);
        c->Circuit = NULL;
        c->Jack = NULL;
    }
    c->Prepared = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiAudioHdmiAdd(_In_ WDFDRIVER driver, _Inout_ PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    ACX_DEVICEINIT_CONFIG initConfig;
    ACX_DEVICEINIT_CONFIG_INIT(&initConfig);
    NTSTATUS status = AcxDeviceInitInitialize(init, &initConfig);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = Prepare;
    callbacks.EvtDeviceReleaseHardware = Release;
    callbacks.EvtDeviceD0Entry = Enter;
    callbacks.EvtDeviceD0Exit = Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, HDMI_CODEC);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;

    HDMI_CODEC *c = Codec(device);
    RtlZeroMemory(c, sizeof(*c));
    c->Device = device;
    WDF_OBJECT_ATTRIBUTES lockAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttr);
    lockAttr.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttr, &c->Lock);
    if (!NT_SUCCESS(status)) return status;

    ACX_DEVICE_CONFIG config;
    ACX_DEVICE_CONFIG_INIT(&config);
    return AcxDeviceInitialize(device, &config);
}

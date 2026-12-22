#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "../../sunxi_audio/sunxi_hdmi_audio_interface.h"

struct Adapter;

struct SUNXI_HDMI_AUDIO_PROVIDER {
    Adapter *Owner;
    KMUTEX Lock;
    BOOLEAN Initialized;
    BOOLEAN InterfacePublished;
    UNICODE_STRING SymLink;
    PFN_SUNXI_HDMI_AUDIO_NOTIFY NotifyCb;
    PVOID NotifyCtx;
    volatile LONG RefCount;
};

VOID SunxiHdmiAudioProviderInit(SUNXI_HDMI_AUDIO_PROVIDER *prov, Adapter *owner);
VOID SunxiHdmiAudioProviderPublish(SUNXI_HDMI_AUDIO_PROVIDER *prov, PDEVICE_OBJECT pdo);
VOID SunxiHdmiAudioProviderUnpublish(SUNXI_HDMI_AUDIO_PROVIDER *prov);
VOID SunxiHdmiAudioProviderNotifySinkChange(SUNXI_HDMI_AUDIO_PROVIDER *prov);
NTSTATUS SunxiHdmiAudioProviderQueryInterface(
    SUNXI_HDMI_AUDIO_PROVIDER *prov,
    const GUID *ifaceType,
    USHORT size,
    USHORT version,
    PINTERFACE outIface);

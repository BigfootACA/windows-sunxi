#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>

struct Adapter;
struct SUNXI_HDMI_AUDIO_PROVIDER_OBJ;

struct SUNXI_HDMI_AUDIO_PROVIDER {
    SUNXI_HDMI_AUDIO_PROVIDER_OBJ *Obj;
};

VOID SunxiHdmiAudioProviderInit(SUNXI_HDMI_AUDIO_PROVIDER *prov, Adapter *owner);
VOID SunxiHdmiAudioProviderPublish(SUNXI_HDMI_AUDIO_PROVIDER *prov, PDEVICE_OBJECT pdo);
VOID SunxiHdmiAudioProviderDetach(SUNXI_HDMI_AUDIO_PROVIDER *prov);
VOID SunxiHdmiAudioProviderUnpublish(SUNXI_HDMI_AUDIO_PROVIDER *prov);
VOID SunxiHdmiAudioProviderDestroy(SUNXI_HDMI_AUDIO_PROVIDER *prov);
VOID SunxiHdmiAudioProviderSyncFromAdapter(SUNXI_HDMI_AUDIO_PROVIDER *prov);
VOID SunxiHdmiAudioProviderUpdateFromHotplug(
    SUNXI_HDMI_AUDIO_PROVIDER *prov,
    UINT64 generation,
    BOOLEAN connected,
    BOOLEAN isHdmi,
    UINT32 pixelClockHz,
    const UCHAR *edid,
    SIZE_T edidLen);
VOID SunxiHdmiAudioProviderNotifySinkChange(SUNXI_HDMI_AUDIO_PROVIDER *prov);
NTSTATUS SunxiHdmiAudioProviderQueryInterface(
    SUNXI_HDMI_AUDIO_PROVIDER *prov,
    const GUID *ifaceType,
    USHORT size,
    USHORT version,
    PINTERFACE outIface);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#include <initguid.h>
#else
#include <stdint.h>
#include <stdbool.h>
#endif

/*
 * Kernel-mode interface exported by sunxi_gpu (display owner of DW-HDMI TX MMIO)
 * and consumed by sunxi_hdmi_audio (RADXA710) for HPD, ELD, ACR N/CTS, Audio
 * InfoFrame, and mute coordination.
 */

/* {7B82C3E1-9F42-4D5A-A6B8-1C3E9F407110} */
#ifdef _KERNEL_MODE
DEFINE_GUID(GUID_SUNXI_HDMI_AUDIO_INTERFACE,
    0x7b82c3e1, 0x9f42, 0x4d5a, 0xa6, 0xb8, 0x1c, 0x3e, 0x9f, 0x40, 0x71, 0x10);
#endif

#define SUNXI_HDMI_AUDIO_INTERFACE_VERSION 1u
#define SUNXI_HDMI_AUDIO_VERSION_DETACHED  0u
#define SUNXI_HDMI_AUDIO_MAX_ELD_BYTES     128u

typedef struct _SUNXI_HDMI_AUDIO_SINK_INFO {
    UINT32 Size;
    UINT32 Version;
    UINT64 Generation;
    BOOLEAN Connected;
    BOOLEAN IsHdmi;
    BOOLEAN AudioSupported;
    UCHAR Reserved0;
    UINT32 PixelClockHz;
    UINT32 EldLength;
    UCHAR Eld[SUNXI_HDMI_AUDIO_MAX_ELD_BYTES];
} SUNXI_HDMI_AUDIO_SINK_INFO;

typedef struct _SUNXI_HDMI_AUDIO_CONFIG {
    UINT32 SampleRateHz;
    UINT32 Channels;
    UINT32 SampleBits;   /* 16 or 24 */
    UINT32 SlotBits;     /* 16 or 32 */
    BOOLEAN NonPcm;      /* FALSE for LPCM */
} SUNXI_HDMI_AUDIO_CONFIG;

#ifdef _KERNEL_MODE
typedef VOID (*PFN_SUNXI_HDMI_AUDIO_NOTIFY)(
    _In_ PVOID Context,
    _In_ const SUNXI_HDMI_AUDIO_SINK_INFO *SinkInfo
);

typedef NTSTATUS (*PFN_SUNXI_HDMI_AUDIO_QUERY_SINK)(
    _In_ PVOID Context,
    _Out_ SUNXI_HDMI_AUDIO_SINK_INFO *SinkInfo
);

typedef NTSTATUS (*PFN_SUNXI_HDMI_AUDIO_CONFIGURE)(
    _In_ PVOID Context,
    _In_ const SUNXI_HDMI_AUDIO_CONFIG *Config
);

typedef NTSTATUS (*PFN_SUNXI_HDMI_AUDIO_SET_MUTE)(
    _In_ PVOID Context,
    _In_ BOOLEAN Mute
);

typedef NTSTATUS (*PFN_SUNXI_HDMI_AUDIO_REGISTER_NOTIFY)(
    _In_ PVOID Context,
    _In_ PFN_SUNXI_HDMI_AUDIO_NOTIFY Callback,
    _In_opt_ PVOID CallbackContext,
    _Out_ PVOID *Cookie
);

typedef VOID (*PFN_SUNXI_HDMI_AUDIO_UNREGISTER_NOTIFY)(
    _In_ PVOID Context,
    _In_ PVOID Cookie
);

typedef struct _SUNXI_HDMI_AUDIO_INTERFACE {
    INTERFACE Header;
    PFN_SUNXI_HDMI_AUDIO_QUERY_SINK QuerySink;
    PFN_SUNXI_HDMI_AUDIO_CONFIGURE ConfigureAudio;
    PFN_SUNXI_HDMI_AUDIO_SET_MUTE SetAudioMute;
    PFN_SUNXI_HDMI_AUDIO_REGISTER_NOTIFY RegisterNotify;
    PFN_SUNXI_HDMI_AUDIO_UNREGISTER_NOTIFY UnregisterNotify;
} SUNXI_HDMI_AUDIO_INTERFACE;

/*
 * Kernel callback object name used as a fallback interface query path when
 * dxgkrnl does not forward custom IRP_MN_QUERY_INTERFACE GUIDs on the display
 * adapter FDO to DxgkDdiQueryInterface.
 */
#define SUNXI_HDMI_AUDIO_CALLBACK_NAME L"\\Callback\\SunxiHdmiAudio"
#define SUNXI_HDMI_AUDIO_QUERY_MAGIC   0x41485853u /* 'SXHA' */

typedef struct _SUNXI_HDMI_AUDIO_QUERY_REQ {
    UINT32 Magic;
    USHORT Size;
    USHORT Version;
    const GUID *InterfaceType;
    SUNXI_HDMI_AUDIO_INTERFACE *OutInterface;
    NTSTATUS Status;
} SUNXI_HDMI_AUDIO_QUERY_REQ;
#endif

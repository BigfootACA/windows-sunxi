/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>
#include "sunxi_hdmi_audio_interface.h"

/*
 * In-driver bridge between RADXA710 (HDMI Audio Codec, owner of the
 * GUID_SUNXI_HDMI_AUDIO_INTERFACE binding to sunxi_gpu) and RADXA700
 * (HDMI-hub I2S render circuit, owner of the WaveRT DMA host pin).
 */
VOID SunxiHdmiBridgeRegisterJack(_In_ ACXJACK Jack);
VOID SunxiHdmiBridgeUnregisterJack(_In_ ACXJACK Jack);
BOOLEAN SunxiHdmiBridgeIsConnected(VOID);
NTSTATUS SunxiHdmiBridgeConfigure(_In_ const SUNXI_HDMI_AUDIO_CONFIG *Config);
NTSTATUS SunxiHdmiBridgeSetMute(_In_ BOOLEAN Mute);

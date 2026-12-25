/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true TRUE
#endif
#ifndef false
#define false FALSE
#endif
#endif
#else
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Synopsys DesignWare HDMI TX byte-addressed audio registers */
#define DW_HDMI_FC_AUDICONF0      0x1025u
#define DW_HDMI_FC_AUDICONF1      0x1026u
#define DW_HDMI_FC_AUDICONF2      0x1027u
#define DW_HDMI_FC_AUDICONF3      0x1028u
#define DW_HDMI_FC_AUDSCONF       0x1063u
#define DW_HDMI_FC_AUDSSTAT       0x1064u
#define DW_HDMI_FC_AUDSV          0x1065u
#define DW_HDMI_FC_AUDSU          0x1066u
#define DW_HDMI_FC_AUDSCHNLS0     0x1067u
#define DW_HDMI_FC_AUDSCHNLS1     0x1068u
#define DW_HDMI_FC_AUDSCHNLS2     0x1069u
#define DW_HDMI_FC_AUDSCHNLS3     0x106Au
#define DW_HDMI_FC_AUDSCHNLS4     0x106Bu
#define DW_HDMI_FC_AUDSCHNLS5     0x106Cu
#define DW_HDMI_FC_AUDSCHNLS6     0x106Du
#define DW_HDMI_FC_AUDSCHNLS7     0x106Eu
#define DW_HDMI_FC_AUDSCHNLS8     0x106Fu

#define DW_HDMI_AUD_CONF0         0x3100u
#define DW_HDMI_AUD_CONF1         0x3101u
#define DW_HDMI_AUD_INT           0x3102u
#define DW_HDMI_AUD_CONF2         0x3103u
#define DW_HDMI_AUD_INT1          0x3104u

#define DW_HDMI_AUD_N1            0x3200u
#define DW_HDMI_AUD_N2            0x3201u
#define DW_HDMI_AUD_N3            0x3202u
#define DW_HDMI_AUD_CTS1          0x3203u
#define DW_HDMI_AUD_CTS2          0x3204u
#define DW_HDMI_AUD_CTS3          0x3205u
#define DW_HDMI_AUD_INPUTCLKFS    0x3206u

#define DW_HDMI_MC_CLKDIS         0x4001u
#define DW_HDMI_MC_SWRSTZ         0x4002u

/* Bit definitions */
#define DW_HDMI_MC_CLKDIS_AUDCLK_DISABLE  (1u << 3)
#define DW_HDMI_MC_SWRSTZ_I2SSWRST_REQ    (1u << 3)

#define DW_HDMI_AUD_CONF0_SW_RESET        (1u << 7)
#define DW_HDMI_AUD_CONF0_I2S_SELECT      (1u << 5)
#define DW_HDMI_AUD_CONF0_I2S_EN0         (1u << 0)
#define DW_HDMI_AUD_CONF0_I2S_EN1         (1u << 1)
#define DW_HDMI_AUD_CONF0_I2S_EN2         (1u << 2)
#define DW_HDMI_AUD_CONF0_I2S_EN3         (1u << 3)

#define DW_HDMI_AUD_CONF1_MODE_I2S        (0u << 5)
#define DW_HDMI_AUD_CONF2_HBR             (1u << 0)
#define DW_HDMI_AUD_CONF2_NLPCM           (1u << 1)
#define DW_HDMI_AUD_CONF2_INSERT_PCUV     (1u << 2)

#define DW_HDMI_AUD_CTS3_N_SHIFT_1        (0u << 5)
#define DW_HDMI_AUD_CTS3_MANUAL           (1u << 4)
#define DW_HDMI_AUD_INPUTCLKFS_128FS      0x00u
#define DW_HDMI_AUD_INPUTCLKFS_64FS       0x04u

#define DW_HDMI_FC_AUDSCONF_LAYOUT_1      (1u << 0)

typedef struct {
    void *Context;
    uint8_t (*ReadByte)(void *ctx, uint32_t reg);
    void (*WriteByte)(void *ctx, uint32_t reg, uint8_t val);
} DW_HDMI_AUDIO_IO;

typedef struct {
    uint32_t PixelClockHz;
    uint32_t SampleRateHz;
    uint32_t Channels;
    uint32_t SampleBits;
    bool NonPcm;
} DW_HDMI_AUDIO_PARAMS;

typedef struct {
    uint32_t N;
    uint32_t Cts;
} DW_HDMI_ACR;

/* Compute exact HDMI 1.4b/2.0 ACR (N, CTS) pair for given TMDS pixel clock and audio rate. */
bool DwHdmiComputeAcr(uint32_t pixelClockHz, uint32_t sampleRateHz, DW_HDMI_ACR *outAcr);

/* Encode IEC-60958 consumer channel status sample-rate code (4-bit) & word length code (4-bit). */
uint8_t DwHdmiIecSampleRateCode(uint32_t sampleRateHz);
uint8_t DwHdmiIecWordLenCode(uint32_t sampleBits);

/* Program DW-HDMI audio (ACR, I2S input, Audio InfoFrame, channel status, clocks & reset). */
bool DwHdmiAudioConfigure(const DW_HDMI_AUDIO_IO *io, const DW_HDMI_AUDIO_PARAMS *params);

/* Mute or unmute DW-HDMI audio packets cleanly. */
bool DwHdmiAudioSetMute(const DW_HDMI_AUDIO_IO *io, bool mute);

/* Build a CEA-861D ELD block (<= outCap bytes) from raw EDID bytes (128 or 256 bytes). */
uint32_t DwHdmiBuildEldFromEdid(
    const uint8_t *edid,
    uint32_t edidBytes,
    uint8_t *outEld,
    uint32_t outCap);

#ifdef __cplusplus
}
#endif

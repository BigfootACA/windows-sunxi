/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "dw_hdmi_audio.h"

typedef struct {
    uint8_t regs[0x4100];
    uint32_t writes;
} MOCK_HDMI;

static uint8_t MockRead(void *ctx, uint32_t reg)
{
    MOCK_HDMI *m = (MOCK_HDMI *)ctx;
    assert(reg < sizeof(m->regs));
    return m->regs[reg];
}

static void MockWrite(void *ctx, uint32_t reg, uint8_t val)
{
    MOCK_HDMI *m = (MOCK_HDMI *)ctx;
    assert(reg < sizeof(m->regs));
    m->regs[reg] = val;
    m->writes++;
}

int main(void)
{
    /* 1. Verify standard HDMI 1.4b ACR N/CTS pairs */
    DW_HDMI_ACR acr = {0, 0};
    assert(DwHdmiComputeAcr(148500000u, 48000u, &acr));
    assert(acr.N == 6144u && acr.Cts == 148500u);

    assert(DwHdmiComputeAcr(74250000u, 48000u, &acr));
    assert(acr.N == 6144u && acr.Cts == 74250u);

    assert(DwHdmiComputeAcr(148500000u, 44100u, &acr));
    assert(acr.N == 6272u && acr.Cts == 165000u);

    assert(DwHdmiComputeAcr(297000000u, 48000u, &acr));
    assert(acr.N == 5120u && acr.Cts == 247500u);

    /* 96 kHz and 192 kHz ACR N/CTS pairs (verified on CM-A7) */
    assert(DwHdmiComputeAcr(148500000u, 96000u, &acr));
    assert(acr.N == 12288u && acr.Cts == 148500u);
    assert(DwHdmiComputeAcr(148500000u, 192000u, &acr));
    assert(acr.N == 24576u && acr.Cts == 148500u);
    assert(DwHdmiIecSampleRateCode(96000u) == 0x0Au);
    assert(DwHdmiIecSampleRateCode(192000u) == 0x0Eu);

    assert(!DwHdmiComputeAcr(0u, 48000u, &acr));
    assert(!DwHdmiComputeAcr(148500000u, 12345u, &acr));

    /* 2. Verify DW-HDMI audio programming & mute */
    MOCK_HDMI m;
    memset(&m, 0, sizeof(m));
    m.regs[DW_HDMI_MC_CLKDIS] = 0xFFu;
    m.regs[DW_HDMI_MC_SWRSTZ] = 0xFFu;
    DW_HDMI_AUDIO_IO io = { &m, MockRead, MockWrite };
    DW_HDMI_AUDIO_PARAMS p = {
        .PixelClockHz = 148500000u,
        .SampleRateHz = 48000u,
        .Channels = 2u,
        .SampleBits = 24u,
        .NonPcm = false
    };
    assert(DwHdmiAudioConfigure(&io, &p));
    assert((m.regs[DW_HDMI_MC_CLKDIS] & DW_HDMI_MC_CLKDIS_AUDCLK_DISABLE) == 0u);
    assert((m.regs[DW_HDMI_MC_SWRSTZ] & DW_HDMI_MC_SWRSTZ_I2SSWRST_REQ) != 0u);
    assert(m.regs[DW_HDMI_AUD_CONF0] == (DW_HDMI_AUD_CONF0_I2S_SELECT | DW_HDMI_AUD_CONF0_I2S_EN0));
    assert(m.regs[DW_HDMI_AUD_CONF1] == 24u);
    assert(m.regs[DW_HDMI_AUD_N1] == (6144u & 0xFFu));
    assert(m.regs[DW_HDMI_AUD_N2] == ((6144u >> 8) & 0xFFu));
    assert(m.regs[DW_HDMI_AUD_INPUTCLKFS] == DW_HDMI_AUD_INPUTCLKFS_64FS);
    assert(m.regs[DW_HDMI_AUD_CONF2] == DW_HDMI_AUD_CONF2_INSERT_PCUV);
    assert(m.regs[DW_HDMI_FC_AUDICONF0] == 1u); /* CC = 2-1 */
    assert(m.regs[DW_HDMI_FC_AUDSCHNLS7] == 0x02u); /* 48 kHz */
    assert((m.regs[DW_HDMI_FC_AUDSCHNLS8] & 0x0Fu) == 0x0Bu); /* 24-bit */

    assert(DwHdmiAudioSetMute(&io, true));
    assert((m.regs[DW_HDMI_AUD_CONF0] & DW_HDMI_AUD_CONF0_SW_RESET) != 0u);
    assert(DwHdmiAudioSetMute(&io, false));
    assert((m.regs[DW_HDMI_AUD_CONF0] & DW_HDMI_AUD_CONF0_SW_RESET) == 0u);

    /* 3. Verify ELD builder from synthetic EDID + CTA-861 Audio Data Block */
    uint8_t edid[256];
    memset(edid, 0, sizeof(edid));
    static const uint8_t hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    memcpy(edid, hdr, 8);
    edid[8] = 0x1Eu; edid[9] = 0x6Du;
    edid[54 + 3] = 0xFCu;
    memcpy(edid + 54 + 5, "A7Z-HDMI\n    ", 13);
    edid[126] = 1;
    edid[128] = 0x02u; edid[129] = 0x03u; edid[130] = 11u;
    edid[132] = (1u << 5) | 3u; /* Audio Data Block, 1 SAD */
    edid[133] = 0x09u; edid[134] = 0x07u; edid[135] = 0x07u;
    edid[136] = (4u << 5) | 3u; /* Speaker Allocation */
    edid[137] = 0x01u;

    uint8_t eld[128];
    uint32_t eldLen = DwHdmiBuildEldFromEdid(edid, sizeof(edid), eld, sizeof(eld));
    assert(eldLen >= 28u && (eldLen & 3u) == 0u);
    assert((eld[0] >> 3) == 2u); /* ELD v2 */
    assert((eld[4] & 0x1Fu) == 8u); /* "A7Z-HDMI" */
    assert((eld[5] >> 4) == 1u); /* 1 SAD */
    assert(memcmp(eld + 20, "A7Z-HDMI", 8) == 0);
    assert(eld[28] == 0x09u && eld[29] == 0x07u && eld[30] == 0x07u);

    printf("test_dw_hdmi_audio PASS (writes=%u, eldLen=%u)\n", m.writes, eldLen);
    return 0;
}

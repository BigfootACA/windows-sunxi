/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dw_hdmi_audio.h"

#ifdef _KERNEL_MODE
#define DW_MEMSET(dst, v, n) RtlFillMemory((dst), (n), (v))
#define DW_MEMCPY(dst, src, n) RtlCopyMemory((dst), (src), (n))
#else
#include <string.h>
#define DW_MEMSET(dst, v, n) memset((dst), (v), (n))
#define DW_MEMCPY(dst, src, n) memcpy((dst), (src), (n))
#endif

/* Standard HDMI 1.4b Table 7-1..7-3 recommended N values */
static uint32_t DwHdmiRecommendedN(uint32_t pixelClockHz, uint32_t sampleRateHz)
{
    const bool is1000_1001 =
        (pixelClockHz == 25175000u || pixelClockHz == 25174825u ||
         pixelClockHz == 74176000u || pixelClockHz == 74175824u ||
         pixelClockHz == 148352000u || pixelClockHz == 148351648u ||
         pixelClockHz == 296703000u || pixelClockHz == 296703297u);

    switch (sampleRateHz) {
    case 32000u:
        if (pixelClockHz == 25175000u || pixelClockHz == 25174825u) return 4576u;
        if (pixelClockHz == 74176000u || pixelClockHz == 74175824u) return 11648u;
        if (pixelClockHz == 148352000u || pixelClockHz == 148351648u) return 11648u;
        if (pixelClockHz == 296703000u || pixelClockHz == 296703297u) return 5824u;
        if (pixelClockHz == 297000000u) return 3072u;
        return 4096u;
    case 44100u:
        if (is1000_1001) {
            if (pixelClockHz >= 140000000u && pixelClockHz < 200000000u) return 8918u;
            if (pixelClockHz >= 290000000u) return 4459u;
            return 17836u;
        }
        if (pixelClockHz == 297000000u) return 4704u;
        return 6272u;
    case 48000u:
        if (is1000_1001) {
            if (pixelClockHz < 30000000u) return 6864u;
            if (pixelClockHz < 100000000u) return 11648u;
            if (pixelClockHz < 200000000u) return 5824u;
            return 5824u;
        }
        if (pixelClockHz == 297000000u) return 5120u;
        return 6144u;
    case 88200u:
        return DwHdmiRecommendedN(pixelClockHz, 44100u) * 2u;
    case 96000u:
        return DwHdmiRecommendedN(pixelClockHz, 48000u) * 2u;
    case 176400u:
        return DwHdmiRecommendedN(pixelClockHz, 44100u) * 4u;
    case 192000u:
        return DwHdmiRecommendedN(pixelClockHz, 48000u) * 4u;
    default:
        return 0u;
    }
}

bool DwHdmiComputeAcr(uint32_t pixelClockHz, uint32_t sampleRateHz, DW_HDMI_ACR *outAcr)
{
    if (!outAcr || pixelClockHz < 20000000u || sampleRateHz == 0u) {
        return false;
    }
    uint32_t n = DwHdmiRecommendedN(pixelClockHz, sampleRateHz);
    if (n == 0u) {
        return false;
    }
    /* HDMI spec: CTS = (f_TMDS * N) / (128 * f_s) */
    const uint64_t denom = 128ULL * (uint64_t)sampleRateHz;
    const uint64_t num = (uint64_t)pixelClockHz * (uint64_t)n;
    const uint64_t cts = (num + (denom / 2ULL)) / denom;
    if (cts == 0ULL || cts > 0xFFFFFULL || n > 0xFFFFFu) {
        return false;
    }
    outAcr->N = n;
    outAcr->Cts = (uint32_t)cts;
    return true;
}

uint8_t DwHdmiIecSampleRateCode(uint32_t sampleRateHz)
{
    switch (sampleRateHz) {
    case 44100u:  return 0x0u;
    case 48000u:  return 0x2u;
    case 32000u:  return 0x3u;
    case 88200u:  return 0x8u;
    case 96000u:  return 0xAu;
    case 176400u: return 0xCu;
    case 192000u: return 0xEu;
    default:      return 0x1u; /* not indicated */
    }
}

uint8_t DwHdmiIecWordLenCode(uint32_t sampleBits)
{
    /* IEC 60958-3 byte 4 bits 3:0 (bit 0 = max 24-bit, bits 3:1 = word length) */
    switch (sampleBits) {
    case 16u: return 0x2u; /* 16-bit (max 20) */
    case 20u: return 0xAu; /* 20-bit (max 20) */
    case 24u: return 0xBu; /* 24-bit (max 24) */
    default:  return 0x0u;
    }
}

static uint8_t SpeakerAllocationForChannels(uint32_t channels)
{
    switch (channels) {
    case 2u:  return 0x00u; /* FL, FR */
    case 4u:  return 0x03u; /* FL, FR, LFE, FC */
    case 6u:  return 0x0Bu; /* 5.1 */
    case 8u:  return 0x13u; /* 7.1 */
    default:  return 0x00u;
    }
}

bool DwHdmiAudioConfigure(const DW_HDMI_AUDIO_IO *io, const DW_HDMI_AUDIO_PARAMS *params)
{
    if (!io || !io->ReadByte || !io->WriteByte || !params) {
        return false;
    }
    if (params->Channels < 2u || params->Channels > 8u || (params->Channels & 1u) != 0u) {
        return false;
    }
    if (params->SampleBits != 16u && params->SampleBits != 24u) {
        return false;
    }

    DW_HDMI_ACR acr = {0, 0};
    if (!DwHdmiComputeAcr(params->PixelClockHz, params->SampleRateHz, &acr)) {
        return false;
    }

    /* 1. Enable DW-HDMI audio clock in MC_CLKDIS */
    uint8_t clkdis = io->ReadByte(io->Context, DW_HDMI_MC_CLKDIS);
    clkdis &= (uint8_t)(~DW_HDMI_MC_CLKDIS_AUDCLK_DISABLE & 0xFFu);
    io->WriteByte(io->Context, DW_HDMI_MC_CLKDIS, clkdis);

    /* 2. Program ACR N and CTS (CTS is measured by the core) */
    io->WriteByte(io->Context, DW_HDMI_AUD_CTS3,
                  (uint8_t)(DW_HDMI_AUD_CTS3_N_SHIFT_1 | ((acr.Cts >> 16) & 0x0Fu)));
    io->WriteByte(io->Context, DW_HDMI_AUD_CTS2, (uint8_t)((acr.Cts >> 8) & 0xFFu));
    io->WriteByte(io->Context, DW_HDMI_AUD_CTS1, (uint8_t)(acr.Cts & 0xFFu));

    /* N1 last: it latches N. The link always carries two 32-bit slots, so BCLK is 64 fs; the
     * core measures CTS from BCLK and needs the right factor. Writing CTS3 restarts that. */
    io->WriteByte(io->Context, DW_HDMI_AUD_INPUTCLKFS, DW_HDMI_AUD_INPUTCLKFS_64FS);
    io->WriteByte(io->Context, DW_HDMI_AUD_N3, (uint8_t)((acr.N >> 16) & 0x0Fu));
    io->WriteByte(io->Context, DW_HDMI_AUD_N2, (uint8_t)((acr.N >> 8) & 0xFFu));
    io->WriteByte(io->Context, DW_HDMI_AUD_N1, (uint8_t)(acr.N & 0xFFu));
    io->WriteByte(io->Context, DW_HDMI_AUD_CTS3,
                  (uint8_t)(DW_HDMI_AUD_CTS3_N_SHIFT_1 | ((acr.Cts >> 16) & 0x0Fu)));

    /* 3. Mask audio FIFO interrupts */
    io->WriteByte(io->Context, DW_HDMI_AUD_INT, 0x0Cu);
    io->WriteByte(io->Context, DW_HDMI_AUD_INT1, 0x00u);

    /* 4. Configure I2S input width, mode, and active data lanes */
    uint8_t laneMask = DW_HDMI_AUD_CONF0_I2S_EN0;
    if (params->Channels > 2u) laneMask |= DW_HDMI_AUD_CONF0_I2S_EN1;
    if (params->Channels > 4u) laneMask |= DW_HDMI_AUD_CONF0_I2S_EN2;
    if (params->Channels > 6u) laneMask |= DW_HDMI_AUD_CONF0_I2S_EN3;

    io->WriteByte(io->Context, DW_HDMI_AUD_CONF1,
                  (uint8_t)(DW_HDMI_AUD_CONF1_MODE_I2S | (params->SampleBits & 0x1Fu)));
    io->WriteByte(io->Context, DW_HDMI_AUD_CONF2,
                  params->NonPcm ? (uint8_t)DW_HDMI_AUD_CONF2_NLPCM
                                 : (uint8_t)DW_HDMI_AUD_CONF2_INSERT_PCUV);

    /* Assert FIFO reset + select I2S + enable active lanes */
    io->WriteByte(io->Context, DW_HDMI_AUD_CONF0,
                  (uint8_t)(DW_HDMI_AUD_CONF0_SW_RESET | DW_HDMI_AUD_CONF0_I2S_SELECT | laneMask));

    /* 5. Configure Frame Composer Audio InfoFrame (CEA-861) */
    /* FC_AUDICONF0: [7:4]=CT (0=stream header), [2:0]=CC (channels-1) */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDICONF0, (uint8_t)((params->Channels - 1u) & 0x07u));
    /* FC_AUDICONF1: [4:2]=SF (0=stream header), [1:0]=SS (0=stream header) */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDICONF1, 0x00u);
    /* FC_AUDICONF2: CA (Channel/Speaker Allocation) */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDICONF2, SpeakerAllocationForChannels(params->Channels));
    /* FC_AUDICONF3: DM_INH=0, LSV=0 */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDICONF3, 0x00u);

    /* 6. Configure Frame Composer Audio Sample Packetizer & IEC-60958 channel status */
    uint8_t audsconf = (params->Channels > 2u) ? (uint8_t)DW_HDMI_FC_AUDSCONF_LAYOUT_1 : 0x00u;
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCONF, audsconf);
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSV, 0x00u); /* valid samples */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSU, 0x00u);

    const uint8_t srCode = DwHdmiIecSampleRateCode(params->SampleRateHz);
    const uint8_t wlCode = DwHdmiIecWordLenCode(params->SampleBits);
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS0, params->NonPcm ? 0x02u : 0x00u);
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS1, 0x00u);
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS2, 0x00u);
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS3, 0x42u); /* right: channels 2, 4 */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS4, 0x86u); /* right: 6, 8 */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS5, 0x31u); /* left: 1, 3 */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS6, 0x75u); /* left: 5, 7 */
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS7, (uint8_t)(srCode & 0x0Fu));
    io->WriteByte(io->Context, DW_HDMI_FC_AUDSCHNLS8, (uint8_t)(((~srCode & 0x0Fu) << 4) | (wlCode & 0x0Fu)));

    /* 7. Release I2S FIFO reset and pulse MC_SWRSTZ I2S reset */
    io->WriteByte(io->Context, DW_HDMI_AUD_CONF0,
                  (uint8_t)(DW_HDMI_AUD_CONF0_I2S_SELECT | laneMask));

    uint8_t swrstz = io->ReadByte(io->Context, DW_HDMI_MC_SWRSTZ);
    io->WriteByte(io->Context, DW_HDMI_MC_SWRSTZ, (uint8_t)(swrstz & (~DW_HDMI_MC_SWRSTZ_I2SSWRST_REQ & 0xFFu)));
    io->WriteByte(io->Context, DW_HDMI_MC_SWRSTZ, (uint8_t)(swrstz | DW_HDMI_MC_SWRSTZ_I2SSWRST_REQ));

    return true;
}

bool DwHdmiAudioSetMute(const DW_HDMI_AUDIO_IO *io, bool mute)
{
    if (!io || !io->ReadByte || !io->WriteByte) {
        return false;
    }
    uint8_t conf0 = io->ReadByte(io->Context, DW_HDMI_AUD_CONF0);
    if (mute) {
        io->WriteByte(io->Context, DW_HDMI_AUD_CONF0,
                      (uint8_t)(conf0 | DW_HDMI_AUD_CONF0_SW_RESET));
    } else {
        io->WriteByte(io->Context, DW_HDMI_AUD_CONF0,
                      (uint8_t)(conf0 & (~DW_HDMI_AUD_CONF0_SW_RESET & 0xFFu)));
        uint8_t swrstz = io->ReadByte(io->Context, DW_HDMI_MC_SWRSTZ);
        io->WriteByte(io->Context, DW_HDMI_MC_SWRSTZ,
                      (uint8_t)(swrstz & (~DW_HDMI_MC_SWRSTZ_I2SSWRST_REQ & 0xFFu)));
        io->WriteByte(io->Context, DW_HDMI_MC_SWRSTZ,
                      (uint8_t)(swrstz | DW_HDMI_MC_SWRSTZ_I2SSWRST_REQ));
    }
    return true;
}

/*
 * Build standard CEA-861D / HDA ELD v2 from raw EDID bytes.
 * Header: 4 bytes, Baseline: 16 bytes + MNL + 3 * SAD_Count.
 */
uint32_t DwHdmiBuildEldFromEdid(
    const uint8_t *edid,
    uint32_t edidBytes,
    uint8_t *outEld,
    uint32_t outCap)
{
    if (!edid || edidBytes < 128u || !outEld || outCap < 32u) {
        return 0u;
    }
    /* Verify EDID 1.x header */
    static const uint8_t hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    for (uint32_t i = 0; i < 8u; ++i) {
        if (edid[i] != hdr[i]) return 0u;
    }

    uint8_t monitorName[16];
    uint32_t mnl = 0u;
    for (uint32_t d = 0; d < 4u; ++d) {
        const uint8_t *desc = edid + 54u + d * 18u;
        if (desc[0] == 0u && desc[1] == 0u && desc[2] == 0u && desc[3] == 0xFCu) {
            for (uint32_t k = 0; k < 13u; ++k) {
                uint8_t c = desc[5u + k];
                if (c == 0x0Au || c == 0x00u) break;
                monitorName[mnl++] = c;
            }
            while (mnl > 0u && monitorName[mnl - 1u] == ' ') --mnl;
            break;
        }
    }

    uint8_t sads[15 * 3];
    uint32_t sadCount = 0u;
    uint8_t spkAlloc = 0x01u; /* FL/FR default */

    /* Parse CTA-861 extension block (block 1) for Short Audio Descriptors & Speaker Allocation */
    if (edidBytes >= 256u && edid[128] == 0x02u && edid[129] >= 0x03u) {
        const uint8_t *cta = edid + 128u;
        uint32_t dtdOff = cta[2];
        if (dtdOff >= 4u && dtdOff <= 127u) {
            uint32_t pos = 4u;
            while (pos < dtdOff) {
                uint8_t tag = (uint8_t)((cta[pos] >> 5) & 0x07u);
                uint8_t len = (uint8_t)(cta[pos] & 0x1Fu);
                pos += 1u;
                if (pos + len > dtdOff) break;
                if (tag == 1u) {
                    /* Audio Data Block: 3-byte SADs */
                    for (uint32_t s = 0; s + 3u <= len && sadCount < 15u; s += 3u) {
                        sads[sadCount * 3u + 0u] = cta[pos + s + 0u];
                        sads[sadCount * 3u + 1u] = cta[pos + s + 1u];
                        sads[sadCount * 3u + 2u] = cta[pos + s + 2u];
                        sadCount++;
                    }
                } else if (tag == 4u && len >= 1u) {
                    /* Speaker Allocation Data Block */
                    spkAlloc = cta[pos];
                }
                pos += len;
            }
        }
    }

    /* Fallback basic HDMI LPCM 2ch 48 kHz 16/24-bit SAD if sink omitted Audio Data Block */
    if (sadCount == 0u) {
        sads[0] = (1u << 3) | 1u; /* Format=LPCM(1), max_ch-1=1 (2ch) */
        sads[1] = 0x06u;          /* 44.1 kHz + 48 kHz */
        sads[2] = 0x05u;          /* 16-bit + 24-bit */
        sadCount = 1u;
    }

    const uint32_t baselineLen = 16u + mnl + sadCount * 3u;
    const uint32_t totalLen = (4u + baselineLen + 3u) & ~3u;
    if (totalLen > outCap) {
        return 0u;
    }

    DW_MEMSET(outEld, 0, totalLen);
    /* Byte 0: ELD_Ver = 2 (bits 7:3) */
    outEld[0] = (2u << 3);
    /* Byte 2: Baseline_ELD_Len in dwords */
    outEld[2] = (uint8_t)((baselineLen + 3u) / 4u);
    /* Byte 4: CEA_EDID_Ver = 3 (bits 7:5), MNL (bits 4:0) */
    outEld[4] = (uint8_t)((3u << 5) | (mnl & 0x1Fu));
    /* Byte 5: SAD_Count (bits 7:4), Conn_Type=0 HDMI (bits 3:2), S_AI=0, HDCP=0 */
    outEld[5] = (uint8_t)((sadCount & 0x0Fu) << 4);
    /* Byte 7: Speaker Allocation */
    outEld[7] = spkAlloc;
    /* Bytes 16..17: Manufacturer ID, 18..19: Product Code from EDID */
    outEld[16] = edid[8];
    outEld[17] = edid[9];
    outEld[18] = edid[10];
    outEld[19] = edid[11];

    if (mnl > 0u) {
        DW_MEMCPY(outEld + 20u, monitorName, mnl);
    }
    DW_MEMCPY(outEld + 20u + mnl, sads, sadCount * 3u);
    return totalLen;
}

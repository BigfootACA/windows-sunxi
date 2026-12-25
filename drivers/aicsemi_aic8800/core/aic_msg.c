/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_msg.h"
#include <string.h>

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | ((uint32_t)get16(p + 2) << 16);
}

static void put_channel(uint8_t *p, const aic_channel *channel)
{
    put16(p, channel->frequency);
    p[2] = channel->band;
    p[3] = channel->flags;
    p[4] = (uint8_t)channel->max_power;
}

size_t aic_put_stack_start(uint8_t *out, size_t capacity, int start,
                           uint8_t vendor_info)
{
    if (!out || capacity < AIC_STACK_START_SIZE)
        return 0;
    memset(out, 0, AIC_STACK_START_SIZE);
    out[0] = start ? 1 : 0;
    out[2] = vendor_info;
    return AIC_STACK_START_SIZE;
}

size_t aic_put_add_station(uint8_t *out, size_t capacity,
                           const uint8_t mac[AIC_ETH_ALEN])
{
    if (!out || !mac || capacity < AIC_ADD_IF_SIZE)
        return 0;
    /* Type 0 is a station; the P2P flag stays clear. */
    memset(out, 0, AIC_ADD_IF_SIZE);
    memcpy(out + 2, mac, AIC_ETH_ALEN);
    return AIC_ADD_IF_SIZE;
}

size_t aic_put_add_p2p_client(uint8_t *out, size_t capacity,
                              const uint8_t mac[AIC_ETH_ALEN])
{
    size_t length = aic_put_add_station(out, capacity, mac);

    if (length)
        out[8] = 1;
    return length;
}

size_t aic_put_scan(uint8_t *out, size_t capacity, const aic_scan *scan)
{
    size_t i;

    if (!out || !scan || capacity < AIC_SCAN_START_SIZE)
        return 0;
    if (!scan->channels || !scan->channel_count ||
        scan->channel_count > AIC_SCAN_CHANNEL_MAX ||
        scan->ssid_count > AIC_SCAN_SSID_MAX ||
        (scan->ssid_count && !scan->ssids))
        return 0;
    memset(out, 0, AIC_SCAN_START_SIZE);
    for (i = 0; i < scan->channel_count; i++)
        put_channel(out + 6 * i, &scan->channels[i]);
    for (i = 0; i < scan->ssid_count; i++) {
        uint8_t *p = out + 252 + 33 * i;

        if (scan->ssids[i].length > AIC_SSID_MAX)
            return 0;
        p[0] = scan->ssids[i].length;
        memcpy(p + 1, scan->ssids[i].bytes, scan->ssids[i].length);
    }
    if (scan->bssid)
        memcpy(out + 352, scan->bssid, AIC_ETH_ALEN);
    else
        memset(out + 352, 0xff, AIC_ETH_ALEN);
    out[366] = scan->vif;
    out[367] = (uint8_t)scan->channel_count;
    out[368] = (uint8_t)scan->ssid_count;
    out[369] = scan->no_cck ? 1 : 0;
    put32(out + 372, scan->dwell_us);
    return AIC_SCAN_START_SIZE;
}

size_t aic_put_channels(uint8_t *out, size_t capacity,
                        const aic_channel *channels, size_t count)
{
    size_t low = 0, high = 0, i;

    if (!out || !channels || !count || capacity < AIC_CHAN_CONFIG_SIZE)
        return 0;
    memset(out, 0, AIC_CHAN_CONFIG_SIZE);
    for (i = 0; i < count; i++) {
        if (channels[i].band == AIC_BAND_2G4 && low < AIC_MAX_CHANNELS_2G4)
            put_channel(out + 6 * low++, &channels[i]);
        else if (channels[i].band == AIC_BAND_5G && high < AIC_MAX_CHANNELS_5G)
            put_channel(out + 84 + 6 * high++, &channels[i]);
        else
            return 0;
    }
    out[252] = (uint8_t)low;
    out[253] = (uint8_t)high;
    return AIC_CHAN_CONFIG_SIZE;
}

size_t aic_put_get_mac(uint8_t *out, size_t capacity)
{
    if (!out || capacity < 4)
        return 0;
    put32(out, 1); /* read the fuses */
    return 4;
}

size_t aic_put_remove_if(uint8_t *out, size_t capacity, uint8_t vif)
{
    if (!out || !capacity || vif >= AIC_VIF_COUNT)
        return 0;
    out[0] = vif;
    return 1;
}

size_t aic_put_start(uint8_t *out, size_t capacity,
                     uint32_t uapsd_timeout_ms, uint16_t clock_accuracy_ppm)
{
    if (!out || capacity < AIC_START_SIZE)
        return 0;
    /* The PHY parameters stay zero: the reference drivers never set them. */
    memset(out, 0, AIC_START_SIZE);
    put32(out + 64, uapsd_timeout_ms);
    put16(out + 68, clock_accuracy_ppm);
    return AIC_START_SIZE;
}

size_t aic_put_coex(uint8_t *out, size_t capacity, int bluetooth)
{
    if (!out || capacity < AIC_COEX_SIZE)
        return 0;
    memset(out, 0, AIC_COEX_SIZE);
    out[0] = bluetooth ? 1 : 0;
    out[2] = 1; /* null frames are protected with CTS */
    return AIC_COEX_SIZE;
}

size_t aic_put_scan_ies(uint8_t *out, size_t capacity, uint8_t vif,
                        const uint8_t *ies, size_t length)
{
    if (!out || capacity < AIC_VENDOR_IE_SIZE || vif >= AIC_VIF_COUNT ||
        length > AIC_IE_MAX || (length && !ies))
        return 0;
    memset(out, 0, AIC_VENDOR_IE_SIZE);
    put16(out, (uint16_t)length);
    out[2] = vif;
    if (length)
        memcpy(out + 3, ies, length);
    return AIC_VENDOR_IE_SIZE;
}

size_t aic_put_config(uint8_t *out, size_t capacity,
                      const aic_capabilities *capabilities)
{
    const aic_capabilities *c = capabilities;

    if (!out || !c || capacity < AIC_CONFIG_SIZE ||
        c->max_width > AIC_WIDTH_80)
        return 0;
    memset(out, 0, AIC_CONFIG_SIZE);
    if (c->ht) {
        put16(out, c->ht_info);
        out[2] = c->ht_ampdu;
        memcpy(out + 3, c->ht_mcs, sizeof(c->ht_mcs));
    }
    if (c->vht) {
        put32(out + 32, c->vht_info);
        put16(out + 36, c->vht_rx_map);
        put16(out + 38, c->vht_rx_rate);
        put16(out + 40, c->vht_tx_map);
        put16(out + 42, c->vht_tx_rate);
    }
    if (c->he) {
        memcpy(out + 44, c->he_mac, sizeof(c->he_mac));
        memcpy(out + 50, c->he_phy, sizeof(c->he_phy));
        put16(out + 62, c->he_rx_map);
        put16(out + 64, c->he_tx_map);
        memset(out + 66, 0xff, 8); /* 160 and 80+80 MHz: no stream */
        memcpy(out + 74, c->he_ppe, sizeof(c->he_ppe));
    }
    put16(out + 100, c->tx_lifetime_ms);
    out[102] = c->max_width;
    out[103] = c->ht ? 1 : 0;
    out[104] = c->vht ? 1 : 0;
    out[105] = c->he ? 1 : 0;
    out[106] = c->he && c->he_uplink_ofdma ? 1 : 0;
    out[107] = c->power_save ? 1 : 0;
    out[108] = c->antenna_diversity ? 1 : 0;
    out[109] = c->dynamic_power_save ? 1 : 0;
    return AIC_CONFIG_SIZE;
}

/* The unions behind these requests have grown with every new chip. */
static size_t power_levels_size(aic_abi abi)
{
    switch (abi) {
    case AIC_ABI_USB:
    case AIC_ABI_SDIO:
    case AIC_ABI_PCIE_X2:
        return 95;
    case AIC_ABI_PCIE:
        return 69;
    default:
        return 0;
    }
}

static size_t power_adjust_size(aic_abi abi)
{
    switch (abi) {
    case AIC_ABI_USB:
    case AIC_ABI_SDIO:
    case AIC_ABI_PCIE:
        return 10;
    case AIC_ABI_PCIE_X2:
        return 25;
    default:
        return 0;
    }
}

static size_t power_offset_size(aic_abi abi)
{
    switch (abi) {
    case AIC_ABI_USB:
    case AIC_ABI_SDIO:
    case AIC_ABI_PCIE_X2:
        return 86;
    case AIC_ABI_PCIE:
        return 28;
    default:
        return 0;
    }
}

static size_t rf_calibration_size(aic_abi abi)
{
    switch (abi) {
    case AIC_ABI_USB:
    case AIC_ABI_SDIO:
        return 24;
    case AIC_ABI_PCIE:
        return 264;
    case AIC_ABI_PCIE_X2:
        return 576;
    default:
        return 0;
    }
}

size_t aic_put_power_levels(uint8_t *out, size_t capacity, aic_abi abi,
                            const aic_power_levels *levels)
{
    size_t size = power_levels_size(abi);

    if (!out || !levels || !size || capacity < size)
        return 0;
    memset(out, 0, size);
    out[0] = 1;
    memcpy(out + 1, levels->legacy_2g4, 12);
    memcpy(out + 13, levels->ht_vht_2g4, 10);
    memcpy(out + 23, levels->he_2g4, 12);
    memcpy(out + 35, levels->legacy_5g, 12);
    memcpy(out + 47, levels->ht_vht_5g, 10);
    memcpy(out + 57, levels->he_5g, 12);
    return size;
}

size_t aic_put_power_adjust(uint8_t *out, size_t capacity, aic_abi abi,
                            const aic_power_adjust *adjust)
{
    size_t size = power_adjust_size(abi);

    if (!out || !adjust || !size || capacity < size)
        return 0;
    memset(out, 0, size);
    out[0] = 1;
    memcpy(out + 1, adjust->band_2g4, 3);
    memcpy(out + 4, adjust->band_5g, 6);
    return size;
}

size_t aic_put_power_offset(uint8_t *out, size_t capacity, aic_abi abi,
                            const aic_power_offset *offset)
{
    size_t size = power_offset_size(abi);

    if (!out || !offset || !size || capacity < size)
        return 0;
    memset(out, 0, size);
    out[0] = 1;
    memcpy(out + 1, offset->band_2g4, 9);
    memcpy(out + 10, offset->band_5g, 18);
    return size;
}

size_t aic_put_rf_calibration(uint8_t *out, size_t capacity, aic_abi abi,
                              const aic_rf_calibration *calibration)
{
    size_t size = rf_calibration_size(abi);

    if (!out || !calibration || !size || capacity < size)
        return 0;
    /* The PCIe layouts end with room for saved results; zero means none. */
    memset(out, 0, size);
    put32(out, calibration->calibrate_2g4);
    put32(out + 4, calibration->calibrate_5g);
    put32(out + 8, calibration->alpha);
    put32(out + 12, calibration->bt_enable);
    put32(out + 16, calibration->bt_parameter);
    out[20] = calibration->xtal_cap;
    out[21] = calibration->xtal_fine;
    return size;
}

size_t aic_put_connect(uint8_t *out, size_t capacity,
                       const aic_connect *connect)
{
    const aic_connect *c = connect;

    if (!out || !c || capacity < AIC_CONNECT_SIZE ||
        c->ssid.length > AIC_SSID_MAX || c->vif >= AIC_VIF_COUNT ||
        c->auth > AIC_AUTH_SAE || c->ies_length > AIC_IE_MAX ||
        (c->ies_length && !c->ies))
        return 0;
    memset(out, 0, AIC_CONNECT_SIZE);
    out[0] = c->ssid.length;
    memcpy(out + 1, c->ssid.bytes, c->ssid.length);
    if (c->bssid)
        memcpy(out + 34, c->bssid, AIC_ETH_ALEN);
    else
        memset(out + 34, 0xff, AIC_ETH_ALEN);
    if (c->channel) {
        put16(out + 40, c->channel->frequency);
        out[42] = c->channel->band;
        out[43] = c->channel->flags;
        /* The power limit comes from ME_CHAN_CONFIG; this field stays 0. */
    } else {
        put16(out + 40, 0xffff);
    }
    put32(out + 48, c->flags);
    /* EAPOL (0x888e) as it appears in the frame, not as a number. */
    out[52] = 0x88;
    out[53] = 0x8e;
    put16(out + 54, (uint16_t)c->ies_length);
    put16(out + 56, c->listen_interval);
    out[58] = c->skip_group_traffic ? 1 : 0;
    out[59] = c->auth;
    out[60] = c->uapsd_queues;
    out[61] = c->vif;
    if (c->ies_length)
        memcpy(out + 64, c->ies, c->ies_length);
    return AIC_CONNECT_SIZE;
}

size_t aic_put_disconnect(uint8_t *out, size_t capacity, uint8_t vif,
                          uint16_t reason)
{
    if (!out || capacity < 4 || vif >= AIC_VIF_COUNT)
        return 0;
    put16(out, reason);
    out[2] = vif;
    out[3] = 0;
    return 4;
}

size_t aic_put_external_auth(uint8_t *out, size_t capacity, uint8_t vif,
                             uint16_t status)
{
    if (!out || capacity < 4 || vif >= AIC_VIF_COUNT)
        return 0;
    out[0] = vif;
    out[1] = 0;
    put16(out + 2, status);
    return 4;
}

/* 0: the cipher is unknown. */
static size_t key_length(uint8_t cipher)
{
    switch (cipher) {
    case AIC_SUITE_WEP40:
        return 5;
    case AIC_SUITE_WEP104:
        return 13;
    case AIC_SUITE_CCMP:
    case AIC_SUITE_GCMP:
    case AIC_SUITE_BIP_CMAC:
    case AIC_SUITE_BIP_GMAC:
        return 16;
    case AIC_SUITE_TKIP:
    case AIC_SUITE_SMS4:
    case AIC_SUITE_GCMP_256:
    case AIC_SUITE_CCMP_256:
    case AIC_SUITE_BIP_GMAC_256:
    case AIC_SUITE_BIP_CMAC_256:
        return 32;
    default:
        return 0;
    }
}

size_t aic_put_key(uint8_t *out, size_t capacity, const aic_key *key)
{
    if (!out || !key || !key->key || capacity < AIC_KEY_ADD_SIZE ||
        !key->key_length || key->key_length != key_length(key->cipher) ||
        key->vif >= AIC_VIF_COUNT || key->index > 7 ||
        (key->station != AIC_STATION_GROUP &&
         key->station >= AIC_STATION_MAX) ||
        (key->pairwise && key->station == AIC_STATION_GROUP))
        return 0;
    memset(out, 0, AIC_KEY_ADD_SIZE);
    if (key->station == AIC_STATION_GROUP)
        out[0] = key->index;
    out[1] = key->station;
    out[4] = (uint8_t)key->key_length;
    memcpy(out + 8, key->key, key->key_length);
    out[40] = key->cipher;
    out[41] = key->vif;
    out[43] = key->pairwise ? 1 : 0;
    return AIC_KEY_ADD_SIZE;
}

size_t aic_put_key_delete(uint8_t *out, size_t capacity, uint8_t hw_index)
{
    if (!out || !capacity)
        return 0;
    out[0] = hw_index;
    return 1;
}

size_t aic_put_control_port(uint8_t *out, size_t capacity, uint8_t station,
                            int open)
{
    if (!out || capacity < 2 || station >= AIC_STATION_MAX)
        return 0;
    out[0] = station;
    out[1] = open ? 1 : 0;
    return 2;
}

size_t aic_put_power_save(uint8_t *out, size_t capacity, uint8_t mode)
{
    if (!out || !capacity || mode > AIC_POWER_SAVE_DYNAMIC)
        return 0;
    out[0] = mode;
    return 1;
}

size_t aic_put_wake_magic(uint8_t *out, size_t capacity)
{
    if (!out || capacity < AIC_WAKE_MAGIC_SIZE)
        return 0;
    memset(out, 0, AIC_WAKE_MAGIC_SIZE);
    put32(out, AIC_HWCONFIG_WAKE);
    put16(out + 4, 1); /* turn it on */
    put16(out + 6, AIC_WAKE_OFFSET);
    put16(out + 8, 6);
    memset(out + 10, 0xff, 12); /* mask, then pattern */
    return AIC_WAKE_MAGIC_SIZE;
}

int aic_has_magic(const uint8_t *data, size_t length, const uint8_t address[6])
{
    enum { SYNC = 6, TIMES = 16 };
    size_t ones = 0;
    if (!data || !address)
        return 0;
    for (size_t at = 0; at < length; ++at) {
        /* The stream may be longer than six bytes. */
        if (ones >= SYNC && length - at >= TIMES * 6) {
            int i = 0;
            while (i < TIMES && !memcmp(data + at + (size_t)i * 6, address, 6))
                ++i;
            if (i == TIMES)
                return 1;
        }
        ones = data[at] == 0xff ? ones + 1 : 0;
    }
    return 0;
}

size_t aic_put_arp_answer(uint8_t *out, size_t capacity, uint8_t vif,
                          const uint8_t address[4])
{
    if (!out || capacity < AIC_ARP_ANSWER_SIZE)
        return 0;
    memset(out, 0, AIC_ARP_ANSWER_SIZE);
    if (address)
        memcpy(out, address, 4);
    out[4] = address != NULL;
    out[5] = vif;
    return AIC_ARP_ANSWER_SIZE;
}

size_t aic_put_receive_filter(uint8_t *out, size_t capacity, int group)
{
    enum { STATION = 0x3503848c, MULTICAST = 1 << 2 };
    if (!out || capacity < AIC_RECEIVE_FILTER_SIZE)
        return 0;
    put32(out, group ? STATION : STATION & ~MULTICAST);
    return AIC_RECEIVE_FILTER_SIZE;
}

int aic_get_hwconfig(const uint8_t *in, size_t length, uint32_t *which)
{
    if (!in || !which || length < 4)
        return 0;
    *which = get32(in);
    return 1;
}

size_t aic_put_rssi_threshold(uint8_t *out, size_t capacity, uint8_t vif,
                              int8_t threshold, uint8_t hysteresis)
{
    if (!out || capacity < 3 || vif >= AIC_VIF_COUNT)
        return 0;
    out[0] = vif;
    out[1] = (uint8_t)threshold;
    out[2] = hysteresis;
    return 3;
}

size_t aic_put_station_info(uint8_t *out, size_t capacity, int marker,
                            uint8_t station)
{
    if (!out || station >= AIC_STATION_MAX)
        return 0;
    /* USB and SDIO firmware older than the D80X2 looks for a marker. */
    if (marker) {
        if (capacity < 4)
            return 0;
        out[0] = station;
        out[1] = 's';
        out[2] = 't';
        out[3] = 'a';
        return 4;
    }
    if (!capacity)
        return 0;
    out[0] = station;
    return 1;
}

size_t aic_put_traffic(uint8_t *out, size_t capacity, uint8_t station,
                       int available, int uapsd)
{
    if (!out || capacity < 3 || station >= AIC_STATION_MAX)
        return 0;
    out[0] = station;
    out[1] = available ? 1 : 0;
    out[2] = uapsd ? 1 : 0;
    return 3;
}

void aic_limit_capabilities(aic_capabilities *c, unsigned without)
{
    if (without & AIC_WITHOUT_BEAMFORMING) {
        c->vht_info &= ~0x0018f000u; /* SU and MU, sounding streams */
        c->he_phy[4] &= (uint8_t)~0x1d; /* SU, sounding streams */
        c->he_phy[5] &= (uint8_t)~0xc0; /* groups of 16 */
        c->he_phy[6] &= (uint8_t)~0x4f; /* codebooks, feedback, MU */
    }
    if (without & AIC_WITHOUT_LONG_AMSDU) {
        c->ht_info &= (uint16_t)~0x0800; /* 3839 */
        c->vht_info &= ~3u;              /* an MPDU of 3895 */
    }
}
void aic_default_capabilities(aic_capabilities *capabilities, uint8_t modes,
                              const aic_radio *radio)
{
    /* Highest VHT rate with MCS 9 (20 MHz: MCS 8), in Mbit/s. */
    static const uint16_t vht_rate[3] = {78, 180, 390};
    static const uint8_t he_phy[11] = {0x06, 0xe0, 0x2b, 0x58, 0x0d, 0xc0,
                                       0xcf, 0x00, 0x02, 0x30, 0x00};
    aic_capabilities *c = capabilities;
    uint8_t max_width;
    int two;

    if (!c || !radio)
        return;
    max_width = radio->max_width > AIC_WIDTH_80 ? (uint8_t)AIC_WIDTH_80
                                                : radio->max_width;
    two = radio->streams > 1;
    memset(c, 0, sizeof(*c));
    c->max_width = max_width;
    c->power_save = 1;
    c->antenna_diversity = 1;
    c->tx_lifetime_ms = 1000;
    if (!(modes & AIC_MODE_HT))
        return;
    c->ht = 1;
    c->ht_info = 0x0921; /* LDPC, short GI, one RX STBC stream, A-MSDU 7935 */
    c->ht_ampdu = 0x1f;  /* 64 KiB, 16 us */
    c->ht_mcs[0] = 0xff;
    c->ht_mcs[10] = 72;
    c->ht_mcs[12] = 1;
    if (max_width >= AIC_WIDTH_40) {
        c->ht_info |= 0x0042; /* 40 MHz with short GI */
        c->ht_mcs[4] = 1;     /* MCS 32 */
        c->ht_mcs[10] = 150;
    }
    if (two) {
        c->ht_info |= 0x0080; /* TX STBC */
        c->ht_mcs[1] = 0xff;
        put16(c->ht_mcs + 10, 2u * c->ht_mcs[10]);
    }
    if (!(modes & AIC_MODE_VHT))
        return;
    c->vht = 1;
    /* A-MSDU 7935, LDPC, RX STBC, SU and MU beamforming, A-MPDU 1 MiB. The
     * firmware checks the length of an MPDU, so not more than its own driver
     * announces. */
    c->vht_info = 0x03987111;
    if (max_width >= AIC_WIDTH_80 && radio->short_guard_80)
        c->vht_info |= 0x20;
    if (two)
        c->vht_info |= 0x80; /* TX STBC */
    /* Two bits for each stream: MCS 0-9, or 0-8 because 20 MHz has no MCS 9;
     * 3: no such stream. */
    c->vht_rx_map = max_width >= AIC_WIDTH_40 ? (two ? 0xfffa : 0xfffe)
                                              : (two ? 0xfff5 : 0xfffd);
    c->vht_tx_map = c->vht_rx_map;
    c->vht_rx_rate = (uint16_t)(vht_rate[max_width] * (two ? 2 : 1));
    c->vht_tx_rate = c->vht_rx_rate;
    if (!(modes & AIC_MODE_HE))
        return;
    c->he = 1;
    c->he_mac[2] = 0x02; /* all-ack */
    memcpy(c->he_phy, he_phy, sizeof(he_phy));
    /* As above: MCS 0-11 or 0-9. */
    c->he_rx_map = radio->he_max_mcs > 9 ? (two ? 0xfffa : 0xfffe)
                                         : (two ? 0xfff5 : 0xfffd);
    c->he_tx_map = c->he_rx_map;
    /* PPE thresholds: a header of seven bits (streams, widths), then six bits
     * for each stream and width, the lowest bit first: 16 us from BPSK on. */
    c->he_ppe[0] = 0x08;
    c->he_ppe[1] = 0x1c;
    c->he_ppe[2] = 0x07;
    if (max_width == AIC_WIDTH_20)
        c->he_phy[0] = 0;
    if (max_width >= AIC_WIDTH_40)
        c->he_ppe[0] |= 0x10;
    if (max_width >= AIC_WIDTH_80) {
        c->he_ppe[0] |= 0x20;
        c->he_ppe[2] |= 0xc0;
        c->he_ppe[3] |= 0x01;
    }
    if (two) {
        c->he_phy[2] |= 0x04; /* TX STBC */
        c->he_ppe[0] |= 0x01;
        c->he_ppe[3] |= 0x70;
        c->he_ppe[4] |= 0x1c;
        c->he_ppe[5] |= 0x07;
    }
}

int aic_get_version(const uint8_t *in, size_t length, aic_version *version)
{
    if (!in || !version || length < 27)
        return 0;
    version->lmac = get32(in);
    version->machw1 = get32(in + 4);
    version->machw2 = get32(in + 8);
    version->phy1 = get32(in + 12);
    version->phy2 = get32(in + 16);
    version->features = get32(in + 20);
    version->max_stations = get16(in + 24);
    version->max_vifs = in[26];
    return 1;
}

int aic_get_mac_address(const uint8_t *in, size_t length,
                        uint8_t mac[AIC_ETH_ALEN])
{
    uint8_t any = 0;
    size_t i;

    if (!in || !mac || length < AIC_ETH_ALEN)
        return 0;
    for (i = 0; i < AIC_ETH_ALEN; i++)
        any |= in[i];
    /* An unprogrammed fuse reads as zero; a group address is never valid. */
    if (!any || (in[0] & 1))
        return 0;
    memcpy(mac, in, AIC_ETH_ALEN);
    return 1;
}

int aic_get_fw_version(const uint8_t *in, size_t length, char *text,
                       size_t capacity)
{
    size_t count, i;

    if (!in || !text || !capacity || !length)
        return 0;
    count = in[0];
    if (count > 63 || count > length - 1 || count >= capacity)
        return 0;
    for (i = 0; i < count && in[1 + i]; i++)
        text[i] = in[1 + i] >= 0x20 && in[1 + i] < 0x7f ? (char)in[1 + i] : '?';
    text[i] = 0;
    return 1;
}

int aic_get_add_if(const uint8_t *in, size_t length, uint8_t *vif)
{
    if (!in || !vif || length < 2 || in[0])
        return 0;
    *vif = in[1];
    return 1;
}

int aic_get_scan_result(const uint8_t *in, size_t length,
                        aic_scan_result *result)
{
    size_t frame;

    if (!in || !result || length < AIC_SCAN_RESULT_HEADER)
        return 0;
    frame = get16(in);
    if (!frame || frame > length - AIC_SCAN_RESULT_HEADER)
        return 0;
    result->frame_control = get16(in + 2);
    result->frequency = get16(in + 4);
    result->band = in[6];
    result->rssi = (int8_t)in[9];
    result->frame = in + AIC_SCAN_RESULT_HEADER;
    result->frame_length = frame;
    return 1;
}

int aic_get_stack_start(const uint8_t *in, size_t length, uint8_t *has_5g)
{
    if (!in || !has_5g || length < 2)
        return 0;
    *has_5g = in[0] ? 1 : 0;
    return 1;
}

int aic_get_scan_end(const uint8_t *in, size_t length, uint8_t *status)
{
    if (!in || !status || length < 3)
        return 0;
    *status = in[1];
    return 1;
}

int aic_get_connect_confirm(const uint8_t *in, size_t length, uint8_t *status)
{
    if (!in || !status || !length)
        return 0;
    *status = in[0];
    return 1;
}

int aic_get_connect_result(const uint8_t *in, size_t length,
                           aic_connect_result *result)
{
    size_t request, response, i;

    if (!in || !result || length < AIC_CONNECT_RESULT_SIZE)
        return 0;
    request = get16(in + 14);
    response = get16(in + 16);
    if (request > AIC_ASSOC_IE_MAX || response > AIC_ASSOC_IE_MAX - request)
        return 0;
    result->status = get16(in);
    memcpy(result->bssid, in + 2, AIC_ETH_ALEN);
    result->roamed = in[8] ? 1 : 0;
    result->vif = in[9];
    result->station = in[10];
    result->context = in[11];
    result->qos = in[12] ? 1 : 0;
    result->acm = in[13];
    result->request_ies = in + 20;
    result->request_length = request;
    result->response_ies = in + 20 + request;
    result->response_length = response;
    result->association_id = get16(in + 820);
    result->band = in[822];
    result->frequency = get16(in + 824);
    result->width = in[826];
    result->center1 = get32(in + 828);
    result->center2 = get32(in + 832);
    for (i = 0; i < 4; i++)
        result->edca[i] = get32(in + 836 + 4 * i);
    if (result->vif >= AIC_VIF_COUNT)
        return 0;
    /* The other fields only describe an association that exists. */
    if (!result->status &&
        (result->station >= AIC_STATION_MAX ||
         result->context >= AIC_CONTEXT_MAX || result->band > AIC_BAND_5G ||
         result->width > 4 /* 80+80 MHz */ || (result->bssid[0] & 1)))
        return 0;
    return 1;
}

int aic_get_disconnect(const uint8_t *in, size_t length, aic_abi abi,
                       aic_disconnect *disconnect)
{
    size_t size = abi == AIC_ABI_PCIE ? 4 : 6;

    if (!in || !disconnect || length < size || in[2] >= AIC_VIF_COUNT)
        return 0;
    disconnect->reason = get16(in);
    disconnect->vif = in[2];
    /* The PCIe D80 has no separate flag for a transition over the DS. */
    disconnect->reassociating =
        in[3] || (abi != AIC_ABI_PCIE && in[4]) ? 1 : 0;
    return 1;
}

int aic_get_external_auth(const uint8_t *in, size_t length,
                          aic_external_auth *auth)
{
    if (!in || !auth || length < 44 || in[0] >= AIC_VIF_COUNT ||
        in[1] > AIC_SSID_MAX || (in[34] & 1))
        return 0;
    memset(auth, 0, sizeof(*auth));
    auth->vif = in[0];
    auth->ssid.length = in[1];
    memcpy(auth->ssid.bytes, in + 2, in[1]);
    memcpy(auth->bssid, in + 34, AIC_ETH_ALEN);
    auth->akm = get32(in + 40);
    return 1;
}

int aic_get_key_confirm(const uint8_t *in, size_t length, uint8_t *status,
                        uint8_t *hw_index)
{
    if (!in || !status || !hw_index || length < 2)
        return 0;
    *status = in[0];
    *hw_index = in[1];
    return 1;
}

/* Data bits per subcarrier and symbol of an MCS, times 12. */
static const uint8_t mcs_bits[12] = {6, 12, 18, 24, 36, 48,
                                     54, 60, 72, 80, 90, 100};

/* HE on this many data subcarriers. */
static uint32_t he_rate(const aic_station_info *info, uint32_t tones)
{
    static const uint16_t symbol[3] = {136, 144, 160}; /* 0.1 us */

    if (info->guard > 2 || info->mcs > 11)
        return 0;
    return tones * mcs_bits[info->mcs] * info->streams * 100 /
           (12u * symbol[info->guard]);
}

/* Data rate in 100 kbit/s, or 0 for a combination that does not exist. */
static uint32_t data_rate(const aic_station_info *info)
{
    static const uint16_t legacy[12] = {10, 20, 55, 110, 60, 90,
                                        120, 180, 240, 360, 480, 540};
    static const uint16_t tones[3] = {52, 108, 234};
    static const uint16_t he_tones[3] = {234, 468, 980};
    static const uint16_t symbol[2] = {40, 36}; /* 0.1 us */

    if (info->format < 2)
        return info->mcs < 12 ? legacy[info->mcs] : 0;
    if (info->width > AIC_WIDTH_80 || !info->streams)
        return 0;
    if (info->format > 4)
        return he_rate(info, he_tones[info->width]);
    if (info->guard > 1 || info->mcs > (info->format < 4 ? 7 : 9))
        return 0;
    return (uint32_t)tones[info->width] * mcs_bits[info->mcs] *
           info->streams * 100 / (12u * symbol[info->guard]);
}

int aic_get_station_info(const uint8_t *in, size_t length, aic_abi abi,
                         aic_station_info *info)
{
    uint32_t rate;
    uint8_t index;

    if (!in || !info || length < (abi == AIC_ABI_PCIE ? 28u : 32u))
        return 0;
    memset(info, 0, sizeof(*info));
    rate = get32(in);
    index = (uint8_t)(rate & 0x7f);
    info->width = (uint8_t)((rate >> 7) & 3);
    info->guard = (uint8_t)((rate >> 9) & 3);
    info->format = (uint8_t)((rate >> 11) & 7);
    if (info->format < 2) {
        info->mcs = index;
        info->streams = 1;
    } else if (info->format < 4) {
        info->mcs = index & 7;
        info->streams = (uint8_t)(((index >> 3) & 3) + 1);
    } else {
        info->mcs = index & 15;
        info->streams = (uint8_t)((index >> 4) + 1);
    }
    info->tx_rate = data_rate(info);
    info->tx_failed = get32(in + 4);
    info->rssi = (int8_t)in[8];
    info->channel_time = get32(in + 12);
    info->channel_busy = get32(in + 16);
    info->ack_failed = get32(in + 20);
    info->ack_succeeded = get32(in + 24);
    return 1;
}

/*
 * The first receive vector of the modem: format:4, width:3 | antennas |
 * RSSI | length:12, legacy rate:4 | RSSI, then by format. It is the one of
 * the modems from version 1 on, which all firmware here has.
 */
uint32_t aic_get_receive_rate(const uint8_t *v, aic_station_info *how)
{
    /* The rate field of the legacy signal field, 8-15 for OFDM. */
    static const uint8_t legacy[16] = {0, 1, 2, 3, 12, 12, 12, 12,
                                       10, 8, 6, 4, 11, 9, 7, 5};
    /* Data subcarriers of the resource units of 26 to 996 tones. */
    static const uint16_t unit[8] = {24, 48, 102, 234, 468, 980, 0, 0};
    uint32_t rate;

    memset(how, 0, sizeof(*how));
    how->format = v[0] & 15;
    how->width = (uint8_t)((v[0] >> 4) & 7);
    how->streams = 1;
    if (how->format < 2) {
        /* No frame is empty, so a length of 0 means no vector at all. */
        if (!(v[3] | (v[4] & 15)))
            return 0;
        how->mcs = legacy[v[4] >> 4];
    } else if (how->format < 4) {
        how->guard = (uint8_t)((v[6] >> 2) & 1);
        how->mcs = v[7] & 127;
        if (how->mcs > 31)
            return 0;
        how->streams = (uint8_t)((how->mcs >> 3) + 1);
        how->mcs &= 7;
    } else if (how->format == 4) {
        how->guard = (uint8_t)((v[6] >> 2) & 1);
        how->mcs = v[9] & 15;
        how->streams = (uint8_t)(((v[9] >> 4) & 7) + 1);
    } else if (how->format < 9) {
        how->guard = (uint8_t)((v[6] >> 2) & 3);
        how->mcs = v[12] & 15;
        how->streams = (uint8_t)(((v[12] >> 4) & 7) + 1);
    } else {
        return 0;
    }
    rate = data_rate(how);
    if (how->format == 6 && rate)
        /* Only a part of the width of a frame for several stations. */
        rate = he_rate(how, unit[v[11] >> 5]);
    if (how->format > 4 && (v[7] & 4))
        rate /= 2; /* dual carrier modulation */
    return rate;
}

int aic_get_rssi_event(const uint8_t *in, size_t length, aic_rssi_event *event)
{
    if (!in || !event || length < 3 || in[0] >= AIC_VIF_COUNT)
        return 0;
    event->vif = in[0];
    event->low = in[1] ? 1 : 0;
    event->rssi = (int8_t)in[2];
    return 1;
}

int aic_get_traffic_request(const uint8_t *in, size_t length,
                            aic_traffic_request *request)
{
    if (!in || !request || length < 3 || in[0] >= AIC_STATION_MAX)
        return 0;
    request->station = in[0];
    request->packets = in[1];
    request->uapsd = in[2] ? 1 : 0;
    return 1;
}

int aic_get_ps_change(const uint8_t *in, size_t length, aic_ps_change *change)
{
    if (!in || !change || length < 2 || in[0] >= AIC_STATION_MAX)
        return 0;
    change->station = in[0];
    change->asleep = in[1] ? 1 : 0;
    return 1;
}

int aic_get_tx_credits(const uint8_t *in, size_t length,
                       aic_tx_credits *credits)
{
    if (!in || !credits || length < 3 || in[0] >= AIC_STATION_MAX ||
        in[1] >= AIC_TID_MAX)
        return 0;
    credits->station = in[0];
    credits->tid = in[1];
    credits->credits = (int8_t)in[2];
    return 1;
}

int aic_get_channel_pre_switch(const uint8_t *in, size_t length,
                               uint8_t *context)
{
    if (!in || !context || !length || in[0] >= AIC_CONTEXT_MAX)
        return 0;
    *context = in[0];
    return 1;
}

int aic_get_channel_switch(const uint8_t *in, size_t length,
                           aic_channel_switch *change)
{
    if (!in || !change || length < 4 || in[0] >= AIC_CONTEXT_MAX ||
        in[2] >= AIC_VIF_COUNT)
        return 0;
    change->context = in[0];
    change->remain_on_channel = in[1] || in[3] ? 1 : 0;
    change->vif = in[2];
    return 1;
}

int aic_get_csa_finish(const uint8_t *in, size_t length, uint8_t *vif,
                       uint8_t *status, uint8_t *context)
{
    if (!in || !vif || !status || !context || length < 3 ||
        in[0] >= AIC_VIF_COUNT || in[2] >= AIC_CONTEXT_MAX)
        return 0;
    *vif = in[0];
    *status = in[1];
    *context = in[2];
    return 1;
}

int aic_get_csa_traffic(const uint8_t *in, size_t length, uint8_t *vif,
                        uint8_t *enable)
{
    if (!in || !vif || !enable || length < 2 || in[0] >= AIC_VIF_COUNT)
        return 0;
    *vif = in[0];
    *enable = in[1] ? 1 : 0;
    return 1;
}

int aic_get_channel_survey(const uint8_t *in, size_t length,
                           aic_channel_survey *survey)
{
    if (!in || !survey || length < 12)
        return 0;
    survey->frequency = get16(in);
    survey->noise = (int8_t)in[2];
    survey->time_ms = get32(in + 4);
    survey->busy_ms = get32(in + 8);
    return 1;
}

int aic_get_packet_loss(const uint8_t *in, size_t length, aic_packet_loss *loss)
{
    if (!in || !loss || length < 12 || in[0] >= AIC_VIF_COUNT)
        return 0;
    loss->vif = in[0];
    memcpy(loss->address, in + 2, AIC_ETH_ALEN);
    loss->packets = get32(in + 8);
    return 1;
}

int aic_get_mic_failure(const uint8_t *in, size_t length,
                        aic_mic_failure *failure)
{
    if (!in || !failure || length < 24 || in[17] > 3 || in[18] >= AIC_VIF_COUNT)
        return 0;
    memcpy(failure->address, in, AIC_ETH_ALEN);
    failure->group = in[16] ? 1 : 0;
    failure->key_index = in[17];
    failure->vif = in[18];
    return 1;
}

int aic_get_fw_text(const uint8_t *in, size_t length, char *text,
                    size_t capacity)
{
    size_t count, i;

    if (!in || !text || !capacity || length < 4)
        return 0;
    count = get32(in);
    if (count > length - 4)
        count = length - 4;
    if (count > capacity - 1)
        count = capacity - 1;
    for (i = 0; i < count && in[4 + i]; i++)
        text[i] = in[4 + i] >= 0x20 && in[4 + i] < 0x7f ? (char)in[4 + i] : '?';
    text[i] = 0;
    return 1;
}

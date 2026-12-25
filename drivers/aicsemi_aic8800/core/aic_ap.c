/* SPDX-License-Identifier: GPL-2.0-only */
/* See aic_ap.h. */
#include "aic_ap.h"
#include "aic_data.h"
#include <string.h>

enum { HEADER = 24, FIXED = 12, GROUP_SLOT = 0xff, CONTEXT_UNKNOWN = 0xff,
       CONTEXT_AWAY = 0xfe,
       /* channel switch, secondary channel, bandwidth and extended channel
        * switch elements */
       ANNOUNCEMENT = 5 + 3 + 7 + 6 };

/* IEEE 802.11 status and reason codes. */
enum { STATUS_UNSPECIFIED = 1, STATUS_AUTH_ALGORITHM = 13,
       STATUS_TOO_MANY = 17, STATUS_RATES = 18, STATUS_TRY_LATER = 30,
       STATUS_NEEDS_PROTECTION = 31, STATUS_ELEMENT = 40,
       STATUS_GROUP_CIPHER = 41, STATUS_PAIRWISE_CIPHER = 42, STATUS_AKM = 43,
       STATUS_RSN_VERSION = 44, STATUS_RSN_CAPABILITIES = 45,
       STATUS_MANAGEMENT_CIPHER = 46, STATUS_PMKID = 53, STATUS_SAE_H2E = 126 };
enum { REASON_NOT_VALID = 2, REASON_LEAVING = 3, REASON_INACTIVE = 4,
       REASON_CLASS2 = 6, REASON_CLASS3 = 7 };

enum { KEY_NONE = 0, KEY_WAITS, KEY_SENT };
/* Kept: it begins when the firmware has confirmed a beacon without the counts
 * of the last one. */
enum { MOVE_NONE = 0, MOVE_ANNOUNCE, MOVE_COUNTING, MOVE_KEPT };
enum { QUERY_NONE = 0, QUERY_WAITS, QUERY_SENT };
enum { SA_NONE = 0, SA_ASKING, SA_GONE };
enum { SAY_REQUEST = 1, SAY_RESPONSE = 2, SAY_FAREWELL = 4 }; /* .say, .what */
enum { SPEECH_CLOSE = 0, SPEECH_CHOOSE, SPEECH_SEND };
enum { SAE_COMMIT = 1, SAE_CONFIRM = 2, SAE_FIXED = 6 };
enum { ELEMENT_RSN = 48, ELEMENT_TIMEOUT = 56, ELEMENT_RSNX = 244 };
enum { CATEGORY_SA_QUERY = 8, SA_REQUEST = 0, SA_RESPONSE = 1 };
enum { AKM_PSK = 2, AKM_SAE = 8, MFP_REQUIRED = 0x40, MFP_CAPABLE = 0x80 };
/* Beside the slots in the tokens of aic_ap_on_sent. */
enum { TOKEN_GOODBYE = 0xff, FIRST_IGTK = 4 };

enum {
    K_NONE = 0, K_ADD_IF, K_BEACON, K_START, K_EDCA, K_CHANGE, K_KEY_DELETE,
    K_PEER_DELETE, K_PEER_ADD, K_KEY, K_PORT, K_GROUP_KEY, K_GROUP_KEY_DELETE,
    K_TRAFFIC, K_INFO, K_STOP, K_REMOVE_IF
};
enum { STEP_ADD_IF = 0, STEP_BEACON, STEP_START, STEP_EDCA,
       STEP_DONE = STEP_EDCA + 4 };

static const uint8_t broadcast[AIC_ETH_ALEN] = {0xff, 0xff, 0xff,
                                                0xff, 0xff, 0xff};
static const uint8_t wmm_type[4] = {0x00, 0x50, 0xf2, 0x02};

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint32_t)p[1] << 8));
}

static int same(const uint8_t *a, const uint8_t *b)
{
    return !memcmp(a, b, AIC_ETH_ALEN);
}

/* ------------------------------------------------------------ messages --- */

size_t aic_put_interface(uint8_t *out, size_t capacity,
                         const uint8_t mac[AIC_ETH_ALEN], aic_role role)
{
    if (!out || !mac || capacity < AIC_ADD_IF_SIZE || role > AIC_ROLE_P2P_GO)
        return 0;
    memset(out, 0, AIC_ADD_IF_SIZE);
    out[0] = role >= AIC_ROLE_AP ? 2 : 0;
    memcpy(out + 2, mac, AIC_ETH_ALEN);
    out[8] = role == AIC_ROLE_P2P_CLIENT || role == AIC_ROLE_P2P_GO;
    return AIC_ADD_IF_SIZE;
}

size_t aic_beacon_limit(aic_abi abi)
{
    return abi >= AIC_ABI_PCIE ? AIC_BEACON_MAX_PCIE : AIC_BEACON_MAX;
}

size_t aic_put_beacon(uint8_t *out, size_t capacity, aic_abi abi, uint8_t vif,
                      const uint8_t *beacon, size_t length)
{
    size_t limit;

    if (abi >= AIC_ABI_COUNT)
        return 0;
    limit = aic_beacon_limit(abi);
    if (!out || !beacon || capacity < limit + 4 || vif >= AIC_VIF_COUNT ||
        length < HEADER + FIXED || length > limit)
        return 0;
    memset(out, 0, limit + 4);
    out[0] = vif;
    put16(out + 2, (uint32_t)length);
    memcpy(out + 4, beacon, length);
    return limit + 4;
}

size_t aic_put_ap_start(uint8_t *out, size_t capacity,
                        const aic_ap_start_request *r)
{
    if (!out || !r || capacity < AIC_APM_START_SIZE ||
        r->vif >= AIC_VIF_COUNT || r->width > AIC_WIDTH_80 ||
        r->rate_count > AIC_RATES_MAX ||
        r->tim_offset + AIC_TIM_SIZE > r->beacon_length)
        return 0;
    memset(out, 0, AIC_APM_START_SIZE);
    out[0] = r->rate_count;
    memcpy(out + 1, r->rates, r->rate_count);
    put16(out + 14, r->channel.frequency);
    out[16] = r->channel.band;
    out[17] = r->channel.flags;
    out[18] = (uint8_t)r->channel.max_power;
    put32(out + 20, r->center1);
    out[28] = r->width;
    /* 32: address of the beacon in host memory, not used: see aic_put_beacon */
    put16(out + 36, r->beacon_length);
    put16(out + 38, r->tim_offset);
    put16(out + 40, r->beacon_interval);
    put32(out + 44, r->flags);
    /*
     * EAPOL (0x888e) as it appears in the frame, as in aic_put_connect(). The
     * firmware drops the key messages to a client if this does not match.
     */
    out[48] = 0x88;
    out[49] = 0x8e;
    out[50] = AIC_TIM_SIZE;
    out[51] = r->vif;
    return AIC_APM_START_SIZE;
}

size_t aic_put_ap_stop(uint8_t *out, size_t capacity, uint8_t vif)
{
    return aic_put_remove_if(out, capacity, vif);
}

size_t aic_put_beacon_change(uint8_t *out, size_t capacity, uint8_t vif,
                             uint16_t length, uint16_t tim_offset,
                             const uint8_t csa_offsets[AIC_CSA_COUNTERS])
{
    if (!out || capacity < AIC_BEACON_CHANGE_SIZE || vif >= AIC_VIF_COUNT ||
        tim_offset + AIC_TIM_SIZE > length)
        return 0;
    if (csa_offsets && (csa_offsets[0] >= length || csa_offsets[1] >= length ||
                        (csa_offsets[1] && !csa_offsets[0])))
        return 0;
    memset(out, 0, AIC_BEACON_CHANGE_SIZE);
    put16(out + 4, length);
    put16(out + 6, tim_offset);
    out[8] = AIC_TIM_SIZE;
    out[9] = vif;
    if (csa_offsets)
        memcpy(out + 10, csa_offsets, AIC_CSA_COUNTERS);
    return AIC_BEACON_CHANGE_SIZE;
}

size_t aic_put_edca(uint8_t *out, size_t capacity, uint8_t vif, uint8_t queue,
                    uint8_t aifs, uint8_t cwmin, uint8_t cwmax, uint16_t txop)
{
    if (!out || capacity < AIC_EDCA_SIZE || vif >= AIC_VIF_COUNT ||
        queue > AIC_AC_VO || aifs > 15 || cwmin > cwmax || cwmax > 15)
        return 0;
    memset(out, 0, AIC_EDCA_SIZE);
    put32(out, aifs | ((uint32_t)cwmin << 4) | ((uint32_t)cwmax << 8) |
                   ((uint32_t)txop << 12));
    out[5] = queue;
    out[6] = vif;
    return AIC_EDCA_SIZE;
}

size_t aic_put_peer_add(uint8_t *out, size_t capacity,
                        const aic_peer_request *r)
{
    if (!out || !r || capacity < AIC_STA_ADD_SIZE ||
        r->vif >= AIC_VIF_COUNT || r->rate_count > AIC_RATES_MAX ||
        r->max_service_period > 3)
        return 0;
    memset(out, 0, AIC_STA_ADD_SIZE);
    memcpy(out, r->mac, AIC_ETH_ALEN);
    out[6] = r->rate_count;
    memcpy(out + 7, r->rates, r->rate_count);
    if (r->flags & AIC_PEER_HT) {
        /* The element is packed, the message is not. */
        memcpy(out + 20, r->ht, 19);
        memcpy(out + 40, r->ht + 19, 2);
        memcpy(out + 44, r->ht + 21, 4);
        out[48] = r->ht[25];
    }
    if (r->flags & AIC_PEER_VHT)
        memcpy(out + 52, r->vht, AIC_VHT_CAP_SIZE);
    put32(out + 120, r->flags);
    put16(out + 124, r->aid);
    out[126] = r->uapsd_queues;
    out[127] = (uint8_t)(r->max_service_period * 2);
    if (r->flags & AIC_PEER_OPMODE)
        out[128] = r->opmode;
    out[129] = r->vif;
    return AIC_STA_ADD_SIZE;
}

size_t aic_put_peer_delete(uint8_t *out, size_t capacity, uint8_t station)
{
    if (!out || capacity < 2 || station >= AIC_STATION_MAX)
        return 0;
    out[0] = station;
    out[1] = 0; /* not a direct link */
    return 2;
}

int aic_get_ap_start(const uint8_t *in, size_t length, uint8_t *status,
                     uint8_t *context, uint8_t *group_station)
{
    if (!in || !status || !context || !group_station || length < 4 ||
        (!in[0] && (in[2] >= AIC_CONTEXT_MAX || in[3] >= AIC_STATION_MAX)))
        return 0;
    *status = in[0];
    *context = in[2];
    *group_station = in[3];
    return 1;
}

int aic_get_peer_add(const uint8_t *in, size_t length, uint8_t *status,
                     uint8_t *station, uint8_t *asleep)
{
    if (!in || !status || !station || !asleep || length < 3 ||
        (!in[1] && in[0] >= AIC_STATION_MAX))
        return 0;
    *station = in[0];
    *status = in[1];
    *asleep = in[2] ? 1 : 0;
    return 1;
}

int aic_get_peer_lost(const uint8_t *in, size_t length, uint8_t *vif,
                      uint8_t *station)
{
    if (!in || !vif || !station || length < 8 || in[0] >= AIC_STATION_MAX ||
        in[1] >= AIC_VIF_COUNT)
        return 0;
    *station = in[0];
    *vif = in[1];
    return 1;
}

/* ------------------------------------------------------------- channel --- */

uint16_t aic_channel_center(uint16_t frequency, uint8_t width)
{
    static const uint16_t first[] = {5180, 5500, 5745};
    static const uint16_t last[] = {5320, 5720, 5805};
    uint32_t span, i;

    if (width == AIC_WIDTH_20)
        return frequency;
    if (width > AIC_WIDTH_80)
        return 0;
    span = width == AIC_WIDTH_40 ? 40 : 80;
    for (i = 0; i < 3; i++) {
        if (frequency >= first[i] && frequency <= last[i] &&
            (frequency - first[i]) % 20 == 0)
            return (uint16_t)(first[i] - 10 + span / 2 +
                              (frequency - first[i]) / span * span);
    }
    return 0;
}

static uint8_t channel_number(uint16_t frequency)
{
    if (frequency == 2484)
        return 14;
    return (uint8_t)(frequency < 3000 ? (frequency - 2407) / 5
                                      : (frequency - 5000) / 5);
}

static int usable(const aic_channel *table, size_t count, uint16_t center,
                  uint8_t width)
{
    uint32_t low = center - (width == AIC_WIDTH_80 ? 30u :
                             width == AIC_WIDTH_40 ? 10u : 0u);
    uint32_t parts = 1u << width, i;
    size_t j;

    for (i = 0; i < parts; i++) {
        for (j = 0; j < count; j++) {
            if (table[j].frequency == low + 20 * i)
                break;
        }
        if (j == count || table[j].flags)
            return 0;
    }
    return 1;
}

int aic_ap_choose(const aic_channel *table, size_t count, uint16_t frequency,
                  uint8_t max_width, const aic_ap_channel *link,
                  int other_channel, aic_ap_channel *result)
{
    size_t i;
    int width;

    if (!table || !result || max_width > AIC_WIDTH_80)
        return AIC_AP_E_PARAMETER;
    for (i = 0; i < count && table[i].frequency != frequency; i++)
        ;
    if (i == count || table[i].flags)
        return AIC_AP_E_PARAMETER;
    result->channel = table[i];
    if (link && link->channel.frequency == frequency) {
        /* The same primary channel: the same width too, or two contexts
         * would share the radio. */
        if (link->width > max_width ||
            !usable(table, count, link->center1, link->width))
            return other_channel ? AIC_AP_E_PARAMETER : AIC_AP_E_STATE;
        result->width = link->width;
        result->center1 = link->center1;
        return AIC_AP_OK;
    }
    if (link && !other_channel)
        return AIC_AP_E_STATE;
    for (width = max_width; width >= 0; width--) {
        uint16_t center = aic_channel_center(frequency, (uint8_t)width);

        if (center && usable(table, count, center, (uint8_t)width)) {
            result->width = (uint8_t)width;
            result->center1 = center;
            return AIC_AP_OK;
        }
    }
    return AIC_AP_E_PARAMETER;
}

/* -------------------------------------------------------------- frames --- */

typedef struct {
    uint8_t *data;
    size_t used, capacity;
    int bad;
} writer;

static void put(writer *w, const void *data, size_t length)
{
    if (w->bad || length > w->capacity - w->used) {
        w->bad = 1;
        return;
    }
    if (length)
        memcpy(w->data + w->used, data, length);
    w->used += length;
}

static void put_byte(writer *w, uint32_t value)
{
    uint8_t byte = (uint8_t)value;

    put(w, &byte, 1);
}

static void put_element(writer *w, uint8_t id, const void *data, size_t length)
{
    put_byte(w, id);
    put_byte(w, (uint32_t)length);
    put(w, data, length);
}

static void begin(aic_ap *ap, writer *w, uint8_t *out, size_t capacity,
                  uint8_t type, const uint8_t *destination)
{
    static const uint8_t zero[4] = {0};

    w->data = out;
    w->used = 0;
    w->capacity = capacity;
    w->bad = 0;
    put_byte(w, type);
    put(w, zero, 3); /* the firmware sets duration and sequence number */
    put(w, destination, AIC_ETH_ALEN);
    put(w, ap->config.mac, AIC_ETH_ALEN);
    put(w, ap->config.mac, AIC_ETH_ALEN);
    put(w, zero, 2);
}

static int is_2g4(const aic_ap *ap)
{
    return ap->config.channel.channel.band == AIC_BAND_2G4;
}

static size_t own_rates(const aic_ap *ap, uint8_t rates[AIC_RATES_MAX])
{
    static const uint8_t cck[AIC_RATES_MAX] = {0x82, 0x84, 0x8b, 0x96,
                                               0x0c, 0x12, 0x18, 0x24,
                                               0x30, 0x48, 0x60, 0x6c};
    static const uint8_t ofdm[8] = {0x8c, 0x12, 0x98, 0x24,
                                    0xb0, 0x48, 0x60, 0x6c};

    if (is_2g4(ap) && ap->config.allow_cck) {
        memcpy(rates, cck, sizeof(cck));
        return sizeof(cck);
    }
    memcpy(rates, ofdm, sizeof(ofdm));
    return sizeof(ofdm);
}

/* A rate of 802.11a/g, not of 802.11b (1, 2, 5.5, 11 and 22 Mbit/s). */
static int is_ofdm(uint8_t rate)
{
    rate &= 0x7f;
    return rate >= 12 && rate != 22 && rate != 44;
}

static void put_rates(const aic_ap *ap, writer *w, int extended)
{
    uint8_t rates[AIC_RATES_MAX];
    size_t count = own_rates(ap, rates);

    if (!extended)
        put_element(w, 1, rates, 8);
    else if (count > 8)
        put_element(w, 50, rates + 8, count - 8);
}

static uint16_t own_capability(const aic_ap *ap)
{
    uint32_t value = 0x0001; /* ESS */

    if (ap->config.protect)
        value |= 0x0010;
    if (is_2g4(ap)) {
        if (ap->config.allow_cck)
            value |= 0x0020; /* short preamble */
        if (!ap->long_slot)
            value |= 0x0400;
    }
    return (uint16_t)value;
}

static uint16_t own_ht_info(const aic_ap *ap)
{
    uint32_t info = ap->config.capabilities.ht_info;

    if (ap->config.channel.width == AIC_WIDTH_20)
        info &= ~0x0042u; /* 40 MHz and its short guard interval */
    return (uint16_t)info;
}

/* Whether the other half of the 40 MHz pair is above the primary channel. */
static int is_above(const aic_ap_channel *channel)
{
    return aic_channel_center(channel->channel.frequency, AIC_WIDTH_40) >
           channel->channel.frequency;
}

static void put_ht(const aic_ap *ap, writer *w)
{
    const aic_capabilities *c = &ap->config.capabilities;
    const aic_ap_channel *channel = &ap->config.channel;
    uint8_t p[AIC_HT_CAP_SIZE];

    if (!(ap->config.modes & AIC_MODE_HT))
        return;
    memset(p, 0, sizeof(p));
    put16(p, own_ht_info(ap));
    p[2] = c->ht_ampdu;
    memcpy(p + 3, c->ht_mcs, 16);
    put_element(w, 45, p, AIC_HT_CAP_SIZE);
    memset(p, 0, sizeof(p));
    p[0] = channel_number(channel->channel.frequency);
    if (channel->width != AIC_WIDTH_20) {
        /* Where the other half of the 40 MHz pair is. */
        p[1] = is_above(channel) ? 1 : 3;
        p[1] |= 4;
    }
    if (ap->non_ht)
        p[2] = 3; /* mixed mode: protect HT transmissions */
    put_element(w, 61, p, 22);
}

/* Extended capabilities: what the caller's elements say, which have been
 * checked, and that this access point announces a switch with element 60. */
static void put_capabilities(writer *w, const uint8_t *ies, size_t left)
{
    static const uint8_t none[3] = {127, 1, 0};
    const uint8_t *e = none;
    size_t length;

    for (; left; ies += length, left -= length) {
        length = 2 + (size_t)ies[1];
        if (ies[0] == 127 && ies[1]) {
            e = ies;
            break;
        }
    }
    put(w, e, 2);
    put_byte(w, e[2] | 0x04u); /* extended channel switching */
    put(w, e + 3, e[1] - (size_t)1);
}

static void put_vht(const aic_ap *ap, writer *w)
{
    const aic_capabilities *c = &ap->config.capabilities;
    const aic_ap_channel *channel = &ap->config.channel;
    uint8_t p[AIC_VHT_CAP_SIZE];

    if (!(ap->config.modes & AIC_MODE_VHT) || is_2g4(ap))
        return;
    memset(p, 0, sizeof(p));
    put32(p, c->vht_info);
    put16(p + 4, c->vht_rx_map);
    put16(p + 6, c->vht_rx_rate);
    put16(p + 8, c->vht_tx_map);
    put16(p + 10, c->vht_tx_rate);
    put_element(w, 191, p, AIC_VHT_CAP_SIZE);
    memset(p, 0, sizeof(p));
    if (channel->width == AIC_WIDTH_80) {
        p[0] = 1;
        p[1] = channel_number(channel->center1);
    }
    put16(p + 3, 0xfffc); /* one stream, MCS 0-7 */
    put_element(w, 192, p, 5);
}

static void put_wmm(writer *w)
{
    /* What a station uses: the defaults of the WMM specification. No
     * automatic delivery is offered, bit 7 of the seventh byte. */
    static const uint8_t body[24] = {
        0x00, 0x50, 0xf2, 0x02, 0x01, 0x01, 0x00, 0x00,
        0x03, 0xa4, 0x00, 0x00, 0x27, 0xa4, 0x00, 0x00,
        0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00};

    put_element(w, 221, body, sizeof(body));
}

/* The global operating classes, IEEE 802.11-2020 table E-4. */
static uint8_t operating_class(const aic_ap_channel *channel)
{
    const uint16_t frequency = channel->channel.frequency;
    uint32_t value;

    if (frequency < 3000) /* always 20 MHz, see aic_channel_center */
        return frequency == 2484 ? 82 : 81;
    if (channel->width == AIC_WIDTH_80)
        return 128;
    if (channel->width == AIC_WIDTH_40)
        /* The next number stands for the second half below. */
        value = frequency < 5250   ? 116
                : frequency < 5490 ? 119
                : frequency < 5735 ? 122
                                   : 126;
    else
        value = frequency < 5250    ? 115
                : frequency < 5490  ? 118
                : frequency < 5735  ? 121
                : frequency <= 5805 ? 124
                                    : 125;
    return (uint8_t)(value + (channel->width == AIC_WIDTH_40 &&
                              !is_above(channel)));
}

/* Element 37 names a channel without its band. A station that has to change
 * the band can follow only this one. The firmware takes the target from
 * element 37 and looks at this one without it. */
static void put_extended_announcement(aic_ap *ap, writer *w)
{
    const aic_ap_channel *to = &ap->move.target;
    uint8_t p[4];

    p[0] = 0; /* stations may go on transmitting */
    p[1] = operating_class(to);
    p[2] = channel_number(to->channel.frequency);
    p[3] = ap->move.count;
    put_element(w, 60, p, 4);
    ap->move.offsets[1] = (uint8_t)(w->used - 1);
}

/* The firmware reads the target from these elements as well: without element
 * 62 it takes a 40 MHz target for 20 MHz. */
static void put_announcement(aic_ap *ap, writer *w)
{
    const aic_ap_channel *to = &ap->move.target;
    uint8_t p[5];

    p[0] = 0; /* stations may go on transmitting */
    p[1] = channel_number(to->channel.frequency);
    p[2] = ap->move.count;
    put_element(w, 37, p, 3);
    ap->move.offsets[0] = (uint8_t)(w->used - 1);
    if (to->width == AIC_WIDTH_20)
        return;
    p[0] = is_above(to) ? 1 : 3;
    put_element(w, 62, p, 1);
    if (to->width == AIC_WIDTH_40)
        return;
    p[0] = 194; /* wide bandwidth channel switch */
    p[1] = 3;
    p[2] = 1;
    p[3] = channel_number(to->center1);
    p[4] = 0;
    put_element(w, 196, p, 5);
}

/* Not the elements that put_body writes itself. On a plain access point none
 * of Wi-Fi Direct (WSC, P2P, Wi-Fi Display) either: it is no group owner, so
 * nothing on the air may say so. */
static int wanted_extra(const aic_ap *ap, const uint8_t *e)
{
    static const uint8_t taken[] = {0, 1, 3, 5, 37, 42, 45, 48, 50, 60, 61, 62,
                                    127, 191, 192, 196};
    static const uint8_t direct[3][4] = {{0x00, 0x50, 0xf2, 0x04},
                                         {0x50, 0x6f, 0x9a, 0x09},
                                         {0x50, 0x6f, 0x9a, 0x0a}};
    size_t i;

    for (i = 0; i < sizeof(taken); i++) {
        if (e[0] == taken[i])
            return 0;
    }
    if (e[0] == ELEMENT_RSNX && ap->config.protect >= AIC_AP_TRANSITION)
        return 0;
    if (e[0] != 221 || e[1] < 4)
        return 1;
    if (!memcmp(e + 2, wmm_type, 4))
        return 0;
    for (i = 0; !ap->config.group_owner && i < 3; i++) {
        if (!memcmp(e + 2, direct[i], 4))
            return 0;
    }
    return 1;
}

/* aic_ap_set_ies has checked the lengths. */
static void put_extra(const aic_ap *ap, writer *w, int probe)
{
    const uint8_t *e = ap->ies[probe];
    size_t left = ap->ies_length[probe], length;

    /* put_body has written the extended capabilities among its own. */
    for (; left; e += length, left -= length) {
        length = 2 + (size_t)e[1];
        if (wanted_extra(ap, e))
            put(w, e, length);
    }
}

/* CCMP for all; the pre-shared key, SAE or both. The cipher of management
 * frames to everybody is left out, since BIP-CMAC-128 is the default. */
static void put_rsn(const aic_ap *ap, writer *w)
{
    static const uint8_t start[12] = {1, 0, 0, 0x0f, 0xac, 4,
                                      1, 0, 0, 0x0f, 0xac, 4};
    static const uint8_t suite[3] = {0, 0x0f, 0xac};
    const uint8_t mode = ap->config.protect;
    const int psk = mode != AIC_AP_WPA3, sae = mode >= AIC_AP_TRANSITION;
    uint8_t p[24];
    size_t used = sizeof(start);

    memcpy(p, start, sizeof(start));
    put16(p + used, (uint32_t)psk + (uint32_t)sae);
    used += 2;
    if (psk) {
        memcpy(p + used, suite, sizeof(suite));
        p[used + 3] = AKM_PSK;
        used += 4;
    }
    if (sae) {
        memcpy(p + used, suite, sizeof(suite));
        p[used + 3] = AKM_SAE;
        used += 4;
    }
    put16(p + used, !sae ? 0u : psk ? MFP_CAPABLE
                                    : MFP_CAPABLE | MFP_REQUIRED);
    put_element(w, ELEMENT_RSN, p, used + 2);
}

static int announces(const aic_ap *ap)
{
    return ap->move.state == MOVE_ANNOUNCE || ap->move.state == MOVE_COUNTING;
}

/* The body of a beacon or probe response from the timestamp on. Returns the
 * offset of the TIM, 0 without one. */
static size_t put_body(aic_ap *ap, writer *w, int probe)
{
    static const uint8_t rsnx[1] = {0x20}; /* SAE hash to element */
    const aic_ap_config *c = &ap->config;
    uint8_t p[12];
    size_t tim = 0;

    memset(p, 0, 8);
    put16(p + 8, c->beacon_interval);
    put16(p + 10, own_capability(ap));
    put(w, p, 12);
    put_element(w, 0, c->ssid.bytes, c->hidden && !probe ? 0 : c->ssid.length);
    put_rates(ap, w, 0);
    if (is_2g4(ap)) {
        p[0] = channel_number(c->channel.channel.frequency);
        put_element(w, 3, p, 1);
    }
    if (!probe) {
        tim = w->used;
        memset(p, 0, 4);
        p[1] = c->dtim_period;
        put_element(w, 5, p, 4);
        if (announces(ap))
            put_announcement(ap, w);
    }
    if (is_2g4(ap)) {
        p[0] = ap->non_erp ? 3 : 0;
        put_element(w, 42, p, 1);
    }
    put_rates(ap, w, 1);
    if (c->protect)
        put_rsn(ap, w);
    if (!probe && announces(ap))
        put_extended_announcement(ap, w);
    put_ht(ap, w);
    put_capabilities(w, ap->ies[probe], ap->ies_length[probe]);
    put_vht(ap, w);
    if (c->protect >= AIC_AP_TRANSITION)
        put_element(w, ELEMENT_RSNX, rsnx, sizeof(rsnx));
    put_wmm(w);
    put_extra(ap, w, probe);
    return tim;
}

/* 0 when it does not fit. */
static int build_beacon(aic_ap *ap)
{
    writer w;
    size_t tim;

    begin(ap, &w, ap->beacon, aic_beacon_limit(ap->config.abi), 0x80,
          broadcast);
    tim = put_body(ap, &w, 0);
    if (w.bad)
        return 0;
    ap->beacon_length = (uint16_t)w.used;
    ap->tim_offset = (uint16_t)tim;
    return 1;
}

/* The template of now, and room for the announcement of a channel switch. */
static int beacon_fits(aic_ap *ap)
{
    writer w;

    begin(ap, &w, ap->scratch,
          aic_beacon_limit(ap->config.abi) -
              (announces(ap) ? 0u : (size_t)ANNOUNCEMENT),
          0x80, broadcast);
    put_body(ap, &w, 0);
    return !w.bad;
}

static int send_frame(aic_ap *ap, uint8_t station, uint32_t token,
                      int robust, const uint8_t *data, size_t length)
{
    aic_ap_frame frame;

    frame.vif = ap->vif;
    frame.station = station;
    frame.no_cck = is_2g4(ap) && !ap->config.allow_cck;
    frame.robust = robust != 0;
    frame.token = token;
    frame.frame = data;
    frame.length = length;
    return ap->ops->send_frame(ap->owner, &frame);
}

static int send_reason(aic_ap *ap, const uint8_t *mac, uint8_t station,
                       uint16_t reason, uint32_t token, int robust)
{
    writer w;
    uint8_t p[2];

    begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0xc0, mac);
    put16(p, reason ? reason : REASON_LEAVING); /* 0 is reserved */
    put(&w, p, 2);
    return send_frame(ap, station, token, robust, w.data, w.used);
}

static void put_answer(aic_ap *ap, writer *w, uint16_t status, uint16_t aid)
{
    uint8_t p[6];

    put16(p, own_capability(ap));
    put16(p + 2, status);
    put16(p + 4, status ? 0 : aid | 0xc000u);
    put(w, p, 6);
    put_rates(ap, w, 0);
    put_rates(ap, w, 1);
}

static void build_response(aic_ap *ap, aic_ap_station *s, uint16_t status,
                           const uint8_t *ies, size_t length)
{
    writer w;
    size_t size;

    begin(ap, &w, s->response, sizeof(s->response),
          s->reassociation ? 0x30 : 0x10, s->request.mac);
    put_answer(ap, &w, status, s->request.aid);
    if (!status) {
        if (s->request.flags & AIC_PEER_HT)
            put_ht(ap, &w);
        put_capabilities(&w, ies, length);
        if (s->request.flags & AIC_PEER_HT)
            put_vht(ap, &w);
        if (s->request.flags & AIC_PEER_QOS)
            put_wmm(&w);
    }
    /* The rest of the caller's elements; aic_ap_associate has checked them. */
    for (; length; ies += size, length -= size) {
        size = 2 + (size_t)ies[1];
        if (status || ies[0] != 127)
            put(&w, ies, size);
    }
    /* It is shorter than a beacon, and the buffer has AIC_AP_IES more. */
    s->response_length = (uint16_t)w.used;
}

/* The next element, or NULL at the end; *bad when the rest is malformed. */
static const uint8_t *next_element(const uint8_t **p, size_t *left, int *bad)
{
    const uint8_t *e = *p;

    if (!*left)
        return NULL;
    if (*left < 2 || e[1] > *left - 2) {
        *bad = 1;
        return NULL;
    }
    *p += 2 + e[1];
    *left -= 2 + (size_t)e[1];
    return e;
}

static int well_formed(const uint8_t *ies, size_t length)
{
    int bad = 0;

    while (next_element(&ies, &length, &bad))
        ;
    return !bad;
}

/* ------------------------------------------------------------ for a log --- */

static void hide_wsc(uint8_t *p, size_t length)
{
    while (length >= 4) {
        uint32_t id = (uint32_t)p[0] << 8 | p[1];
        size_t size = (size_t)p[2] << 8 | p[3];

        if (size > length - 4)
            break;
        /* device name, address, serial number, SSID, UUIDs */
        if (id == 0x1011 || id == 0x1020 || id == 0x1042 || id == 0x1045 ||
            id == 0x1047 || id == 0x1048)
            memset(p + 4, 'x', size);
        p += 4 + size;
        length -= 4 + size;
    }
    memset(p, 'x', length); /* cut off */
}

static void hide_p2p(uint8_t *p, size_t length)
{
    while (length >= 3) {
        size_t size = get16(p + 1), named;

        if (size > length - 3)
            break;
        switch (p[0]) {
        case 3:  /* device ID */
        case 7:  /* group BSSID */
        case 9:  /* interface address */
        case 14: /* clients */
        case 15: /* group ID: address and SSID */
            memset(p + 3, 'x', size);
            break;
        case 13: /* address, methods, type, secondary types, name */
            memset(p + 3, 'x', size < AIC_ETH_ALEN ? size : AIC_ETH_ALEN);
            named = size < 17 ? size : 17 + 8 * (size_t)p[3 + 16] + 4;
            if (named < size)
                memset(p + 3 + named, 'x', size - named);
            break;
        default:
            break;
        }
        p += 3 + size;
        length -= 3 + size;
    }
    memset(p, 'x', length); /* goes on in the next element */
}

/* Wherever else a name or the end of an address may be. */
static void hide_text(uint8_t *p, size_t length, const uint8_t *text,
                      size_t size)
{
    size_t i;

    for (i = 0; size >= 3 && i + size <= length; i++) {
        if (!memcmp(p + i, text, size))
            memset(p + i, 'x', size);
    }
}

void aic_ap_hide_names(uint8_t *frame, size_t length)
{
    static const uint8_t wsc[4] = {0x00, 0x50, 0xf2, 0x04};
    static const uint8_t p2p[4] = {0x50, 0x6f, 0x9a, 0x09};
    uint8_t ssid[AIC_SSID_MAX] = {0}, tail[3], *e;
    size_t left, size, ssid_length = 0;

    if (!frame || length < HEADER + FIXED)
        return;
    memcpy(tail, frame + 10 + 3, sizeof(tail));
    if (!(frame[4] & 1))
        memset(frame + 4, 0, AIC_ETH_ALEN);
    memset(frame + 10, 0, (size_t)2 * AIC_ETH_ALEN);
    e = frame + HEADER + FIXED;
    left = length - HEADER - FIXED;
    while (left >= 2 && e[1] <= left - 2) {
        size = e[1];
        if (!e[0]) {
            if (!ssid_length && size <= sizeof(ssid)) {
                ssid_length = size;
                memcpy(ssid, e + 2, size);
            }
            memset(e + 2, 'x', size);
        } else if (e[0] == 221) {
            if (size >= 4 && !memcmp(e + 2, wsc, 4))
                hide_wsc(e + 6, size - 4);
            else if (size >= 4 && !memcmp(e + 2, p2p, 4))
                hide_p2p(e + 6, size - 4);
            hide_text(e + 2, size, tail, sizeof(tail));
            hide_text(e + 2, size, ssid, ssid_length);
        }
        e += 2 + size;
        left -= 2 + size;
    }
    memset(e, 'x', left);
}

/* Reports what is on the air when it has changed. Nothing in scratch may be
 * needed any more. */
static void show(aic_ap *ap, int which)
{
    static const uint8_t nobody[AIC_ETH_ALEN] = {0};
    const uint8_t *frame = ap->beacon;
    size_t length = ap->beacon_length, i;
    uint32_t sum = 2166136261u; /* FNV-1a */
    writer w;

    if (!ap->ops->on_air)
        return;
    if (which == AIC_AP_PROBE_IES) {
        begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0x50, nobody);
        put_body(ap, &w, 1);
        if (w.bad)
            return;
        length = w.used;
    } else {
        memcpy(ap->scratch, frame, length);
    }
    for (i = 0; i < length; i++)
        sum = (sum ^ ap->scratch[i]) * 16777619u;
    if (sum == ap->shown[which])
        return;
    ap->shown[which] = sum;
    aic_ap_hide_names(ap->scratch, length);
    ap->ops->on_air(ap->owner, which, ap->scratch, length);
}

/* ------------------------------------------------------------ stations --- */

const aic_ap_station *aic_ap_find(const aic_ap *ap,
                                  const uint8_t mac[AIC_ETH_ALEN])
{
    size_t i;

    for (i = 0; i < AIC_AP_STATIONS; i++) {
        if (ap->stations[i].state != AIC_PEER_FREE &&
            same(ap->stations[i].request.mac, mac))
            return &ap->stations[i];
    }
    return NULL;
}

static uint32_t slot_of(const aic_ap *ap, const aic_ap_station *s)
{
    return (uint32_t)(s - ap->stations);
}

static aic_ap_station *lookup(aic_ap *ap, const uint8_t *mac)
{
    const aic_ap_station *s = aic_ap_find(ap, mac);

    return s ? &ap->stations[slot_of(ap, s)] : NULL;
}

static aic_ap_station *by_index(aic_ap *ap, uint8_t index)
{
    size_t i;

    for (i = 0; i < AIC_AP_STATIONS; i++) {
        if (ap->stations[i].known && ap->stations[i].index == index)
            return &ap->stations[i];
    }
    return NULL;
}

static void wait_until(aic_ap *ap, aic_ap_station *s, uint32_t delay)
{
    s->armed = 1;
    s->deadline = ap->ops->now(ap->owner) + delay;
}

static int expired(uint32_t now, uint32_t at)
{
    return now - at < 0x80000000u;
}

/* The firmware can encrypt management frames to this station. */
static int encrypts(const aic_ap_station *s)
{
    return (s->request.flags & AIC_PEER_MFP) && s->known && s->keyed;
}

/* Its management frames count only when they were encrypted. */
static int shielded(const aic_ap_station *s)
{
    return s->state == AIC_PEER_JOINED && encrypts(s);
}

/* The firmware has a key to sign management frames to everybody. */
static int signs(const aic_ap *ap)
{
    size_t i;

    for (i = FIRST_IGTK; i < AIC_AP_GROUP_KEYS; i++) {
        if (ap->group_keys[i].valid)
            return 1;
    }
    return 0;
}

/* tell: nobody else ends it. */
static void end_sae(aic_ap *ap, aic_ap_station *s, int tell)
{
    if (!s->sae.open)
        return;
    memset(&s->sae, 0, sizeof(s->sae));
    if (tell && ap->ops->sae_ended)
        ap->ops->sae_ended(ap->owner, s->request.mac);
}

/* Whatever is still due for the station is not said any more. */
static void stop_speech(aic_ap *ap, aic_ap_station *s)
{
    s->say = 0;
    if (ap->speech.slot == slot_of(ap, s) + 1)
        memset(&ap->speech, 0, sizeof(ap->speech));
}

/* An address keeps its slot while the firmware knows it. */
static void release_slot(aic_ap *ap, aic_ap_station *s)
{
    uint8_t token = s->token;

    end_sae(ap, s, 1);
    stop_speech(ap, s);
    if (s->known || (ap->active.kind == K_PEER_ADD &&
                     ap->active.slot == slot_of(ap, s))) {
        s->state = AIC_PEER_LEAVING;
        s->remove = 1;
        return;
    }
    memset(s, 0, sizeof(*s));
    s->token = token; /* results of old frames stay recognisable */
}

/* The stations decide how others have to be protected. */
static void refresh_protection(aic_ap *ap)
{
    uint8_t non_erp = 0, non_ht = 0, long_slot = 0;
    size_t i;

    for (i = 0; i < AIC_AP_STATIONS; i++) {
        const aic_ap_station *s = &ap->stations[i];
        uint8_t j, ofdm = 0;

        if (!s->announced)
            continue;
        for (j = 0; j < s->request.rate_count; j++) {
            if (is_ofdm(s->request.rates[j]))
                ofdm = 1;
        }
        if (is_2g4(ap) && !ofdm)
            non_erp = 1;
        if (is_2g4(ap) && !(s->capability & 0x0400))
            long_slot = 1;
        if (!(s->request.flags & AIC_PEER_HT))
            non_ht = 1;
    }
    if (non_erp == ap->non_erp && non_ht == ap->non_ht &&
        long_slot == ap->long_slot)
        return;
    ap->non_erp = non_erp;
    ap->non_ht = non_ht;
    ap->long_slot = long_slot;
    /* A new template would restart the count of a channel switch, which ends
     * with a new template anyway. */
    if (ap->state == AIC_AP_RUNNING && !ap->move.state)
        ap->beacon_due = 2;
}

static void report_peer(aic_ap *ap, aic_ap_station *s, int present)
{
    aic_ap_peer peer;

    if (s->announced == present)
        return;
    s->announced = (uint8_t)present;
    memset(&peer, 0, sizeof(peer));
    peer.station = s->index;
    peer.mac = s->request.mac;
    peer.qos = (s->request.flags & AIC_PEER_QOS) != 0;
    peer.asleep = s->sleep.asleep;
    if (ap->ops->peer)
        ap->ops->peer(ap->owner, &peer, present);
    refresh_protection(ap);
}

static void report_association(aic_ap *ap, aic_ap_station *s, int ok)
{
    aic_ap_association a;

    if (!ap->ops->association_done)
        return;
    memset(&a, 0, sizeof(a));
    a.mac = s->request.mac;
    a.ok = (uint8_t)ok;
    a.status = s->refused;
    a.reassociation = s->reassociation;
    a.station = s->known ? s->index : (uint8_t)AIC_STA_NONE;
    a.qos = (s->request.flags & AIC_PEER_QOS) != 0;
    a.ht = (s->request.flags & AIC_PEER_HT) != 0;
    a.vht = (s->request.flags & AIC_PEER_VHT) != 0;
    if (s->state == AIC_PEER_ANSWERED) {
        a.response = s->response;
        a.response_length = s->response_length;
    }
    a.beacon = ap->beacon + HEADER;
    a.beacon_length = ap->beacon_length - (size_t)HEADER;
    a.sae = s->by_sae;
    a.mfp = (s->request.flags & AIC_PEER_MFP) != 0;
    ap->ops->association_done(ap->owner, &a);
}

static void report_key(aic_ap *ap, const uint8_t *mac, uint8_t index, int ok)
{
    if (ap->ops->key_done)
        ap->ops->key_done(ap->owner, mac, index, ok);
}

/* A confirmation that comes after this is not reported again. */
static void end_query(aic_ap *ap, const aic_station_info *info)
{
    ap->query.state = QUERY_NONE;
    if (ap->ops->station_info)
        ap->ops->station_info(ap->owner, ap->query.station, info);
}

/* Ends everything that is owed for a station, whatever its state. The slot
 * stays; a known station is marked for removal from the firmware. */
static void detach(aic_ap *ap, aic_ap_station *s, uint16_t reason, int local)
{
    uint8_t told[2];

    if (s->key_state)
        report_key(ap, s->request.mac, 0, 0);
    s->key_state = KEY_NONE; /* its confirmation is not reported again */
    memset(s->key, 0, sizeof(s->key));
    if (s->state == AIC_PEER_ADDING || s->state == AIC_PEER_ANSWERED)
        report_association(ap, s, 0);
    if (s->left_owed) {
        s->left_owed = 0;
        if (ap->ops->left)
            ap->ops->left(ap->owner, s->request.mac, reason, local);
    }
    /* Before the index becomes invalid for the caller. */
    if (ap->query.state && s->announced && ap->query.station == s->index)
        end_query(ap, NULL);
    report_peer(ap, s, 0);
    s->port = s->port_set = 0;
    stop_speech(ap, s);
    s->armed = 0;
    s->unheard = 0;
    s->by_sae = s->proven = 0;
    memset(&s->sa_query, 0, sizeof(s->sa_query));
    s->token++;
    /* What the firmware shows in the beacon has to be taken back later. */
    memcpy(told, s->sleep.told, sizeof(told));
    memset(&s->sleep, 0, sizeof(s->sleep));
    memcpy(s->sleep.told, told, sizeof(told));
    if (s->known)
        s->remove = 1;
}

static uint32_t new_token(aic_ap *ap, aic_ap_station *s)
{
    s->token++;
    return (slot_of(ap, s) + 1) | ((uint32_t)s->token << 8);
}

/* The station knows that it has left, or nobody waits for that any longer. */
static void end_farewell(aic_ap *ap, aic_ap_station *s)
{
    if (!s->armed)
        return;
    s->armed = 0;
    release_slot(ap, s);
}

/*
 * The firmware sends a management frame at once, also to a station that dozes:
 * it holds back data frames only, and it does not tell us who dozes. So a
 * farewell without an acknowledgement is repeated, and in the meantime the
 * beacon says that a frame waits for the station. That wakes it. If it asks for
 * the frame, a traffic request comes.
 */
static void farewell_unheard(aic_ap *ap, aic_ap_station *s)
{
    uint32_t now = ap->ops->now(ap->owner);

    if (expired(now, s->farewell_end)) {
        end_farewell(ap, s);
        return;
    }
    s->unheard = 1;
    s->sleep.asleep = 1;
    s->sleep.waiting[0] = 1;
    s->deadline = s->farewell_end - now > AIC_AP_FAREWELL_AGAIN_MS
                      ? now + AIC_AP_FAREWELL_AGAIN_MS
                      : s->farewell_end;
}

/* Two beacons more than the station may miss: one until the firmware shows that
 * a frame waits, one for the answer. */
static uint32_t farewell_time(const aic_ap *ap, const aic_ap_station *s)
{
    uint32_t units = ((uint32_t)s->listen_interval + 2) *
                     ap->config.beacon_interval; /* of 1024 us; it fits */
    uint32_t time;

    if (units >= AIC_AP_FAREWELL_MAX_MS)
        return AIC_AP_FAREWELL_MAX_MS;
    time = units * 1024 / 1000;
    if (time > AIC_AP_FAREWELL_MAX_MS)
        return AIC_AP_FAREWELL_MAX_MS;
    return time < AIC_AP_FAREWELL_MS ? AIC_AP_FAREWELL_MS : time;
}

static void say_farewell(aic_ap *ap, aic_ap_station *s)
{
    s->unheard = 0;
    s->armed = 1;
    s->deadline = s->farewell_end;
    if (encrypts(s) && ap->ops->choose_key) {
        s->say |= SAY_FAREWELL;
        return;
    }
    if (!send_reason(ap, s->request.mac, s->index, s->farewell_reason,
                     new_token(ap, s), encrypts(s)))
        farewell_unheard(ap, s);
}

/* ------------------------------------ protected frames to one station --- */

static int send_query(aic_ap *ap, const aic_ap_station *s, uint8_t action,
                      uint16_t number, uint32_t token)
{
    writer w;
    uint8_t p[4];

    begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0xd0, s->request.mac);
    p[0] = CATEGORY_SA_QUERY;
    p[1] = action;
    put16(p + 2, number);
    put(&w, p, sizeof(p));
    return send_frame(ap, s->index, token, 1, w.data, w.used);
}

/* The place in the firmware is free for the next one. */
static void end_speech(aic_ap *ap)
{
    aic_ap_station *s = &ap->stations[ap->speech.slot - 1];

    memset(&ap->speech, 0, sizeof(ap->speech));
    if (shielded(s))
        s->port = 1;
}

static void speech_failed(aic_ap *ap)
{
    aic_ap_station *s = &ap->stations[ap->speech.slot - 1];
    const uint8_t what = ap->speech.what;

    end_speech(ap);
    if (what == SAY_FAREWELL)
        farewell_unheard(ap, s);
    /* An SA Query is asked again by its timer or by the station. */
}

/*
 * ops.choose_key says why this takes several steps: close the port, let the
 * firmware choose the key, send the frame, open the port again unless the
 * station leaves. Returns 1 if there may be more to do at once.
 */
static int speak(aic_ap *ap)
{
    aic_ap_station *s;
    size_t i;

    for (i = 0; i < AIC_AP_STATIONS && !ap->speech.slot; i++) {
        s = &ap->stations[i];
        if (!s->say)
            continue;
        ap->speech.slot = (uint8_t)(i + 1);
        ap->speech.step = SPEECH_CLOSE;
        ap->speech.what = (uint8_t)(s->say & (0u - s->say));
        ap->speech.deadline = ap->ops->now(ap->owner) + AIC_AP_SPEECH_MS;
        s->say &= (uint8_t)(s->say - 1);
    }
    if (!ap->speech.slot || ap->speech.step != SPEECH_CLOSE)
        return 0;
    s = &ap->stations[ap->speech.slot - 1];
    s->port = 0;
    if (s->port_set)
        return 0; /* the next request */
    ap->speech.step = SPEECH_CHOOSE;
    if (ap->ops->choose_key(ap->owner, s->index, s->request.mac,
                            new_token(ap, s)))
        return 0;
    speech_failed(ap);
    return 1;
}

static void on_spoken(aic_ap *ap, aic_ap_station *s, int acknowledged)
{
    const uint8_t what = ap->speech.what;
    int sent;

    if (ap->speech.step == SPEECH_CHOOSE) {
        /* Whether the station has heard that one does not matter. */
        const uint32_t token = new_token(ap, s);

        ap->speech.step = SPEECH_SEND;
        if (what == SAY_FAREWELL)
            sent = send_reason(ap, s->request.mac, s->index,
                               s->farewell_reason, token, 1);
        else
            sent = send_query(ap, s, what == SAY_REQUEST ? SA_REQUEST
                                                         : SA_RESPONSE,
                              s->say_number[what == SAY_RESPONSE], token);
        if (!sent)
            speech_failed(ap);
        return;
    }
    if (what == SAY_FAREWELL && !acknowledged) {
        speech_failed(ap);
        return;
    }
    end_speech(ap);
    if (what == SAY_FAREWELL)
        end_farewell(ap, s);
}

static void answered(aic_ap *ap, aic_ap_station *s, int acknowledged)
{
    s->armed = 0;
    if (s->refused || !acknowledged) {
        report_association(ap, s, 0);
        s->state = AIC_PEER_AUTHENTICATED;
        detach(ap, s, REASON_LEAVING, 1);
        release_slot(ap, s);
        return;
    }
    s->left_owed = 1;
    report_association(ap, s, 1);
    s->state = AIC_PEER_JOINED;
    if (!ap->config.protect)
        s->port = 1;
}

static void send_response(aic_ap *ap, aic_ap_station *s)
{
    uint32_t token = new_token(ap, s);

    s->state = AIC_PEER_ANSWERED;
    wait_until(ap, s, AIC_AP_ANSWER_MS);
    /* Like the vendor's driver: to no station entry, before the first data
     * frame, unencrypted. */
    if (!send_frame(ap, AIC_STA_NONE, token, 0, s->response,
                    s->response_length))
        answered(ap, s, 0);
}

/* ------------------------------------------------------------ requests --- */

/* The entry for broadcast and multicast; unknown after a bad confirmation. */
static void report_group(aic_ap *ap, int present)
{
    aic_ap_peer peer;

    if (!ap->ops->peer || ap->group_station == AIC_STATION_GROUP)
        return;
    memset(&peer, 0, sizeof(peer));
    peer.station = ap->group_station;
    peer.group = 1;
    ap->ops->peer(ap->owner, &peer, present);
}

static void fail(aic_ap *ap, int reason, uint32_t detail)
{
    size_t i;

    if (ap->state == AIC_AP_STOPPED || ap->state == AIC_AP_FAILED)
        return;
    ap->state = AIC_AP_FAILED;
    memset(&ap->active, 0, sizeof(ap->active));
    for (i = 0; i < AIC_AP_STATIONS; i++) {
        aic_ap_station *s = &ap->stations[i];

        if (s->state != AIC_PEER_FREE)
            detach(ap, s, REASON_LEAVING, 1);
        end_sae(ap, s, 1);
        memset(s, 0, sizeof(*s));
    }
    memset(&ap->goodbye, 0, sizeof(ap->goodbye));
    memset(&ap->speech, 0, sizeof(ap->speech));
    for (i = 0; i < AIC_AP_GROUP_KEYS; i++) {
        if (ap->group_keys[i].pending)
            report_key(ap, NULL, (uint8_t)i, 0);
    }
    memset(ap->group_keys, 0, sizeof(ap->group_keys));
    if (ap->move.state && ap->ops->moved)
        ap->ops->moved(ap->owner, 0);
    ap->move.state = MOVE_NONE;
    if (ap->on_air)
        report_group(ap, 0);
    ap->vif_added = ap->on_air = 0;
    if (ap->ops->failed)
        ap->ops->failed(ap->owner, reason, detail);
}

/* The payload is in scratch. length 0 is a request that does not fit, which
 * the checks in front of it exclude. */
static int issue(aic_ap *ap, uint8_t kind, uint32_t slot, uint8_t detail,
                 uint16_t id, size_t length)
{
    int sent;

    ap->active.kind = kind;
    ap->active.slot = (uint8_t)slot;
    ap->active.detail = detail;
    ap->active.id = id;
    /* The confirmation of every request used here has the next number. */
    ap->active.confirm = (uint16_t)(id + 1);
    ap->active.deadline = ap->ops->now(ap->owner) + AIC_AP_COMMAND_MS;
    sent = length && ap->ops->send(ap->owner, id, ap->active.confirm,
                                   ap->scratch, length);
    if (kind == K_KEY || kind == K_GROUP_KEY)
        memset(ap->scratch, 0, length);
    if (!sent)
        fail(ap, AIC_AP_FAIL_SEND, id);
    return sent;
}

static int request_beacon(aic_ap *ap)
{
    if (!build_beacon(ap)) {
        fail(ap, AIC_AP_FAIL_SEND, AIC_APM_SET_BEACON_IE_REQ);
        return 0;
    }
    show(ap, AIC_AP_BEACON_IES);
    show(ap, AIC_AP_PROBE_IES);
    return issue(ap, K_BEACON, 0, 0, AIC_APM_SET_BEACON_IE_REQ,
                 aic_put_beacon(ap->scratch, sizeof(ap->scratch),
                                ap->config.abi, ap->vif, ap->beacon,
                                ap->beacon_length));
}

static int request_start(aic_ap *ap)
{
    aic_ap_start_request r;
    uint8_t rates[AIC_RATES_MAX];
    size_t count = own_rates(ap, rates), i;

    memset(&r, 0, sizeof(r));
    r.channel = ap->config.channel.channel;
    r.width = ap->config.channel.width;
    r.center1 = ap->config.channel.center1;
    r.vif = ap->vif;
    for (i = 0; i < count; i++) {
        if (rates[i] & 0x80)
            r.rates[r.rate_count++] = rates[i];
    }
    r.beacon_length = ap->beacon_length;
    r.tim_offset = ap->tim_offset;
    r.beacon_interval = ap->config.beacon_interval;
    if (ap->config.protect)
        r.flags = AIC_CONNECT_PORT_HOST | AIC_CONNECT_WPA;
    return issue(ap, K_START, 0, 0, AIC_APM_START_REQ,
                 aic_put_ap_start(ap->scratch, sizeof(ap->scratch), &r));
}

static int request_edca(aic_ap *ap, uint8_t queue)
{
    /* What an access point uses for itself: the defaults of hostapd, which
     * the vendor's driver receives from there. */
    static const struct {
        uint8_t aifs, cwmin, cwmax, txop;
    } values[4] = {{7, 4, 10, 0}, {3, 4, 6, 0}, {1, 3, 4, 94}, {1, 2, 3, 47}};

    return issue(ap, K_EDCA, 0, queue, AIC_MM_SET_EDCA_REQ,
                 aic_put_edca(ap->scratch, sizeof(ap->scratch), ap->vif,
                              queue, values[queue].aifs, values[queue].cwmin,
                              values[queue].cwmax, values[queue].txop));
}

static int request_key(aic_ap *ap, aic_ap_station *s, uint8_t index)
{
    aic_key key;

    memset(&key, 0, sizeof(key));
    key.vif = ap->vif;
    if (s) {
        key.station = s->index;
        key.pairwise = 1;
        key.cipher = s->key_cipher;
        key.key = s->key;
        key.key_length = s->key_length;
        s->key_state = KEY_SENT;
    } else {
        key.station = AIC_STATION_GROUP;
        key.index = index;
        key.cipher = ap->group_keys[index].cipher;
        key.key = ap->group_keys[index].key;
        key.key_length = ap->group_keys[index].length;
    }
    return issue(ap, s ? K_KEY : K_GROUP_KEY, s ? slot_of(ap, s) : GROUP_SLOT,
                 index, AIC_MM_KEY_ADD_REQ,
                 aic_put_key(ap->scratch, sizeof(ap->scratch), &key));
}

/* 1: a request has been sent. */
static int request_traffic(aic_ap *ap, aic_peer_sleep *sleep, uint8_t index,
                           uint32_t slot)
{
    int i;

    for (i = 0; i < 2; i++) {
        uint8_t available = sleep->asleep && sleep->waiting[i];

        if (available == sleep->told[i])
            continue;
        sleep->told[i] = available;
        return issue(ap, K_TRAFFIC, slot, (uint8_t)i, AIC_ME_TRAFFIC_IND_REQ,
                     aic_put_traffic(ap->scratch, sizeof(ap->scratch), index,
                                     available, i));
    }
    return 0;
}

/* Frames and requests take different ways to the firmware, so the key that signs
 * this frame has to wait until it has left. */
static void say_goodbye(aic_ap *ap)
{
    const int signed_frame = signs(ap);
    uint32_t token = 0;

    if (signed_frame) {
        ap->goodbye.number++;
        token = TOKEN_GOODBYE | (uint32_t)ap->goodbye.number << 8;
    }
    if (send_reason(ap, broadcast, ap->group_station, REASON_LEAVING, token,
                    signed_frame) && signed_frame) {
        ap->goodbye.waits = 1;
        ap->goodbye.deadline = ap->ops->now(ap->owner) + AIC_AP_GOODBYE_MS;
    }
}

static void begin_stop(aic_ap *ap)
{
    size_t i;
    int known = 0;

    for (i = 0; i < AIC_AP_STATIONS; i++)
        known |= ap->stations[i].announced;
    if (known)
        say_goodbye(ap);
    for (i = 0; i < AIC_AP_STATIONS; i++) {
        aic_ap_station *s = &ap->stations[i];

        if (s->state == AIC_PEER_FREE)
            continue;
        detach(ap, s, REASON_LEAVING, 1);
        release_slot(ap, s);
    }
    for (i = 0; i < AIC_AP_GROUP_KEYS; i++) {
        if (ap->group_keys[i].pending)
            report_key(ap, NULL, (uint8_t)i, 0);
        ap->group_keys[i].pending = 0;
        memset(ap->group_keys[i].key, 0, sizeof(ap->group_keys[i].key));
    }
    if (ap->move.state && ap->ops->moved)
        ap->ops->moved(ap->owner, 0);
    ap->move.state = MOVE_NONE;
    ap->move.plain = 0;
    ap->beacon_due = 0;
    ap->state = AIC_AP_STOPPING;
}

static int next_start(aic_ap *ap)
{
    if (ap->stop_requested) {
        begin_stop(ap);
        return 1;
    }
    switch (ap->step) {
    case STEP_ADD_IF:
        return issue(ap, K_ADD_IF, 0, 0, AIC_MM_ADD_IF_REQ,
                     aic_put_interface(ap->scratch, sizeof(ap->scratch),
                                       ap->config.mac,
                                       ap->config.group_owner
                                           ? AIC_ROLE_P2P_GO : AIC_ROLE_AP));
    case STEP_BEACON:
        return request_beacon(ap);
    case STEP_START:
        return request_start(ap);
    case STEP_DONE:
        ap->state = AIC_AP_RUNNING;
        if (ap->ops->started)
            ap->ops->started(ap->owner, 0);
        return 1;
    default:
        return request_edca(ap, (uint8_t)(ap->step - STEP_EDCA));
    }
}

static int next_removal(aic_ap *ap)
{
    size_t i;

    for (i = 0; i < AIC_AP_STATIONS; i++) {
        aic_ap_station *s = &ap->stations[i];

        if (!s->known || !s->remove)
            continue;
        s->sleep.asleep = 0; /* nothing waits any more */
        if (request_traffic(ap, &s->sleep, s->index,
                            (uint32_t)slot_of(ap, s)))
            return 1;
        if (s->keyed)
            return issue(ap, K_KEY_DELETE, slot_of(ap, s), 0,
                         AIC_MM_KEY_DEL_REQ,
                         aic_put_key_delete(ap->scratch, sizeof(ap->scratch),
                                            s->hw_key));
        return issue(ap, K_PEER_DELETE, slot_of(ap, s), 0, AIC_ME_STA_DEL_REQ,
                     aic_put_peer_delete(ap->scratch, sizeof(ap->scratch),
                                         s->index));
    }
    return 0;
}

static int next_running(aic_ap *ap)
{
    size_t i;
    /* The first frames after a port has opened choose the key of that station. */
    const int hold = ap->speech.slot && ap->speech.step != SPEECH_CLOSE;

    for (i = 0; i < AIC_AP_STATIONS; i++) {
        aic_ap_station *s = &ap->stations[i];

        if (s->state == AIC_PEER_ADDING && !s->known) {
            memset(ap->early_sleep, 0, sizeof(ap->early_sleep));
            return issue(ap, K_PEER_ADD, slot_of(ap, s), 0,
                         AIC_ME_STA_ADD_REQ,
                         aic_put_peer_add(ap->scratch, sizeof(ap->scratch),
                                          &s->request));
        }
        if (!s->known)
            continue;
        if (s->key_state == KEY_WAITS)
            return request_key(ap, s, 0);
        if (s->port != s->port_set && !(hold && s->port)) {
            s->port_set = s->port;
            return issue(ap, K_PORT, slot_of(ap, s), s->port,
                         AIC_ME_SET_CONTROL_PORT_REQ,
                         aic_put_control_port(ap->scratch,
                                              sizeof(ap->scratch), s->index,
                                              s->port));
        }
    }
    for (i = 0; i < AIC_AP_GROUP_KEYS; i++) {
        if (ap->group_keys[i].pending)
            return request_key(ap, NULL, (uint8_t)i);
    }
    if (ap->beacon_due == 2) {
        /* What changes the template from here on asks for another one. */
        ap->beacon_due = 1;
        return request_beacon(ap);
    }
    if (ap->beacon_due == 1)
        return issue(ap, K_CHANGE, 0, 0, AIC_MM_BCN_CHANGE_REQ,
                     aic_put_beacon_change(
                         ap->scratch, sizeof(ap->scratch), ap->vif,
                         ap->beacon_length, ap->tim_offset,
                         announces(ap) ? ap->move.offsets : NULL));
    if (request_traffic(ap, &ap->group_sleep, ap->group_station, GROUP_SLOT))
        return 1;
    for (i = 0; i < AIC_AP_STATIONS; i++) {
        if (ap->active.kind || ap->state != AIC_AP_RUNNING)
            break;
        if ((ap->stations[i].announced ||
             ap->stations[i].state == AIC_PEER_LEAVING) &&
            request_traffic(ap, &ap->stations[i].sleep, ap->stations[i].index,
                            (uint32_t)i))
            return 1;
    }
    if (ap->query.state == QUERY_WAITS && !ap->active.kind &&
        ap->state == AIC_AP_RUNNING) {
        ap->query.state = QUERY_SENT;
        return issue(ap, K_INFO, 0, 0, AIC_MM_GET_STA_INFO_REQ,
                     aic_put_station_info(ap->scratch, sizeof(ap->scratch),
                                          ap->config.station_marker,
                                          ap->query.station));
    }
    return 0;
}

static int next_stop(aic_ap *ap)
{
    size_t i;

    for (i = 0; i < AIC_AP_GROUP_KEYS; i++) {
        if (ap->group_keys[i].valid)
            return issue(ap, K_GROUP_KEY_DELETE, GROUP_SLOT, (uint8_t)i,
                         AIC_MM_KEY_DEL_REQ,
                         aic_put_key_delete(ap->scratch, sizeof(ap->scratch),
                                            ap->group_keys[i].hw_index));
    }
    if (ap->on_air)
        return issue(ap, K_STOP, 0, 0, AIC_APM_STOP_REQ,
                     aic_put_ap_stop(ap->scratch, sizeof(ap->scratch),
                                     ap->vif));
    if (ap->vif_added)
        return issue(ap, K_REMOVE_IF, 0, 0, AIC_MM_REMOVE_IF_REQ,
                     aic_put_remove_if(ap->scratch, sizeof(ap->scratch),
                                       ap->vif));
    ap->state = AIC_AP_STOPPED;
    if (ap->start_failed && !ap->stop_requested) {
        if (ap->ops->started)
            ap->ops->started(ap->owner, ap->start_status);
    } else if (ap->ops->stopped) {
        ap->ops->stopped(ap->owner);
    }
    return 0;
}

/* The nearest deadline: the smaller of best and what is left until at. */
static uint32_t earliest(uint32_t best, uint32_t now, uint32_t at)
{
    uint32_t left = at - now;

    if (!left || left >= 0x80000000u)
        left = 1; /* overdue */
    return !best || left < best ? left : best;
}

static void pump(aic_ap *ap)
{
    uint32_t now, best = 0;
    size_t i;
    int busy = 1;

    /* Every pass sends a request or moves to the next state. */
    while (busy && !ap->active.kind) {
        switch (ap->state) {
        case AIC_AP_STARTING:
            busy = next_start(ap);
            break;
        case AIC_AP_RUNNING:
            busy = next_removal(ap) || ap->active.kind ||
                   (ap->state == AIC_AP_RUNNING &&
                    (speak(ap) || next_running(ap)));
            break;
        case AIC_AP_STOPPING:
            busy = !ap->goodbye.waits &&
                   (next_removal(ap) || ap->active.kind ||
                    (ap->state == AIC_AP_STOPPING && next_stop(ap)));
            break;
        default:
            busy = 0;
            break;
        }
    }
    if (ap->state == AIC_AP_STOPPED || ap->state == AIC_AP_FAILED) {
        ap->ops->set_timer(ap->owner, 0);
        return;
    }
    now = ap->ops->now(ap->owner);
    if (ap->active.kind)
        best = earliest(best, now, ap->active.deadline);
    if (ap->move.state == MOVE_COUNTING)
        best = earliest(best, now, ap->move.deadline);
    if (ap->speech.slot)
        best = earliest(best, now, ap->speech.deadline);
    if (ap->goodbye.waits)
        best = earliest(best, now, ap->goodbye.deadline);
    for (i = 0; i < AIC_AP_STATIONS; i++) {
        const aic_ap_station *s = &ap->stations[i];

        if (s->armed)
            best = earliest(best, now, s->deadline);
        if (s->sae.open)
            best = earliest(best, now, s->sae.deadline);
        if (s->sa_query.state == SA_ASKING)
            best = earliest(best, now, s->sa_query.again);
    }
    ap->ops->set_timer(ap->owner, best);
}

/* ------------------------------------------------------- confirmations --- */

static void start_failed(aic_ap *ap, int status)
{
    ap->start_failed = 1;
    ap->start_status = status ? status : AIC_CO_FAIL;
    begin_stop(ap);
}

static void refresh_channel(aic_ap *ap)
{
    uint8_t on = (ap->current_context == CONTEXT_UNKNOWN ||
                  ap->current_context == ap->context) &&
                 !ap->csa_hold && !ap->absent;

    if (!ap->on_air || on == ap->on_channel)
        return;
    ap->on_channel = on;
    if (ap->ops->on_channel)
        ap->ops->on_channel(ap->owner, on);
}

static void confirmed_start(aic_ap *ap, const uint8_t *in, size_t length)
{
    uint8_t status;

    if (!aic_get_ap_start(in, length, &status, &ap->context,
                          &ap->group_station)) {
        /* It may be on the air, so take it down again. */
        ap->group_station = AIC_STATION_GROUP;
        ap->on_air = 1;
        start_failed(ap, AIC_CO_FAIL);
        return;
    }
    if (status) {
        start_failed(ap, status);
        return;
    }
    ap->on_air = 1;
    ap->step = STEP_EDCA;
    ap->on_channel = 1;
    report_group(ap, 1);
    refresh_channel(ap);
}

static void confirmed_peer(aic_ap *ap, aic_ap_station *s, const uint8_t *in,
                           size_t length)
{
    uint8_t status, index, asleep;

    if (!aic_get_peer_add(in, length, &status, &index, &asleep))
        status = 1;
    else if (!status && (by_index(ap, index) || index == ap->group_station))
        status = 1; /* not possible; do not mix up two stations */
    if (s->state != AIC_PEER_ADDING) {
        /* It left while the firmware added it. */
        if (!status) {
            s->known = 1;
            s->index = index;
        }
        release_slot(ap, s);
        return;
    }
    if (status) {
        s->refused = STATUS_TOO_MANY;
        build_response(ap, s, STATUS_TOO_MANY, NULL, 0);
        send_response(ap, s);
        return;
    }
    s->known = 1;
    s->index = index;
    s->sleep.asleep = asleep || ap->early_sleep[index];
    report_peer(ap, s, 1);
    send_response(ap, s);
}

static void confirmed_key(aic_ap *ap, const uint8_t *in, size_t length)
{
    uint8_t status, hw_index, index = ap->active.detail;
    aic_ap_station *s;
    int ok = aic_get_key_confirm(in, length, &status, &hw_index) && !status;

    if (ap->active.slot == GROUP_SLOT) {
        int owed = ap->group_keys[index].pending;

        ap->group_keys[index].pending = 0;
        memset(ap->group_keys[index].key, 0, AIC_KEY_MAX);
        if (ok) {
            ap->group_keys[index].valid = 1;
            ap->group_keys[index].hw_index = hw_index;
        }
        if (owed)
            report_key(ap, NULL, index, ok);
        return;
    }
    s = &ap->stations[ap->active.slot];
    if (ok) {
        s->keyed = 1;
        s->hw_key = hw_index;
    }
    memset(s->key, 0, sizeof(s->key));
    if (s->key_state == KEY_SENT) {
        if (ok)
            s->port = 1;
        s->key_state = KEY_NONE;
        report_key(ap, s->request.mac, 0, ok);
    }
}

static void confirmed(aic_ap *ap, const uint8_t *in, size_t length)
{
    aic_ap_station *s = ap->active.slot < AIC_AP_STATIONS
                            ? &ap->stations[ap->active.slot] : NULL;
    uint8_t kind = ap->active.kind;

    ap->active.kind = K_NONE;
    switch (kind) {
    case K_ADD_IF:
        if (!aic_get_add_if(in, length, &ap->vif) ||
            ap->vif >= AIC_VIF_COUNT) {
            start_failed(ap, AIC_CO_FAIL);
            break;
        }
        ap->vif_added = 1;
        ap->step = STEP_BEACON;
        break;
    case K_BEACON:
        if (ap->state == AIC_AP_STARTING)
            ap->step = STEP_START;
        break;
    case K_START:
        confirmed_start(ap, in, length);
        break;
    case K_EDCA:
        ap->step++;
        break;
    case K_CHANGE:
        /* Something may have changed the template in the meantime. */
        if (ap->beacon_due == 1)
            ap->beacon_due = 0;
        ap->move.plain = 0;
        if (ap->move.state == MOVE_KEPT) {
            ap->move.state = MOVE_ANNOUNCE;
            ap->beacon_due = 2;
        }
        if (ap->move.state == MOVE_ANNOUNCE && !ap->beacon_due) {
            ap->move.state = MOVE_COUNTING;
            ap->move.deadline =
                ap->ops->now(ap->owner) + AIC_AP_MOVE_EXTRA_MS +
                (uint32_t)ap->move.count * ap->config.beacon_interval * 1024 /
                    1000;
        }
        break;
    case K_KEY_DELETE:
        if (s)
            s->keyed = 0;
        break;
    case K_PEER_DELETE:
        if (!s)
            break;
        s->known = 0;
        s->remove = 0;
        if (s->state == AIC_PEER_LEAVING)
            release_slot(ap, s);
        break;
    case K_PEER_ADD:
        if (s)
            confirmed_peer(ap, s, in, length);
        break;
    case K_KEY:
    case K_GROUP_KEY:
        confirmed_key(ap, in, length);
        break;
    case K_GROUP_KEY_DELETE:
        ap->group_keys[ap->active.detail].valid = 0;
        break;
    case K_INFO:
        /* The station may have left since, and the next question be waiting. */
        if (ap->query.state == QUERY_SENT) {
            aic_station_info info;
            const int ok = aic_get_station_info(in, length, ap->config.abi,
                                                &info);

            end_query(ap, ok ? &info : NULL);
        }
        break;
    case K_STOP:
        ap->on_air = 0;
        report_group(ap, 0);
        break;
    case K_REMOVE_IF:
        ap->vif_added = 0;
        break;
    default:
        break; /* port and traffic: nothing depends on them */
    }
}

/* ---------------------------------------------------------- power save --- */

static int sleep_class(const aic_ap_station *s, uint8_t tid)
{
    /* The queues in the QoS info field: voice, video, background, best
     * effort from bit 0 on. */
    static const uint8_t bit[8] = {8, 4, 4, 8, 2, 2, 1, 1};

    return (s->request.uapsd_queues & bit[tid & 7]) ? 1 : 0;
}

static aic_peer_sleep *sleep_of(aic_ap *ap, uint8_t station, uint8_t tid,
                                int *which)
{
    aic_ap_station *s;

    *which = 0;
    if (!ap->on_air)
        return NULL;
    if (station == ap->group_station)
        return &ap->group_sleep;
    s = by_index(ap, station);
    if (!s || !s->announced)
        return NULL;
    *which = sleep_class(s, tid);
    return &s->sleep;
}

int aic_ap_queue(aic_ap *ap, uint8_t station, uint8_t tid)
{
    int which;
    aic_peer_sleep *sleep = sleep_of(ap, station, tid, &which);

    if (!sleep)
        return 0;
    if (!sleep->asleep)
        return 1;
    if (sleep->waiting[which] < 0xffff)
        sleep->waiting[which]++;
    pump(ap);
    return 0;
}

uint16_t aic_ap_take(aic_ap *ap, uint8_t station, uint8_t tid)
{
    int which;
    aic_peer_sleep *sleep = sleep_of(ap, station, tid, &which);
    uint32_t flags = 0;

    if (!sleep || !sleep->asleep || !sleep->waiting[which])
        return 0;
    sleep->waiting[which]--;
    if (sleep->period[which])
        sleep->period[which]--;
    if (which && !sleep->period[which])
        flags |= AIC_TXD_EOSP;
    if (sleep->waiting[which])
        flags |= AIC_TXD_MORE_DATA;
    pump(ap);
    return (uint16_t)flags;
}

void aic_ap_drop(aic_ap *ap, uint8_t station, uint8_t tid, unsigned count)
{
    int which;
    aic_peer_sleep *sleep = sleep_of(ap, station, tid, &which);

    if (!sleep || !sleep->asleep)
        return;
    sleep->waiting[which] = (uint16_t)(count < sleep->waiting[which]
                                           ? sleep->waiting[which] - count
                                           : 0);
    if (sleep->period[which] > sleep->waiting[which])
        sleep->period[which] = sleep->waiting[which];
    pump(ap);
}

static void change_sleep(aic_ap *ap, aic_peer_sleep *sleep, uint8_t station,
                         uint8_t asleep)
{
    if (sleep->asleep == asleep)
        return;
    sleep->asleep = asleep;
    memset(sleep->waiting, 0, sizeof(sleep->waiting));
    memset(sleep->period, 0, sizeof(sleep->period));
    if (ap->ops->sleeping)
        ap->ops->sleeping(ap->owner, station, asleep);
}

static void traffic_request(aic_ap *ap, const aic_traffic_request *r)
{
    int which;
    aic_peer_sleep *sleep = sleep_of(ap, r->station, 0, &which);
    aic_ap_station *s = by_index(ap, r->station);
    uint32_t count;

    if (s && s->state == AIC_PEER_LEAVING && s->armed && s->unheard) {
        say_farewell(ap, s); /* it is awake now */
        return;
    }
    if (!sleep || !sleep->asleep)
        return;
    which = r->uapsd ? 1 : 0;
    if (r->packets == 0xff && which) {
        /* Our own absence interrupts the service period. */
        sleep->period[which] = 0;
        if (ap->ops->release)
            ap->ops->release(ap->owner, r->station, which, 0);
        return;
    }
    /* The previous period has to end first. */
    if (sleep->period[which] || !sleep->waiting[which])
        return;
    count = sleep->waiting[which];
    if (r->packets && r->packets < count)
        count = r->packets;
    sleep->period[which] = (uint16_t)count;
    if (ap->ops->release)
        ap->ops->release(ap->owner, r->station, which, count);
}

/* ---------------------------------------------------------- management --- */

static void on_probe(aic_ap *ap, const uint8_t *frame, size_t length)
{
    const uint8_t *p = frame + HEADER, *e;
    size_t left = length - HEADER;
    const aic_ssid *own = &ap->config.ssid;
    uint32_t now;
    int bad = 0, match = 0, ofdm = 0;
    writer w;
    uint8_t i;

    ap->probes++;
    while ((e = next_element(&p, &left, &bad)) != NULL) {
        if (e[0] == 0) {
            if (e[1] == own->length && !memcmp(e + 2, own->bytes, e[1]))
                match = 1;
            else if (!e[1])
                match = !ap->config.hidden;
            else if (ap->config.group_owner && e[1] == 7 &&
                     !memcmp(e + 2, "DIRECT-", 7))
                match = 1;
        } else if (e[0] == 1 || e[0] == 50) {
            for (i = 0; i < e[1]; i++) {
                if (is_ofdm(e[2 + i]))
                    ofdm = 1;
            }
        } else if (e[0] == 3 && e[1] == 1 &&
                   e[2] != channel_number(
                               ap->config.channel.channel.frequency)) {
            return; /* heard from the next channel */
        }
    }
    if (bad) {
        ap->dropped++;
        return;
    }
    if (!match || (!ofdm && !ap->config.allow_cck))
        return;
    now = ap->ops->now(ap->owner);
    if (now - ap->probe_window >= 1000) {
        ap->probe_window = now;
        ap->probe_count = 0;
    }
    if (ap->probe_count >= AIC_AP_PROBES)
        return;
    ap->probe_count++;
    begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0x50, frame + 10);
    put_body(ap, &w, 1);
    if (!w.bad && send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used))
        ap->answers++;
}

static aic_ap_station *new_station(aic_ap *ap, const uint8_t *mac)
{
    aic_ap_station *s, *best = NULL;
    uint32_t now = ap->ops->now(ap->owner);
    size_t i;

    for (i = 0; i < ap->config.max_stations; i++) {
        s = &ap->stations[i];
        if (s->state == AIC_PEER_FREE) {
            best = s;
            break;
        }
        /* One that has never associated makes room. */
        if (s->state == AIC_PEER_AUTHENTICATED && !s->known && !s->sae.open &&
            (!best || now - s->seen > now - best->seen))
            best = s;
    }
    if (!best)
        return NULL;
    release_slot(ap, best);
    best->state = AIC_PEER_AUTHENTICATED;
    memcpy(best->request.mac, mac, AIC_ETH_ALEN);
    return best;
}

/* ----------------------------------------------------------------- SAE --- */

static uint32_t checksum(const uint8_t *p, size_t length)
{
    uint32_t sum = 2166136261u; /* FNV-1a */

    for (; length; length--)
        sum = (sum ^ *p++) * 16777619u;
    return sum;
}

/* Nothing but the exchange has kept a place for it. */
static void leave_sae(aic_ap *ap, aic_ap_station *s)
{
    if (s->state == AIC_PEER_AUTHENTICATED)
        release_slot(ap, s);
}

static void refuse_sae(aic_ap *ap, const uint8_t *mac, uint16_t transaction,
                       uint16_t status)
{
    writer w;
    uint8_t p[SAE_FIXED];

    begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0xb0, mac);
    put16(p, AIC_AUTH_SAE);
    put16(p + 2, transaction);
    put16(p + 4, status);
    put(&w, p, sizeof(p));
    send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used);
}

/* Our commit, if that is what the station has missed, and our confirm. */
static void repeat_sae(aic_ap *ap, const aic_ap_station *s, int commit)
{
    if (commit && s->sae.commit_length)
        send_frame(ap, AIC_STA_NONE, 0, 0, s->response, s->sae.commit_length);
    if (s->sae.said)
        send_frame(ap, AIC_STA_NONE, 0, 0, s->response + s->sae.commit_length,
                   (size_t)s->sae.length - s->sae.commit_length);
}

/* Both sides have confirmed, or the operating system knows better. */
static int finished_sae(const aic_ap_station *s)
{
    return s->sae.open && s->sae.heard && (s->sae.said || s->sae.accepted);
}

static void set_sae_deadline(aic_ap *ap, aic_ap_station *s)
{
    s->sae.deadline = ap->ops->now(ap->owner) +
                      (finished_sae(s) ? (uint32_t)AIC_AP_SAE_ACCEPTED_MS
                                       : (uint32_t)AIC_AP_SAE_MS);
}

static void on_confirm(aic_ap *ap, aic_ap_station *s, const uint8_t *body,
                       size_t length)
{
    if (!s || !s->sae.commit_length) {
        ap->dropped++;
        return;
    }
    if (get16(body + 4)) {
        end_sae(ap, s, 1); /* our password is not the station's */
        leave_sae(ap, s);
        return;
    }
    if (s->sae.heard) {
        /* The number in a repetition is another one, but ours will do. */
        repeat_sae(ap, s, 0);
        return;
    }
    s->sae.heard = 1;
    set_sae_deadline(ap, s);
    ap->ops->sae(ap->owner, s->request.mac, SAE_CONFIRM, body, length);
}

static void on_commit(aic_ap *ap, aic_ap_station *s, const uint8_t *mac,
                      const uint8_t *body, size_t length)
{
    const uint16_t status = get16(body + 4);
    const uint32_t sum = checksum(body, length);
    size_t i, others = 0;

    if ((status && status != STATUS_SAE_H2E) || length < SAE_FIXED + 2) {
        ap->dropped++;
        return;
    }
    if (s && s->sae.open) {
        if (s->sae.commit == sum) {
            repeat_sae(ap, s, 1);
            return;
        }
        end_sae(ap, s, 1); /* it has begun again */
    }
    /* Anybody can send commits from any address. The exchanges that are under
     * way go on, and joined stations are not touched. */
    for (i = 0; i < AIC_AP_STATIONS; i++)
        others += ap->stations[i].sae.open;
    if (others >= AIC_AP_SAE_OPEN) {
        ap->dropped++;
        return;
    }
    if (!s)
        s = new_station(ap, mac);
    if (!s) {
        refuse_sae(ap, mac, SAE_COMMIT, STATUS_TOO_MANY);
        return;
    }
    s->seen = ap->ops->now(ap->owner);
    s->sae.open = 1;
    s->sae.commit = sum;
    set_sae_deadline(ap, s);
    ap->ops->sae(ap->owner, s->request.mac, SAE_COMMIT, body, length);
}

/* body has at least SAE_FIXED bytes. */
static void on_sae(aic_ap *ap, aic_ap_station *s, const uint8_t *mac,
                   const uint8_t *body, size_t length)
{
    const uint16_t transaction = get16(body + 2);

    if (length > AIC_AP_SAE_MAX ||
        (transaction != SAE_COMMIT && transaction != SAE_CONFIRM)) {
        ap->dropped++;
        return;
    }
    /* Not between the association request and its answer. */
    if (s && s->state != AIC_PEER_AUTHENTICATED && s->state != AIC_PEER_JOINED)
        return;
    if (transaction == SAE_CONFIRM)
        on_confirm(ap, s, body, length);
    else
        on_commit(ap, s, mac, body, length);
}

static void on_authentication(aic_ap *ap, const uint8_t *frame, size_t length)
{
    const uint8_t *body = frame + HEADER, *mac = frame + 10;
    const int sae = length >= HEADER + SAE_FIXED &&
                    get16(body) == AIC_AUTH_SAE &&
                    ap->config.protect >= AIC_AP_TRANSITION;
    uint16_t status = 0;
    aic_ap_station *s;
    writer w;
    uint8_t p[6];

    if (length < HEADER + 6 || (!sae && get16(body + 2) != 1)) {
        ap->dropped++;
        return;
    }
    s = lookup(ap, mac);
    if (s && s->state == AIC_PEER_LEAVING) {
        end_farewell(ap, s);
        return; /* it tries again */
    }
    if (sae) {
        on_sae(ap, s, mac, body, length - HEADER);
        return;
    }
    if (get16(body) != AIC_AUTH_OPEN) {
        status = STATUS_AUTH_ALGORITHM;
    } else {
        if (!s)
            s = new_station(ap, mac);
        if (s)
            s->seen = ap->ops->now(ap->owner);
        else
            status = STATUS_TOO_MANY;
    }
    begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0xb0, mac);
    put16(p, get16(body));
    put16(p + 2, 2);
    put16(p + 4, status);
    put(&w, p, 6);
    send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used);
}

/* The status to answer with, 0 if the request is acceptable, -1 if it is
 * malformed. */
static int parse_request(const aic_ap *ap, aic_peer_request *r,
                         const uint8_t *ies, size_t left)
{
    const uint8_t *e;
    uint8_t own[AIC_RATES_MAX];
    size_t count = own_rates(ap, own), i, j;
    int bad = 0, ssid = 0;
    uint32_t info;

    while ((e = next_element(&ies, &left, &bad)) != NULL) {
        switch (e[0]) {
        case 0:
            ssid = e[1] == ap->config.ssid.length &&
                   !memcmp(e + 2, ap->config.ssid.bytes, e[1]);
            break;
        case 1:
        case 50:
            for (i = 0; i < e[1] && r->rate_count < AIC_RATES_MAX; i++)
                r->rates[r->rate_count++] = e[2 + i];
            break;
        case 45:
            if (e[1] >= AIC_HT_CAP_SIZE &&
                (ap->config.modes & AIC_MODE_HT)) {
                memcpy(r->ht, e + 2, AIC_HT_CAP_SIZE);
                r->flags |= AIC_PEER_HT;
            }
            break;
        case 191:
            if (e[1] >= AIC_VHT_CAP_SIZE &&
                (ap->config.modes & AIC_MODE_VHT) && !is_2g4(ap)) {
                memcpy(r->vht, e + 2, AIC_VHT_CAP_SIZE);
                r->flags |= AIC_PEER_VHT;
            }
            break;
        case 199:
            if (e[1] >= 1) {
                r->opmode = e[2];
                r->flags |= AIC_PEER_OPMODE;
            }
            break;
        case 221:
            if (e[1] >= 7 && !memcmp(e + 2, wmm_type, 4) && e[6] == 0)
                r->flags |= AIC_PEER_QOS;
            break;
        default:
            break;
        }
    }
    if (bad)
        return -1;
    if (!ssid)
        return STATUS_UNSPECIFIED;
    /* It has to know every rate that we use for everybody. */
    for (i = 0; i < count; i++) {
        if (!(own[i] & 0x80))
            continue;
        for (j = 0; j < r->rate_count; j++) {
            if ((r->rates[j] & 0x7f) == (own[i] & 0x7f))
                break;
        }
        if (j == r->rate_count)
            return STATUS_RATES;
    }
    /* Neither exists without QoS frames, nor VHT without HT. */
    if (!(r->flags & AIC_PEER_QOS))
        r->flags &= ~(uint32_t)AIC_PEER_HT;
    if (!(r->flags & AIC_PEER_HT))
        r->flags &= ~(uint32_t)AIC_PEER_VHT;
    if (!(r->flags & AIC_PEER_VHT))
        r->flags &= ~(uint32_t)AIC_PEER_OPMODE;
    /* Automatic delivery is not offered, so the WMM element's queues and
     * service period stay 0. */
    if (r->flags & AIC_PEER_HT) {
        /* Of what only makes sense when both sides have it, keep the common
         * part: LDPC, 40 MHz, greenfield, short guard intervals. */
        info = get16(r->ht);
        info &= own_ht_info(ap) | ~0x0073u;
        put16(r->ht, info);
    }
    return 0;
}

/* ----------------------------------------- RSN of the request, SA Query --- */

typedef struct {
    uint8_t group, pairwise, akm, management; /* types; 0: not of the RSN */
    uint16_t capabilities;
    uint16_t pmkids;
} rsn_choice;

/* The type of a cipher or AKM suite. */
static uint8_t suite_type(const uint8_t *p)
{
    return !p[0] && p[1] == 0x0f && p[2] == 0xac ? p[3] : (uint8_t)0;
}

/* The choice of a station: one cipher and one AKM. Whatever is left out has its
 * default. Returns a status. */
static int read_rsn(const uint8_t *p, size_t left, rsn_choice *r)
{
    int i;

    r->group = r->pairwise = 4;
    r->akm = 1;
    r->management = 6;
    r->capabilities = r->pmkids = 0;
    if (left < 2)
        return STATUS_ELEMENT;
    if (get16(p) != 1)
        return STATUS_RSN_VERSION;
    p += 2;
    left -= 2;
    if (!left)
        return 0;
    if (left < 4)
        return STATUS_ELEMENT;
    r->group = suite_type(p);
    p += 4;
    left -= 4;
    for (i = 0; i < 2; i++) {
        if (!left)
            return 0;
        if (left < 6 || get16(p) != 1)
            return STATUS_ELEMENT;
        *(i ? &r->akm : &r->pairwise) = suite_type(p + 2);
        p += 6;
        left -= 6;
    }
    if (!left)
        return 0;
    if (left < 2)
        return STATUS_ELEMENT;
    r->capabilities = get16(p);
    p += 2;
    left -= 2;
    if (!left)
        return 0;
    if (left < 2)
        return STATUS_ELEMENT;
    r->pmkids = get16(p);
    p += 2;
    left -= 2;
    if (r->pmkids > left / 16)
        return STATUS_ELEMENT;
    p += (size_t)r->pmkids * 16;
    left -= (size_t)r->pmkids * 16;
    if (!left)
        return 0;
    if (left < 4)
        return STATUS_ELEMENT;
    r->management = suite_type(p);
    return 0;
}

/*
 * Only for a group with WPA3; with WPA2 alone the operating system judges the
 * element. Returns a status.
 */
static int check_rsn(const aic_ap *ap, const aic_ap_station *s,
                     const uint8_t *ies, size_t left, uint32_t *flags,
                     int *by_sae)
{
    const uint8_t *e;
    int bad = 0, status;
    rsn_choice r;

    *by_sae = 0;
    if (ap->config.protect < AIC_AP_TRANSITION)
        return 0;
    do {
        e = next_element(&ies, &left, &bad);
        if (!e)
            return STATUS_ELEMENT;
    } while (e[0] != ELEMENT_RSN);
    status = read_rsn(e + 2, e[1], &r);
    if (status)
        return status;
    if (r.group != 4)
        return STATUS_GROUP_CIPHER;
    if (r.pairwise != 4)
        return STATUS_PAIRWISE_CIPHER;
    if (r.akm != AKM_SAE &&
        (r.akm != AKM_PSK || ap->config.protect == AIC_AP_WPA3))
        return STATUS_AKM;
    if (r.capabilities & MFP_CAPABLE) {
        if (r.management != 6)
            return STATUS_MANAGEMENT_CIPHER;
        *flags |= AIC_PEER_MFP;
    } else if (r.capabilities & MFP_REQUIRED) {
        return STATUS_RSN_CAPABILITIES;
    }
    if (r.akm == AKM_PSK)
        return 0;
    if (!(r.capabilities & MFP_CAPABLE))
        return STATUS_NEEDS_PROTECTION;
    /* The keys of earlier connections are not used: with their number refused,
     * the station goes through SAE again. */
    if (!finished_sae(s))
        return r.pmkids ? STATUS_PMKID : STATUS_AUTH_ALGORITHM;
    *by_sae = 1;
    return 0;
}

static void send_sa_query(aic_ap *ap, aic_ap_station *s, uint8_t action,
                          uint16_t number)
{
    if (!ap->ops->choose_key) {
        send_query(ap, s, action, number, 0);
        return;
    }
    s->say_number[action == SA_RESPONSE] = number;
    s->say |= action == SA_RESPONSE ? SAY_RESPONSE : SAY_REQUEST;
}

static void ask_sa_query(aic_ap *ap, aic_ap_station *s, uint32_t now)
{
    if (s->sa_query.count == AIC_AP_QUERIES || expired(now, s->sa_query.end)) {
        s->sa_query.state = SA_GONE;
        return;
    }
    s->sa_query.again = now + AIC_AP_QUERY_AGAIN_MS;
    if (expired(s->sa_query.again, s->sa_query.end))
        s->sa_query.again = s->sa_query.end;
    /* While it dozes, the last question may still wait for its key. */
    if ((s->say & SAY_REQUEST) || (ap->speech.slot == slot_of(ap, s) + 1 &&
                                   ap->speech.what == SAY_REQUEST))
        return;
    s->sa_query.count++;
    send_sa_query(ap, s, SA_REQUEST, ap->query_number++);
}

/* A joined station with protection asks to associate. Anybody could have sent
 * that, so the station is asked; only if it does not know its keys any more, a
 * later request is taken for its own. */
static void question(aic_ap *ap, aic_ap_station *s, int reassociation)
{
    const uint32_t now = ap->ops->now(ap->owner);
    writer w;
    uint8_t p[5];

    if (s->sa_query.state != SA_ASKING) {
        memset(&s->sa_query, 0, sizeof(s->sa_query));
        s->sa_query.state = SA_ASKING;
        s->sa_query.end = now + AIC_AP_QUERY_MS;
        ask_sa_query(ap, s, now);
    }
    /* Its SAE is still good when it comes back. */
    if (finished_sae(s))
        set_sae_deadline(ap, s);
    begin(ap, &w, ap->scratch, sizeof(ap->scratch),
          reassociation ? 0x30 : 0x10, s->request.mac);
    put_answer(ap, &w, STATUS_TRY_LATER, 0);
    p[0] = 3; /* when to come back, in units of 1024 us */
    put32(p + 1, expired(now, s->sa_query.end)
                     ? 1 : (s->sa_query.end - now) * 1000 / 1024 + 1);
    put_element(&w, ELEMENT_TIMEOUT, p, sizeof(p));
    send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used);
}

/* A decrypted SA Query frame. */
static void on_sa_query(aic_ap *ap, aic_ap_station *s,
                        const uint8_t *body, size_t length)
{
    /* What a response is good for has happened already: see aic_ap_on_frame. */
    if (length >= 4 && body[1] == SA_REQUEST)
        send_sa_query(ap, s, SA_RESPONSE, get16(body + 2));
}

static void on_association(aic_ap *ap, const uint8_t *frame, size_t length)
{
    int by_sae = 0;
    int reassociation = frame[0] == 0x20;
    size_t fixed = reassociation ? 10 : 4;
    const uint8_t *mac = frame + 10;
    aic_ap_station *s = lookup(ap, mac);
    aic_peer_request request;
    uint16_t capability;
    int status;

    if (length < HEADER + fixed) {
        ap->dropped++;
        return;
    }
    if (!s) {
        send_reason(ap, mac, AIC_STA_NONE, REASON_CLASS2, 0, 0);
        return;
    }
    if (s->state != AIC_PEER_AUTHENTICATED && s->state != AIC_PEER_JOINED)
        return; /* a repetition, or it is being removed */
    capability = get16(frame + HEADER);
    memset(&request, 0, sizeof(request));
    status = parse_request(ap, &request, frame + HEADER + fixed,
                           length - HEADER - fixed);
    if (status < 0) {
        ap->dropped++;
        return;
    }
    if (!status)
        status = check_rsn(ap, s, frame + HEADER + fixed,
                           length - HEADER - fixed, &request.flags, &by_sae);
    memcpy(request.mac, mac, AIC_ETH_ALEN);
    request.aid = (uint16_t)(slot_of(ap, s) + 1);
    request.vif = ap->vif;
    if (status) {
        writer w;

        /* An existing association survives a request that makes no sense. */
        begin(ap, &w, ap->scratch, sizeof(ap->scratch),
              reassociation ? 0x30 : 0x10, mac);
        put_answer(ap, &w, (uint16_t)status, 0);
        send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used);
        return;
    }
    if (shielded(s) && s->sa_query.state != SA_GONE) {
        question(ap, s, reassociation);
        return;
    }
    if (s->state == AIC_PEER_JOINED)
        detach(ap, s, REASON_LEAVING, 0);
    s->by_sae = (uint8_t)by_sae;
    s->proven = by_sae && s->sae.accepted;
    end_sae(ap, s, !by_sae);
    s->state = AIC_PEER_ASKED;
    s->request = request;
    s->capability = capability;
    s->listen_interval = get16(frame + HEADER + 2);
    s->reassociation = (uint8_t)reassociation;
    s->refused = 0;
    wait_until(ap, s, AIC_AP_DECISION_MS);
    if (ap->ops->association_request)
        ap->ops->association_request(ap->owner, s->request.mac, reassociation,
                                     frame, length);
}

/* Action frames that need protection where there is any. */
static int robust_action(uint8_t category)
{
    /* public, HT, unprotected WNM, self-protected, unprotected DMG, VHT,
     * unprotected S1G, HE, vendor-specific */
    static const uint8_t plain[] = {4, 7, 11, 15, 20, 21, 22, 30, 127};
    size_t i;

    for (i = 0; i < sizeof(plain); i++) {
        if (category == plain[i])
            return 0;
    }
    return 1;
}

void aic_ap_on_frame(aic_ap *ap, const uint8_t *frame, size_t length)
{
    aic_ap_station *s;
    int own, everybody, encrypted;

    if (ap->state != AIC_AP_RUNNING)
        return;
    /* Management frames only. No fragments, no HT control field, and no
     * encryption without protection of management frames. */
    if (!frame || length < HEADER || (frame[0] & 0x0f) ||
        (frame[1] & (ap->config.protect >= AIC_AP_TRANSITION ? 0x87 : 0xc7)) ||
        (frame[22] & 0x0f) || (frame[10] & 1) ||
        same(frame + 10, ap->config.mac)) {
        ap->dropped++;
        return;
    }
    own = same(frame + 4, ap->config.mac);
    everybody = same(frame + 4, broadcast);
    if (!own && !everybody)
        return;
    encrypted = (frame[1] & 0x40) != 0;
    if (encrypted || frame[0] == 0xa0 || frame[0] == 0xc0 ||
        frame[0] == 0xd0) {
        s = lookup(ap, frame + 10);
        if (s && !shielded(s))
            s = NULL;
        if (encrypted) {
            /* The data path has decrypted it with the key of the sender and
             * has checked that it is new. */
            if (!s || !own || !same(frame + 16, ap->config.mac) ||
                (frame[0] != 0xa0 && frame[0] != 0xc0 && frame[0] != 0xd0)) {
                ap->dropped++;
                return;
            }
            /* It has its keys: whoever wanted to associate was another one. */
            s->sa_query.state = SA_NONE;
            if (frame[0] == 0xd0 && length > HEADER &&
                frame[HEADER] == CATEGORY_SA_QUERY) {
                on_sa_query(ap, s, frame + HEADER, length - HEADER);
                pump(ap);
                return;
            }
        } else if (s && (frame[0] != 0xd0 || length <= HEADER ||
                         robust_action(frame[HEADER]))) {
            ap->forged++;
            return;
        }
    }
    if (frame[0] == 0x40) {
        if (same(frame + 16, ap->config.mac) || same(frame + 16, broadcast))
            on_probe(ap, frame, length);
        return;
    }
    if (frame[0] == 0xd0) {
        if (ap->ops->action)
            ap->ops->action(ap->owner, frame, length);
        return;
    }
    if (!same(frame + 16, ap->config.mac))
        return;
    switch (frame[0]) {
    case 0x00:
    case 0x20:
        if (own)
            on_association(ap, frame, length);
        break;
    case 0xb0:
        if (own)
            on_authentication(ap, frame, length);
        break;
    case 0xa0:
    case 0xc0:
        if (length < HEADER + 2) {
            ap->dropped++;
            break;
        }
        s = lookup(ap, frame + 10);
        if (s && s->state != AIC_PEER_LEAVING) {
            detach(ap, s, get16(frame + HEADER), 0);
            release_slot(ap, s);
        } else if (s) {
            end_farewell(ap, s);
        }
        break;
    default:
        break;
    }
    pump(ap);
}

void aic_ap_on_stray(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN])
{
    aic_ap_station *s;

    if (ap->state != AIC_AP_RUNNING || (mac[0] & 1))
        return;
    s = lookup(ap, mac);
    /* Not while it joins or leaves: its frames may overtake our messages. */
    if (!s || s->state == AIC_PEER_AUTHENTICATED)
        send_reason(ap, mac, AIC_STA_NONE, REASON_CLASS3, 0, 0);
}

void aic_ap_on_sent(aic_ap *ap, uint32_t token, int acknowledged)
{
    uint32_t slot = (token & 0xff) - 1;
    aic_ap_station *s;

    if ((token & 0xff) == TOKEN_GOODBYE && ap->goodbye.waits &&
        ap->goodbye.number == (uint8_t)(token >> 8)) {
        ap->goodbye.waits = 0;
        pump(ap);
        return;
    }
    if (slot >= AIC_AP_STATIONS)
        return;
    s = &ap->stations[slot];
    if (ap->speech.slot == slot + 1 && ap->speech.step != SPEECH_CLOSE &&
        s->token == (uint8_t)(token >> 8)) {
        on_spoken(ap, s, acknowledged);
        pump(ap);
        return;
    }
    if (!s->armed || s->token != (uint8_t)(token >> 8))
        return;
    if (s->state == AIC_PEER_ANSWERED) {
        answered(ap, s, acknowledged);
    } else if (s->state == AIC_PEER_LEAVING) {
        if (acknowledged)
            end_farewell(ap, s);
        else
            farewell_unheard(ap, s);
    }
    pump(ap);
}

/* ---------------------------------------------------------- operations --- */

static int valid_channel(const aic_ap_config *config, const aic_ap_channel *c)
{
    int low = c->channel.band == AIC_BAND_2G4;

    if (c->channel.flags || c->width > AIC_WIDTH_80 ||
        c->channel.band > AIC_BAND_5G ||
        low != (c->channel.frequency < 3000) ||
        c->channel.frequency < 2412 || c->channel.frequency > 5885 ||
        c->center1 != aic_channel_center(c->channel.frequency, c->width))
        return 0;
    if (c->width > config->capabilities.max_width ||
        (c->width >= AIC_WIDTH_40 && !(config->modes & AIC_MODE_HT)) ||
        (c->width == AIC_WIDTH_80 && !(config->modes & AIC_MODE_VHT)))
        return 0;
    return 1;
}

int aic_ap_configure(aic_ap *ap, const aic_ap_config *config)
{
    static const uint8_t zero[AIC_ETH_ALEN] = {0};
    aic_ap_config *c = &ap->config;

    if (ap->state != AIC_AP_STOPPED)
        return AIC_AP_E_STATE;
    if (!config || config->abi >= AIC_ABI_COUNT || (config->mac[0] & 1) ||
        same(config->mac, zero) || !config->ssid.length ||
        config->ssid.length > AIC_SSID_MAX ||
        config->max_stations > AIC_AP_STATIONS ||
        config->protect > AIC_AP_WPA3 ||
        (config->protect >= AIC_AP_TRANSITION &&
         (!config->can_protect || !ap->ops->sae)) ||
        (config->modes & ~(AIC_MODE_HT | AIC_MODE_VHT)) ||
        ((config->modes & AIC_MODE_VHT) && !(config->modes & AIC_MODE_HT)) ||
        !valid_channel(config, &config->channel))
        return AIC_AP_E_PARAMETER;
    *c = *config;
    if (!c->max_stations)
        c->max_stations = AIC_AP_STATIONS;
    if (!c->beacon_interval)
        c->beacon_interval = 100;
    if (!c->dtim_period)
        c->dtim_period = 2;
    return AIC_AP_OK;
}

int aic_ap_init(aic_ap *ap, const aic_ap_ops *ops, void *owner,
                const aic_ap_config *config)
{
    if (!ap || !ops || !ops->send || !ops->now || !ops->set_timer ||
        !ops->send_frame)
        return AIC_AP_E_PARAMETER;
    memset(ap, 0, sizeof(*ap));
    ap->ops = ops;
    ap->owner = owner;
    return config ? aic_ap_configure(ap, config) : AIC_AP_OK;
}

int aic_ap_start(aic_ap *ap)
{
    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (ap->state != AIC_AP_STOPPED)
        return AIC_AP_E_STATE;
    if (!ap->config.ssid.length)
        return AIC_AP_E_PARAMETER;
    memset(ap->stations, 0, sizeof(ap->stations));
    memset(&ap->group_sleep, 0, sizeof(ap->group_sleep));
    memset(ap->group_keys, 0, sizeof(ap->group_keys));
    memset(&ap->query, 0, sizeof(ap->query));
    ap->non_erp = ap->non_ht = ap->long_slot = 0;
    /* What the radio did before does not count: the last switch may have been
     * reported while the context had another owner. */
    ap->current_context = CONTEXT_UNKNOWN;
    ap->csa_hold = ap->absent = 0;
    ap->beacon_due = 0;
    ap->probes = ap->answers = 0;
    memset(ap->shown, 0, sizeof(ap->shown));
    ap->goodbye.waits = 0;
    ap->stop_requested = ap->start_failed = 0;
    if (!beacon_fits(ap))
        return AIC_AP_E_PARAMETER;
    ap->step = STEP_ADD_IF;
    ap->state = AIC_AP_STARTING;
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_stop(aic_ap *ap)
{
    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (ap->state == AIC_AP_STOPPED || ap->stop_requested)
        return AIC_AP_E_STATE;
    ap->stop_requested = 1;
    if (ap->state == AIC_AP_RUNNING)
        begin_stop(ap);
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_set_ies(aic_ap *ap, int which, const uint8_t *ies, size_t length)
{
    uint8_t before[AIC_AP_IES];
    uint16_t before_length;

    if ((which != AIC_AP_BEACON_IES && which != AIC_AP_PROBE_IES) ||
        (length && !ies) || length > AIC_AP_IES || !well_formed(ies, length))
        return AIC_AP_E_PARAMETER;
    before_length = ap->ies_length[which];
    memcpy(before, ap->ies[which], before_length);
    if (length)
        memcpy(ap->ies[which], ies, length);
    ap->ies_length[which] = (uint16_t)length;
    if (which == AIC_AP_PROBE_IES) {
        if (ap->state == AIC_AP_STARTING || ap->state == AIC_AP_RUNNING)
            show(ap, which);
        return AIC_AP_OK;
    }
    /* Without a configuration aic_ap_start checks it. */
    if (ap->config.ssid.length && !beacon_fits(ap)) {
        memcpy(ap->ies[which], before, before_length);
        ap->ies_length[which] = before_length;
        return AIC_AP_E_PARAMETER;
    }
    if (ap->state == AIC_AP_RUNNING && !ap->move.state) {
        ap->beacon_due = 2;
        pump(ap);
    } else if (ap->state == AIC_AP_STARTING && ap->step >= STEP_BEACON) {
        ap->beacon_due = 2; /* once it runs */
    }
    return AIC_AP_OK;
}

int aic_ap_associate(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                     uint16_t status, const uint8_t *ies, size_t length)
{
    aic_ap_station *s;

    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (!mac || (length && !ies) || length > AIC_AP_IES ||
        !well_formed(ies, length) || status > 0xff)
        return AIC_AP_E_PARAMETER;
    s = lookup(ap, mac);
    if (ap->state != AIC_AP_RUNNING || !s || s->state != AIC_PEER_ASKED)
        return AIC_AP_E_STATE;
    s->armed = 0;
    s->refused = (uint8_t)status;
    build_response(ap, s, status, ies, length);
    if (status)
        send_response(ap, s);
    else
        s->state = AIC_PEER_ADDING;
    pump(ap);
    return AIC_AP_OK;
}

/* Not for one that is leaving already. */
static void send_away(aic_ap *ap, aic_ap_station *s, uint16_t reason)
{
    const uint8_t open = s->port_set;

    if (!s->known || s->remove) {
        send_reason(ap, s->request.mac, AIC_STA_NONE, reason, 0, 0);
        detach(ap, s, reason, 1);
        release_slot(ap, s);
        return;
    }
    detach(ap, s, reason, 1);
    end_sae(ap, s, 1);
    /* The firmware needs the entry until the frame has left. */
    s->remove = 0;
    if (encrypts(s) && ap->ops->choose_key)
        s->port_set = open; /* it has to be closed first */
    s->state = AIC_PEER_LEAVING;
    s->farewell_reason = reason;
    s->farewell_end = ap->ops->now(ap->owner) + farewell_time(ap, s);
    say_farewell(ap, s);
}

int aic_ap_disconnect(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                      uint16_t reason)
{
    aic_ap_station *s;
    size_t i;

    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (!mac)
        return AIC_AP_E_PARAMETER;
    if (ap->state != AIC_AP_RUNNING)
        return AIC_AP_E_STATE;
    if (same(mac, broadcast)) {
        send_reason(ap, broadcast, ap->group_station, reason, 0, signs(ap));
        for (i = 0; i < AIC_AP_STATIONS; i++) {
            s = &ap->stations[i];
            if (s->state == AIC_PEER_FREE || s->state == AIC_PEER_LEAVING)
                continue;
            detach(ap, s, reason, 1);
            release_slot(ap, s);
        }
        pump(ap);
        return AIC_AP_OK;
    }
    s = lookup(ap, mac);
    if (!s || s->state == AIC_PEER_LEAVING)
        return AIC_AP_E_STATE;
    send_away(ap, s, reason);
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_sae_send(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                    const uint8_t *body, size_t length)
{
    uint16_t transaction, status;
    aic_ap_station *s;
    size_t at = 0;
    writer w;

    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (!mac || !body || length < SAE_FIXED || length > AIC_AP_SAE_MAX ||
        get16(body) != AIC_AUTH_SAE)
        return AIC_AP_E_PARAMETER;
    transaction = get16(body + 2);
    status = get16(body + 4);
    if (transaction != SAE_COMMIT && transaction != SAE_CONFIRM)
        return AIC_AP_E_PARAMETER;
    s = lookup(ap, mac);
    if (ap->state != AIC_AP_RUNNING || !s || !s->sae.open)
        return AIC_AP_E_STATE;
    if (status && (transaction != SAE_COMMIT || status != STATUS_SAE_H2E)) {
        begin(ap, &w, ap->scratch, sizeof(ap->scratch), 0xb0, mac);
        put(&w, body, length);
        send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used);
        end_sae(ap, s, 0);
        leave_sae(ap, s);
        pump(ap);
        return AIC_AP_OK;
    }
    if (transaction == SAE_CONFIRM) {
        if (!s->sae.commit_length)
            return AIC_AP_E_STATE;
        at = s->sae.commit_length;
    }
    if (length > sizeof(s->response) - HEADER - at)
        return AIC_AP_E_PARAMETER;
    begin(ap, &w, s->response + at, sizeof(s->response) - at, 0xb0, mac);
    put(&w, body, length);
    s->sae.length = (uint16_t)(at + w.used);
    if (transaction == SAE_COMMIT)
        s->sae.commit_length = s->sae.length;
    s->sae.said = transaction == SAE_CONFIRM;
    set_sae_deadline(ap, s);
    /* If it is lost, the station repeats its own frame and gets this again. */
    send_frame(ap, AIC_STA_NONE, 0, 0, w.data, w.used);
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_sae_done(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                    uint16_t status)
{
    aic_ap_station *s;

    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (!mac)
        return AIC_AP_E_PARAMETER;
    s = lookup(ap, mac);
    if (ap->state != AIC_AP_RUNNING || !s)
        return AIC_AP_E_STATE;
    if (s->sae.open) {
        if (status) {
            refuse_sae(ap, mac, s->sae.heard ? SAE_CONFIRM : SAE_COMMIT,
                       status);
            end_sae(ap, s, 0);
            leave_sae(ap, s);
        } else if (!s->sae.heard) {
            return AIC_AP_E_STATE;
        } else {
            s->sae.accepted = 1;
            set_sae_deadline(ap, s);
        }
    } else if (!s->by_sae || s->proven || s->port || s->key_state) {
        return AIC_AP_E_STATE; /* the handshake has proven the password */
    } else if (status) {
        send_away(ap, s, REASON_NOT_VALID);
    } else {
        s->proven = 1;
    }
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_add_key(aic_ap *ap, const uint8_t *mac, uint8_t index,
                   uint8_t cipher, const uint8_t *key, size_t length)
{
    const int signing = !mac && index >= FIRST_IGTK;
    aic_ap_station *s;

    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (!key || cipher != (signing ? AIC_SUITE_BIP_CMAC : AIC_SUITE_CCMP) ||
        length != 16 ||
        (mac ? index != 0 : !index || index >= AIC_AP_GROUP_KEYS))
        return AIC_AP_E_PARAMETER;
    if (ap->state != AIC_AP_RUNNING || !ap->config.protect ||
        (signing && ap->config.protect < AIC_AP_TRANSITION))
        return AIC_AP_E_STATE;
    if (!mac) {
        if (ap->group_keys[index].pending)
            return AIC_AP_E_BUSY;
        ap->group_keys[index].pending = 1;
        ap->group_keys[index].cipher = cipher;
        ap->group_keys[index].length = (uint8_t)length;
        memcpy(ap->group_keys[index].key, key, length);
        pump(ap);
        return AIC_AP_OK;
    }
    s = lookup(ap, mac);
    if (!s || s->state != AIC_PEER_JOINED)
        return AIC_AP_E_STATE;
    if (s->key_state)
        return AIC_AP_E_BUSY;
    s->key_state = KEY_WAITS;
    s->key_cipher = cipher;
    s->key_length = (uint8_t)length;
    memcpy(s->key, key, length);
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_query(aic_ap *ap, uint8_t station)
{
    const aic_ap_station *s;

    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    s = by_index(ap, station);
    if (ap->state != AIC_AP_RUNNING || !s || !s->announced)
        return AIC_AP_E_STATE;
    if (ap->query.state)
        return AIC_AP_E_BUSY;
    ap->query.state = QUERY_WAITS;
    ap->query.station = station;
    pump(ap);
    return AIC_AP_OK;
}

int aic_ap_move(aic_ap *ap, const aic_ap_channel *channel, uint8_t count)
{
    if (ap->state == AIC_AP_FAILED)
        return AIC_AP_E_DEAD;
    if (!channel || !valid_channel(&ap->config, channel))
        return AIC_AP_E_PARAMETER;
    if (ap->state != AIC_AP_RUNNING)
        return AIC_AP_E_STATE;
    if (ap->move.state)
        return AIC_AP_E_BUSY;
    ap->move.target = *channel;
    /* The vendor's driver replaces 0, "at any time", as well. */
    ap->move.count = count ? count : 2;
    if (ap->move.plain) {
        /* Without a limit of its own: every request that it waits for has one,
         * and that ends the access point. */
        ap->move.state = MOVE_KEPT;
    } else {
        ap->move.state = MOVE_ANNOUNCE;
        ap->beacon_due = 2;
    }
    pump(ap);
    return AIC_AP_OK;
}

/* -------------------------------------------------------------- events --- */

static void on_moved(aic_ap *ap, uint8_t status, uint8_t context)
{
    int ok = !status;

    ap->move.state = MOVE_NONE;
    ap->move.plain = 1;
    if (ok) {
        ap->context = context;
        ap->config.channel = ap->move.target;
        ap->current_context = context;
    }
    /* Either way the announcement has to go. */
    ap->beacon_due = 2;
    ap->csa_hold = 0;
    refresh_protection(ap);
    refresh_channel(ap);
    if (ap->ops->moved)
        ap->ops->moved(ap->owner, ok);
}

/* 0: malformed. */
static int indication(aic_ap *ap, uint16_t id, const uint8_t *in,
                      size_t length)
{
    aic_ps_change change;
    aic_traffic_request traffic;
    aic_channel_switch channel;
    aic_ap_station *s;
    uint8_t vif, a, b;

    switch (id) {
    case AIC_MM_PS_CHANGE_IND:
        if (!aic_get_ps_change(in, length, &change))
            return 0;
        s = by_index(ap, change.station);
        if (ap->on_air && change.station == ap->group_station)
            change_sleep(ap, &ap->group_sleep, change.station, change.asleep);
        else if (s && s->announced)
            change_sleep(ap, &s->sleep, change.station, change.asleep);
        else if (ap->active.kind == K_PEER_ADD &&
                 change.station < AIC_STATION_MAX)
            /* It can overtake the confirmation. */
            ap->early_sleep[change.station] = change.asleep;
        return 1;
    case AIC_MM_TRAFFIC_REQ_IND:
        if (!aic_get_traffic_request(in, length, &traffic))
            return 0;
        traffic_request(ap, &traffic);
        return 1;
    case AIC_MM_APM_STALOSS_IND:
        if (!aic_get_peer_lost(in, length, &vif, &a))
            return 0;
        s = by_index(ap, a);
        if (vif == ap->vif && s && s->state != AIC_PEER_LEAVING) {
            detach(ap, s, REASON_INACTIVE, 0);
            release_slot(ap, s);
        }
        return 1;
    case AIC_MM_CHANNEL_PRE_SWITCH_IND:
        if (!aic_get_channel_pre_switch(in, length, &a))
            return 0;
        if (a == ap->context)
            ap->current_context = CONTEXT_AWAY;
        refresh_channel(ap);
        return 1;
    case AIC_MM_CHANNEL_SWITCH_IND:
        if (!aic_get_channel_switch(in, length, &channel))
            return 0;
        ap->current_context = channel.remain_on_channel
                                  ? (uint8_t)CONTEXT_AWAY : channel.context;
        refresh_channel(ap);
        return 1;
    case AIC_MM_CSA_TRAFFIC_IND:
        if (!aic_get_csa_traffic(in, length, &vif, &a))
            return 0;
        if (vif == ap->vif && ap->on_air) {
            ap->csa_hold = !a;
            refresh_channel(ap);
        }
        return 1;
    case AIC_MM_CSA_FINISH_IND:
        if (!aic_get_csa_finish(in, length, &vif, &a, &b))
            return 0;
        if (vif == ap->vif && ap->move.state == MOVE_COUNTING)
            on_moved(ap, a, b);
        return 1;
    case AIC_MM_P2P_VIF_PS_CHANGE_IND:
        if (length < 2 || in[0] >= AIC_VIF_COUNT)
            return 0;
        if (in[0] == ap->vif && ap->on_air) {
            ap->absent = in[1] != 0;
            refresh_channel(ap);
        }
        return 1;
    default:
        return 1; /* not for an access point */
    }
}

void aic_ap_on_event(aic_ap *ap, uint16_t id, const uint8_t *payload,
                     size_t length)
{
    if (length && !payload) {
        ap->ignored++;
        return;
    }
    if (ap->active.kind && id == ap->active.confirm)
        confirmed(ap, payload, length);
    else if (!indication(ap, id, payload, length))
        ap->ignored++;
    if (ap->state != AIC_AP_STOPPED && ap->state != AIC_AP_FAILED)
        pump(ap);
}

void aic_ap_on_timeout(aic_ap *ap)
{
    uint32_t now;
    size_t i;

    if (ap->state == AIC_AP_STOPPED || ap->state == AIC_AP_FAILED)
        return;
    now = ap->ops->now(ap->owner);
    if (ap->active.kind && expired(now, ap->active.deadline)) {
        fail(ap, AIC_AP_FAIL_TIMEOUT, ap->active.id);
        pump(ap);
        return;
    }
    if (ap->speech.slot && expired(now, ap->speech.deadline))
        speech_failed(ap);
    for (i = 0; i < AIC_AP_STATIONS; i++) {
        aic_ap_station *s = &ap->stations[i];

        if (s->sae.open && expired(now, s->sae.deadline)) {
            end_sae(ap, s, 1);
            leave_sae(ap, s);
        }
        if (s->sa_query.state == SA_ASKING && expired(now, s->sa_query.again))
            ask_sa_query(ap, s, now);
        if (!s->armed || !expired(now, s->deadline))
            continue;
        if (s->state == AIC_PEER_ANSWERED) {
            answered(ap, s, 0);
        } else if (s->state == AIC_PEER_LEAVING && s->unheard &&
                   !expired(now, s->farewell_end)) {
            say_farewell(ap, s);
        } else {
            /* No decision came, or the last frame has not been confirmed. */
            if (s->state != AIC_PEER_LEAVING)
                detach(ap, s, REASON_LEAVING, 1);
            s->armed = 0;
            release_slot(ap, s);
        }
    }
    if (ap->goodbye.waits && expired(now, ap->goodbye.deadline))
        ap->goodbye.waits = 0;
    if (ap->move.state == MOVE_COUNTING && expired(now, ap->move.deadline))
        on_moved(ap, 1, 0);
    pump(ap);
}

void aic_ap_on_bus_error(aic_ap *ap)
{
    int known = ap->state != AIC_AP_STOPPED && ap->state != AIC_AP_FAILED;

    fail(ap, AIC_AP_FAIL_BUS, 0);
    if (known)
        pump(ap);
}

/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_p2p.h"
#include "aic_data.h"
#include <string.h>

enum { HEADER = 24, ELEMENT_MAX = 251, STAY_ANSWERS = 32 };
enum { K_NONE = 0, K_ADD_IF, K_REMAIN, K_CANCEL, K_REMOVE_IF };
enum { JOB_NONE = 0, JOB_WAITS, JOB_IN_FLIGHT, JOB_DWELLS };
enum { DISCOVERY_NONE = 0, DISCOVERY_SEARCH, DISCOVERY_SEARCHING,
       DISCOVERY_LISTEN, DISCOVERY_LISTENING, DISCOVERY_PAUSE };
/* The lowest byte of a frame's token; the rest is a number. */
enum { TOKEN_JOB = 1, TOKEN_ANSWER = 2 };

static const uint8_t p2p_type[4] = {0x50, 0x6f, 0x9a, 0x09};
static const uint8_t wsc_type[4] = {0x00, 0x50, 0xf2, 0x04};
static const uint8_t wildcard[7] = {'D', 'I', 'R', 'E', 'C', 'T', '-'};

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

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | ((uint32_t)get16(p + 2) << 16);
}

/* ------------------------------------------------------------ messages --- */

static size_t remain_size(aic_abi abi)
{
    return abi >= AIC_ABI_PCIE ? AIC_REMAIN_SIZE_PCIE : AIC_REMAIN_SIZE;
}

size_t aic_put_remain(uint8_t *out, size_t capacity, aic_abi abi, uint8_t vif,
                      const aic_channel *channel, uint32_t duration_ms)
{
    size_t size;

    if (!out || !channel || abi >= AIC_ABI_COUNT || vif >= AIC_VIF_COUNT)
        return 0;
    size = remain_size(abi);
    if (capacity < size)
        return 0;
    memset(out, 0, size);
    out[1] = vif;
    out[2] = channel->band;
    put16(out + 4, channel->frequency);
    put16(out + 6, channel->frequency); /* 20 MHz: its own centre */
    put32(out + 12, duration_ms);
    if (abi >= AIC_ABI_PCIE) {
        out[10] = (uint8_t)channel->max_power;
        out[11] = channel->flags;
    } else {
        out[16] = (uint8_t)channel->max_power;
    }
    return size;
}

size_t aic_put_remain_cancel(uint8_t *out, size_t capacity, aic_abi abi)
{
    size_t size;

    if (!out || abi >= AIC_ABI_COUNT)
        return 0;
    size = remain_size(abi);
    if (capacity < size)
        return 0;
    memset(out, 0, size);
    out[0] = 1;
    return size;
}

size_t aic_put_noa(uint8_t *out, size_t capacity, uint8_t vif, uint8_t count,
                   uint16_t interval, uint16_t duration, int dynamic)
{
    if (!out || capacity < AIC_NOA_SIZE || vif >= AIC_VIF_COUNT)
        return 0;
    /* The vendor lets the first absence begin 10 TU before the end of the
     * first interval, which has to be in the future. */
    if (count && (!duration || interval < duration + 10u))
        return 0;
    memset(out, 0, AIC_NOA_SIZE);
    out[0] = vif;
    out[2] = count;
    if (count) {
        out[3] = dynamic ? 1 : 0;
        put32(out + 4, duration * 1024u);
        put32(out + 8, interval * 1024u);
        put32(out + 12, (interval - duration - 10u) * 1024u);
    }
    return AIC_NOA_SIZE;
}

size_t aic_put_oppps(uint8_t *out, size_t capacity, uint8_t vif,
                     uint8_t window)
{
    if (!out || capacity < AIC_OPPPS_SIZE || vif >= AIC_VIF_COUNT ||
        window > 127)
        return 0;
    out[0] = vif;
    out[1] = window;
    return AIC_OPPPS_SIZE;
}

int aic_get_remain(const uint8_t *in, size_t length, uint8_t *status)
{
    if (!in || !status || length < 3)
        return 0;
    *status = in[1];
    return 1;
}

int aic_get_remain_expired(const uint8_t *in, size_t length, uint8_t *vif)
{
    /* PCIe adds the frequency. */
    if (!in || !vif || length < 2)
        return 0;
    *vif = in[0];
    return 1;
}

int aic_get_noa_update(const uint8_t *in, size_t length, aic_noa_update *u)
{
    if (!in || !u || length < AIC_NOA_SIZE || in[0] >= AIC_VIF_COUNT)
        return 0;
    u->vif = in[0];
    u->instance = in[1];
    u->type = in[2];
    u->count = in[3];
    u->duration_us = get32(in + 4);
    u->interval_us = get32(in + 8);
    u->start = get32(in + 12);
    return 1;
}

int aic_p2p_features(aic_abi abi, uint32_t features)
{
    uint32_t first = abi == AIC_ABI_USB ? 13 : 6;

    return (int)((features >> first) & (AIC_FEATURE_P2P | AIC_FEATURE_P2P_GO));
}

/* ------------------------------------------------------------ elements --- */

typedef struct {
    uint8_t *out;
    size_t capacity, used;
    size_t length_at; /* of the current element, 0: none is open */
    int bad;
} writer;

/* Attributes may be split anywhere between elements of 251 bytes. */
static void put_byte(writer *w, uint32_t value)
{
    if (!w->length_at || w->out[w->length_at] == ELEMENT_MAX + 4) {
        if (w->bad || w->capacity - w->used < 6) {
            w->bad = 1;
            return;
        }
        w->out[w->used] = 221;
        w->out[w->used + 1] = 4;
        memcpy(w->out + w->used + 2, p2p_type, 4);
        w->length_at = w->used + 1;
        w->used += 6;
    }
    if (w->bad || w->used == w->capacity) {
        w->bad = 1;
        return;
    }
    w->out[w->used++] = (uint8_t)value;
    w->out[w->length_at]++;
}

static void put(writer *w, const uint8_t *data, size_t length)
{
    while (length--)
        put_byte(w, *data++);
}

static void begin(writer *w, uint8_t id, size_t length)
{
    put_byte(w, id);
    put_byte(w, (uint32_t)length);
    put_byte(w, (uint32_t)(length >> 8));
}

static void put_channel(writer *w, uint8_t id, const aic_p2p_channel *c)
{
    begin(w, id, 5);
    put(w, c->country, 3);
    put_byte(w, c->operating_class);
    put_byte(w, c->number);
}

static void put_attributes(writer *w, const aic_p2p_info *i)
{
    uint8_t p[5];

#define HAS(id) (i->present & (1u << (id)))
    if (HAS(AIC_P2P_STATUS)) {
        begin(w, AIC_P2P_STATUS, 1);
        put_byte(w, i->status);
    }
    if (HAS(AIC_P2P_MINOR_REASON)) {
        begin(w, AIC_P2P_MINOR_REASON, 1);
        put_byte(w, i->minor_reason);
    }
    if (HAS(AIC_P2P_CAPABILITY)) {
        begin(w, AIC_P2P_CAPABILITY, 2);
        put_byte(w, i->device_capability);
        put_byte(w, i->group_capability);
    }
    if (HAS(AIC_P2P_DEVICE_ID)) {
        begin(w, AIC_P2P_DEVICE_ID, 6);
        put(w, i->device_id, 6);
    }
    if (HAS(AIC_P2P_GO_INTENT)) {
        begin(w, AIC_P2P_GO_INTENT, 1);
        put_byte(w, (uint32_t)i->go_intent << 1 | (i->tie_breaker ? 1u : 0u));
    }
    if (HAS(AIC_P2P_CONFIG_TIMEOUT)) {
        begin(w, AIC_P2P_CONFIG_TIMEOUT, 2);
        put_byte(w, i->go_timeout);
        put_byte(w, i->client_timeout);
    }
    if (HAS(AIC_P2P_LISTEN_CHANNEL))
        put_channel(w, AIC_P2P_LISTEN_CHANNEL, &i->listen);
    if (HAS(AIC_P2P_GROUP_BSSID)) {
        begin(w, AIC_P2P_GROUP_BSSID, 6);
        put(w, i->group_bssid, 6);
    }
    if (HAS(AIC_P2P_LISTEN_TIMING)) {
        begin(w, AIC_P2P_LISTEN_TIMING, 4);
        put16(p, i->listen_period);
        put16(p + 2, i->listen_interval);
        put(w, p, 4);
    }
    if (HAS(AIC_P2P_INTERFACE_ADDRESS)) {
        begin(w, AIC_P2P_INTERFACE_ADDRESS, 6);
        put(w, i->interface_address, 6);
    }
    if (HAS(AIC_P2P_CHANNEL_LIST)) {
        begin(w, AIC_P2P_CHANNEL_LIST, i->channel_list_length);
        put(w, i->channel_list, i->channel_list_length);
    }
    if (HAS(AIC_P2P_DEVICE_INFO)) {
        size_t types = 8u * i->device.secondary_count;

        begin(w, AIC_P2P_DEVICE_INFO, 21 + types + i->device.name_length);
        put(w, i->device.address, 6);
        put_byte(w, (uint32_t)i->device.config_methods >> 8);
        put_byte(w, i->device.config_methods);
        put(w, i->device.type, 8);
        put_byte(w, i->device.secondary_count);
        put(w, i->device.secondary_types, types);
        /* The name is a WSC attribute, big endian. */
        p[0] = 0x10;
        p[1] = 0x11;
        p[2] = 0;
        p[3] = i->device.name_length;
        put(w, p, 4);
        put(w, i->device.name, i->device.name_length);
    }
    if (HAS(AIC_P2P_GROUP_ID)) {
        begin(w, AIC_P2P_GROUP_ID, 6u + i->group.ssid.length);
        put(w, i->group.address, 6);
        put(w, i->group.ssid.bytes, i->group.ssid.length);
    }
    if (HAS(AIC_P2P_OPERATING_CHANNEL))
        put_channel(w, AIC_P2P_OPERATING_CHANNEL, &i->operating);
    if (HAS(AIC_P2P_INVITATION_FLAGS)) {
        begin(w, AIC_P2P_INVITATION_FLAGS, 1);
        put_byte(w, i->invitation_flags);
    }
#undef HAS
}

static int writable(const aic_p2p_info *i)
{
    enum { ALL = 1u << AIC_P2P_STATUS | 1u << AIC_P2P_MINOR_REASON |
                 1u << AIC_P2P_CAPABILITY | 1u << AIC_P2P_DEVICE_ID |
                 1u << AIC_P2P_GO_INTENT | 1u << AIC_P2P_CONFIG_TIMEOUT |
                 1u << AIC_P2P_LISTEN_CHANNEL | 1u << AIC_P2P_GROUP_BSSID |
                 1u << AIC_P2P_LISTEN_TIMING |
                 1u << AIC_P2P_INTERFACE_ADDRESS |
                 1u << AIC_P2P_CHANNEL_LIST | 1u << AIC_P2P_DEVICE_INFO |
                 1u << AIC_P2P_GROUP_ID | 1u << AIC_P2P_OPERATING_CHANNEL |
                 1u << AIC_P2P_INVITATION_FLAGS };

    if (!i->present || (i->present & ~(uint32_t)ALL) || i->go_intent > 15 ||
        i->group.ssid.length > AIC_SSID_MAX || i->device.name_length > 32 ||
        i->channel_list_length > 512)
        return 0;
    if ((i->present & 1u << AIC_P2P_CHANNEL_LIST) &&
        (!i->channel_list || i->channel_list_length < 3))
        return 0;
    if ((i->present & 1u << AIC_P2P_DEVICE_INFO) &&
        ((i->device.secondary_count && !i->device.secondary_types) ||
         (i->device.name_length && !i->device.name)))
        return 0;
    return 1;
}

size_t aic_p2p_put_elements(uint8_t *out, size_t capacity,
                            const aic_p2p_info *info)
{
    writer w;

    if (!out || !info || !writable(info))
        return 0;
    memset(&w, 0, sizeof(w));
    w.out = out;
    w.capacity = capacity;
    put_attributes(&w, info);
    return w.bad ? 0 : w.used;
}

size_t aic_p2p_put_action(uint8_t *out, size_t capacity,
                          const aic_p2p_info *info, const uint8_t *ies,
                          size_t length)
{
#define BIT_OF(id) (1u << (id))
    /* What the Wi-Fi Direct specification demands in every case. More depends
     * on the result of a negotiation and is left to the caller. */
    static const uint32_t needed[9] = {
        BIT_OF(AIC_P2P_CAPABILITY) | BIT_OF(AIC_P2P_GO_INTENT) |
            BIT_OF(AIC_P2P_CONFIG_TIMEOUT) | BIT_OF(AIC_P2P_LISTEN_CHANNEL) |
            BIT_OF(AIC_P2P_INTERFACE_ADDRESS) | BIT_OF(AIC_P2P_CHANNEL_LIST) |
            BIT_OF(AIC_P2P_DEVICE_INFO) | BIT_OF(AIC_P2P_OPERATING_CHANNEL),
        BIT_OF(AIC_P2P_STATUS) | BIT_OF(AIC_P2P_CAPABILITY) |
            BIT_OF(AIC_P2P_GO_INTENT) | BIT_OF(AIC_P2P_CONFIG_TIMEOUT) |
            BIT_OF(AIC_P2P_INTERFACE_ADDRESS) | BIT_OF(AIC_P2P_CHANNEL_LIST) |
            BIT_OF(AIC_P2P_DEVICE_INFO),
        BIT_OF(AIC_P2P_STATUS) | BIT_OF(AIC_P2P_CAPABILITY) |
            BIT_OF(AIC_P2P_CHANNEL_LIST),
        BIT_OF(AIC_P2P_CONFIG_TIMEOUT) | BIT_OF(AIC_P2P_INVITATION_FLAGS) |
            BIT_OF(AIC_P2P_CHANNEL_LIST) | BIT_OF(AIC_P2P_GROUP_ID) |
            BIT_OF(AIC_P2P_DEVICE_INFO),
        BIT_OF(AIC_P2P_STATUS) | BIT_OF(AIC_P2P_CONFIG_TIMEOUT),
        BIT_OF(AIC_P2P_CAPABILITY) | BIT_OF(AIC_P2P_DEVICE_ID),
        BIT_OF(AIC_P2P_STATUS),
        BIT_OF(AIC_P2P_CAPABILITY) | BIT_OF(AIC_P2P_DEVICE_INFO),
        0}; /* a provision discovery response has only the WSC element */
#undef BIT_OF
    size_t used = 0;

    if (!out || !info || info->subtype > AIC_P2P_PROVISION_RESPONSE ||
        (info->present & needed[info->subtype]) != needed[info->subtype] ||
        !info->dialog_token || (length && !ies) || capacity < 8)
        return 0;
    out[0] = 4; /* public action */
    out[1] = 9; /* vendor specific */
    memcpy(out + 2, p2p_type, 4);
    out[6] = info->subtype;
    out[7] = info->dialog_token;
    if (info->present) {
        used = aic_p2p_put_elements(out + 8, capacity - 8, info);
        if (!used)
            return 0;
    }
    if (length > capacity - 8 - used)
        return 0;
    if (length)
        memcpy(out + 8 + used, ies, length);
    return 8 + used + length;
}

static int read_channel(aic_p2p_channel *c, const uint8_t *p, size_t length)
{
    if (length < 5)
        return 0;
    memcpy(c->country, p, 3);
    c->operating_class = p[3];
    c->number = p[4];
    return 1;
}

static int read_device(aic_p2p_info *i, const uint8_t *p, size_t length)
{
    size_t types;

    if (length < 21)
        return 0;
    memcpy(i->device.address, p, 6);
    i->device.config_methods = (uint16_t)((uint32_t)p[6] << 8 | p[7]);
    memcpy(i->device.type, p + 8, 8);
    i->device.secondary_count = p[16];
    types = 8u * p[16];
    if (length < 21 + types)
        return 0;
    i->device.secondary_types = p + 17;
    p += 17 + types;
    if (p[0] != 0x10 || p[1] != 0x11 || p[2] || p[3] > 32 ||
        length < 21 + types + p[3])
        return 0;
    i->device.name_length = p[3];
    i->device.name = p + 4;
    return 1;
}

/* 1: read; 0: malformed. An attribute that is not known is skipped. */
static int read_attribute(aic_p2p_info *i, uint8_t id, const uint8_t *p,
                          size_t length)
{
    /* The first one counts. */
    if (id > AIC_P2P_INVITATION_FLAGS || (i->present & 1u << id))
        return 1;
    switch (id) {
    case AIC_P2P_STATUS:
        if (length < 1)
            return 0;
        i->status = p[0];
        break;
    case AIC_P2P_MINOR_REASON:
        if (length < 1)
            return 0;
        i->minor_reason = p[0];
        break;
    case AIC_P2P_CAPABILITY:
        if (length < 2)
            return 0;
        i->device_capability = p[0];
        i->group_capability = p[1];
        break;
    case AIC_P2P_DEVICE_ID:
        if (length < 6)
            return 0;
        memcpy(i->device_id, p, 6);
        break;
    case AIC_P2P_GO_INTENT:
        if (length < 1 || (p[0] >> 1) > 15)
            return 0;
        i->go_intent = p[0] >> 1;
        i->tie_breaker = p[0] & 1;
        break;
    case AIC_P2P_CONFIG_TIMEOUT:
        if (length < 2)
            return 0;
        i->go_timeout = p[0];
        i->client_timeout = p[1];
        break;
    case AIC_P2P_LISTEN_CHANNEL:
        if (!length)
            return 1; /* some devices send it empty */
        if (!read_channel(&i->listen, p, length))
            return 0;
        break;
    case AIC_P2P_GROUP_BSSID:
        if (length < 6)
            return 0;
        memcpy(i->group_bssid, p, 6);
        break;
    case AIC_P2P_LISTEN_TIMING:
        if (length < 4)
            return 0;
        i->listen_period = get16(p);
        i->listen_interval = get16(p + 2);
        break;
    case AIC_P2P_INTERFACE_ADDRESS:
        if (length < 6)
            return 0;
        memcpy(i->interface_address, p, 6);
        break;
    case AIC_P2P_CHANNEL_LIST:
        if (length < 3)
            return 0;
        i->channel_list = p;
        i->channel_list_length = (uint16_t)length;
        break;
    case AIC_P2P_DEVICE_INFO:
        if (!read_device(i, p, length))
            return 0;
        break;
    case AIC_P2P_GROUP_ID:
        if (length < 6 || length > 6 + AIC_SSID_MAX)
            return 0;
        memcpy(i->group.address, p, 6);
        i->group.ssid.length = (uint8_t)(length - 6);
        memcpy(i->group.ssid.bytes, p + 6, length - 6);
        break;
    case AIC_P2P_OPERATING_CHANNEL:
        if (!length)
            return 1;
        if (!read_channel(&i->operating, p, length))
            return 0;
        break;
    case AIC_P2P_INVITATION_FLAGS:
        if (length < 1)
            return 0;
        i->invitation_flags = p[0];
        break;
    default:
        return 1;
    }
    i->present |= 1u << id;
    return 1;
}

int aic_p2p_get_elements(aic_p2p_info *info, const uint8_t *ies, size_t length,
                         uint8_t *scratch, size_t capacity)
{
    size_t used = 0, at = 0, size;
    int found = 0;

    if (!info || (length && !ies) || (capacity && !scratch))
        return 0;
    memset(info, 0, sizeof(*info));
    while (length) {
        if (length < 2 || ies[1] > length - 2)
            return 0;
        size = ies[1];
        if (ies[0] == 221 && size >= 4 && !memcmp(ies + 2, p2p_type, 4)) {
            if (size - 4 > capacity - used)
                return 0;
            memcpy(scratch + used, ies + 6, size - 4);
            used += size - 4;
            found = 1;
        }
        ies += 2 + size;
        length -= 2 + size;
    }
    while (at < used) {
        if (used - at < 3)
            return 0;
        size = get16(scratch + at + 1);
        if (size > used - at - 3 ||
            !read_attribute(info, scratch[at], scratch + at + 3, size))
            return 0;
        at += 3 + size;
    }
    return found;
}

int aic_p2p_get_action(aic_p2p_info *info, const uint8_t *body, size_t length,
                       const uint8_t **ies, size_t *ies_length,
                       uint8_t *scratch, size_t capacity)
{
    if (!info || !body || length < 8 || body[0] != 4 || body[1] != 9 ||
        memcmp(body + 2, p2p_type, 4) || body[6] > AIC_P2P_PROVISION_RESPONSE)
        return 0;
    if (!aic_p2p_get_elements(info, body + 8, length - 8, scratch, capacity) &&
        body[6] != AIC_P2P_PROVISION_RESPONSE)
        return 0;
    info->subtype = body[6];
    info->dialog_token = body[7];
    if (ies)
        *ies = body + 8;
    if (ies_length)
        *ies_length = length - 8;
    return 1;
}

/* Without what does not fit at the end: one bad byte there must not hide a
 * device. */
static size_t whole_elements(const uint8_t *ies, size_t length)
{
    size_t at = 0;

    while (length - at >= 2 && ies[at + 1] <= length - at - 2)
        at += 2 + (size_t)ies[at + 1];
    return at;
}

/* What is there and which attributes; an attribute may continue in the next
 * P2P element. */
static unsigned survey(const uint8_t *ies, size_t length, uint32_t *present)
{
    size_t whole = whole_elements(ies, length), at, i;
    uint8_t header[3];
    uint32_t left = 0;
    unsigned found = whole == length ? 0u : (unsigned)AIC_P2P_HAS_DAMAGE;
    unsigned have = 0;

    *present = 0;
    for (at = 0; at < whole; at += 2 + (size_t)ies[at + 1]) {
        const uint8_t *e = ies + at;

        if (!e[0] && e[1] == sizeof(wildcard) &&
            !memcmp(e + 2, wildcard, sizeof(wildcard)))
            found |= AIC_P2P_HAS_NAME;
        if (e[0] != 221 || e[1] < 4)
            continue;
        if (!memcmp(e + 2, wsc_type, 4))
            found |= AIC_P2P_HAS_WSC;
        if (memcmp(e + 2, p2p_type, 4))
            continue;
        found |= AIC_P2P_HAS_P2P;
        for (i = 6; i < 2 + (size_t)e[1]; i++) {
            if (left) {
                left--;
                continue;
            }
            header[have++] = e[i];
            if (have < 3)
                continue;
            have = 0;
            left = get16(header + 1);
            if (header[0] < 32)
                *present |= 1u << header[0];
        }
    }
    if (left || have)
        found |= AIC_P2P_HAS_DAMAGE;
    return found;
}

unsigned aic_p2p_look(const uint8_t *ies, size_t length)
{
    uint32_t present;
    unsigned found;

    if (!ies || !length)
        return 0;
    found = survey(ies, length, &present);
    if (present & 1u << AIC_P2P_CAPABILITY)
        found |= AIC_P2P_HAS_CAPABILITY;
    if (present & 1u << AIC_P2P_LISTEN_CHANNEL)
        found |= AIC_P2P_HAS_LISTEN;
    if (present & (1u << AIC_P2P_DEVICE_INFO | 1u << AIC_P2P_DEVICE_ID))
        found |= AIC_P2P_HAS_DEVICE;
    return found;
}

size_t aic_p2p_complete(uint8_t *out, size_t capacity, const uint8_t *ies,
                        size_t length, const aic_p2p_info *ours)
{
    aic_p2p_info missing;
    uint32_t present = 0;
    size_t more;

    if (!out || !ours || (length && !ies) || length > capacity ||
        (length && survey(ies, length, &present) & AIC_P2P_HAS_DAMAGE))
        return 0;
    if (length)
        memmove(out, ies, length);
    missing = *ours;
    missing.present &= ~present;
    if (!missing.present)
        return length;
    more = aic_p2p_put_elements(out + length, capacity - length, &missing);
    return more ? length + more : 0;
}

/* ------------------------------------------------------------- machine --- */

static int expired(uint32_t now, uint32_t at)
{
    return now - at < 0x80000000u;
}

static uint32_t time_now(const aic_p2p *p)
{
    return p->ops->now(p->owner);
}

static const aic_channel *known_channel(const aic_p2p *p, uint16_t frequency)
{
    size_t i;

    for (i = 0; i < p->config.channel_count; i++)
        if (p->config.channels[i].frequency == frequency)
            return p->config.channels[i].flags & AIC_CHANNEL_DISABLED
                       ? NULL : &p->config.channels[i];
    return NULL;
}

/* One to send on without having been asked. */
static const aic_channel *find_channel(const aic_p2p *p, uint16_t frequency)
{
    const aic_channel *channel = known_channel(p, frequency);

    return channel && !channel->flags ? channel : NULL;
}

static int finding(const aic_p2p *p)
{
    return p->discovery.what.find_ms && !p->discovery.scan_phase;
}

static void end_job(aic_p2p *p, int result)
{
    int owed = p->job.state == JOB_WAITS || p->job.state == JOB_IN_FLIGHT;

    p->job.state = JOB_NONE;
    if (owed && p->ops->sent)
        p->ops->sent(p->owner, result);
}

static void end_discovery(aic_p2p *p, int aborted)
{
    if (p->discovery.state == DISCOVERY_NONE)
        return;
    p->discovery.state = DISCOVERY_NONE;
    if (p->ops->discovered)
        p->ops->discovered(p->owner, aborted);
}

static void end_round(aic_p2p *p)
{
    if (p->discovery.round < 255)
        p->discovery.round++;
    if (p->discovery.what.rounds &&
        p->discovery.round >= p->discovery.what.rounds) {
        end_discovery(p, 0);
        return;
    }
    p->discovery.state = DISCOVERY_PAUSE;
    p->discovery.scan_phase = 0;
    p->discovery.find_running = 0;
    p->discovery.next = time_now(p) + p->discovery.what.pause_ms;
}

/* The find phase has had its time. */
static void end_finding(aic_p2p *p)
{
    if (p->discovery.what.frequency_count) {
        p->discovery.scan_phase = 1;
        p->discovery.state = DISCOVERY_SEARCH;
    } else {
        end_round(p);
    }
}

/* A search and the listening behind it are over. */
static void end_turn(aic_p2p *p)
{
    if (!finding(p))
        end_round(p);
    else if (expired(time_now(p), p->discovery.find_until))
        end_finding(p);
    else
        p->discovery.state = DISCOVERY_SEARCH;
}

static void tell_stay(aic_p2p *p, uint8_t what)
{
    aic_p2p_stay_report *r = &p->stay.report;
    uint32_t now = time_now(p);

    r->event = what;
    r->purpose = p->stay.purpose;
    r->frequency = p->stay.frequency;
    r->asked_ms = p->stay.duration;
    if (!r->there)
        r->wait_ms = now - p->stay.requested_at;
    else
        r->on_ms = now - p->stay.began_at;
    if (p->ops->stay)
        p->ops->stay(p->owner, r);
}

static void end_stay(aic_p2p *p, uint8_t how)
{
    if (p->stay.cancelled && how == AIC_P2P_STAY_ENDED)
        how = AIC_P2P_STAY_CANCELLED;
    tell_stay(p, how);
    p->stay.state = AIC_STAY_NONE;
    if (p->discovery.state == DISCOVERY_LISTENING)
        end_turn(p);
}

static void stay_begins(aic_p2p *p, uint8_t implied)
{
    uint32_t now = time_now(p);

    p->stay.report.wait_ms = now - p->stay.requested_at;
    p->stay.report.there = 1;
    p->stay.report.implied = implied;
    p->stay.began_at = now;
    p->stay.state = AIC_STAY_ON;
    p->stay.until = now + p->stay.duration;
    p->stay.deadline = p->stay.until + AIC_P2P_STAY_EXTRA_MS;
    tell_stay(p, AIC_P2P_STAY_BEGINS);
}

static void fail(aic_p2p *p, int reason, uint32_t detail)
{
    if (p->state == AIC_P2P_STOPPED || p->state == AIC_P2P_FAILED)
        return;
    p->state = AIC_P2P_FAILED;
    memset(&p->active, 0, sizeof(p->active));
    if (p->stay.state != AIC_STAY_NONE)
        tell_stay(p, AIC_P2P_STAY_LOST);
    p->stay.state = AIC_STAY_NONE;
    p->availability.on = 0;
    p->vif_added = 0;
    end_job(p, AIC_P2P_ABORTED);
    end_discovery(p, 1);
    if (p->ops->failed)
        p->ops->failed(p->owner, reason, detail);
}

static void issue(aic_p2p *p, uint8_t kind, uint16_t id,
                  const uint8_t *payload, size_t length)
{
    p->active.kind = kind;
    p->active.id = id;
    p->active.confirm = (uint16_t)(id + 1);
    p->active.deadline = time_now(p) + AIC_P2P_COMMAND_MS;
    if (!length ||
        !p->ops->send(p->owner, id, p->active.confirm, payload, length))
        fail(p, AIC_P2P_FAIL_SEND, id);
}

static void request_stay(aic_p2p *p, uint8_t purpose, uint16_t frequency,
                         uint32_t duration)
{
    uint8_t payload[AIC_REMAIN_SIZE];
    const aic_channel *channel = find_channel(p, frequency);

    if (duration < AIC_P2P_STAY_MIN_MS)
        duration = AIC_P2P_STAY_SHORT_MS;
    if (duration > AIC_P2P_STAY_MAX_MS)
        duration = AIC_P2P_STAY_MAX_MS;
    p->stay.state = AIC_STAY_REQUESTED;
    p->stay.purpose = purpose;
    p->stay.answers = 0;
    p->stay.duration = duration;
    p->stay.frequency = frequency;
    p->stay.number++;
    p->stay.cancelled = 0;
    memset(&p->stay.report, 0, sizeof(p->stay.report));
    p->stay.report.outside = p->outside;
    p->outside = 0;
    p->stay.requested_at = time_now(p);
    p->stay.deadline = p->stay.requested_at + duration + AIC_P2P_STAY_EXTRA_MS;
    /* The operations have checked the channel. */
    issue(p, K_REMAIN, AIC_MM_REMAIN_ON_CHANNEL_REQ, payload,
          aic_put_remain(payload, sizeof(payload), p->config.abi, p->vif,
                         channel, duration));
}

static void cancel_stay(aic_p2p *p)
{
    uint8_t payload[AIC_REMAIN_SIZE];

    p->stay.state = AIC_STAY_ENDING;
    p->stay.cancelled = 1;
    p->stay.deadline = time_now(p) + AIC_P2P_CANCEL_MS;
    issue(p, K_CANCEL, AIC_MM_REMAIN_ON_CHANNEL_REQ, payload,
          aic_put_remain_cancel(payload, sizeof(payload), p->config.abi));
}

static void not_acknowledged(aic_p2p *p)
{
    p->job.state = JOB_WAITS;
    p->job.next = time_now(p) + AIC_P2P_REPEAT_MS;
}

static void transmit(aic_p2p *p)
{
    aic_p2p_frame frame;

    p->job.token++;
    p->job.state = JOB_IN_FLIGHT;
    p->job.next = time_now(p) + AIC_P2P_RESULT_MS;
    memset(&frame, 0, sizeof(frame));
    frame.vif = p->vif;
    frame.station = AIC_STA_NONE;
    frame.no_cck = p->stay.frequency < 3000;
    frame.token = TOKEN_JOB | (uint32_t)p->job.token << 8;
    frame.frame = p->job.frame;
    frame.length = p->job.length;
    if (!p->ops->send_frame(p->owner, &frame))
        not_acknowledged(p);
}

/* What time alone changes. */
static void advance(aic_p2p *p, uint32_t now)
{
    if (p->stay.state >= AIC_STAY_SWITCHING && expired(now, p->stay.deadline)) {
        p->ignored++; /* the end was not reported */
        end_stay(p, AIC_P2P_STAY_FORGOTTEN);
    }
    if (p->retry && expired(now, p->retry_at))
        p->retry = 0;
    if (p->job.state == JOB_IN_FLIGHT && expired(now, p->job.next))
        not_acknowledged(p);
    if (p->job.state == JOB_WAITS && expired(now, p->job.give_up))
        end_job(p, AIC_P2P_NOT_SENT);
    if (p->job.state == JOB_DWELLS && expired(now, p->job.next))
        p->job.state = JOB_NONE;
    if (p->discovery.state == DISCOVERY_PAUSE &&
        expired(now, p->discovery.next))
        p->discovery.state = DISCOVERY_SEARCH;
}

static void search(aic_p2p *p, uint32_t now)
{
    static const uint16_t social[3] = {2412, 2437, 2462};
    const uint16_t *frequencies = p->discovery.what.frequencies;
    size_t count = p->discovery.what.frequency_count;
    int find = finding(p);

    if (find && !p->discovery.find_running) {
        p->discovery.find_running = 1;
        p->discovery.find_until = now + p->discovery.what.find_ms;
    }
    if (find) {
        frequencies = social;
        count = 3;
    }
    p->discovery.state = DISCOVERY_SEARCHING;
    p->discovery.searching = 1;
    if (p->ops->search(p->owner, frequencies, count)) {
        if (find)
            p->discovery.finds++;
        else
            p->discovery.scans++;
        return;
    }
    /* The station connects, for example. */
    p->discovery.searching = 0;
    p->discovery.state = DISCOVERY_PAUSE;
    p->discovery.next = now + AIC_P2P_STAY_MAX_MS;
}

/* The next request or frame, if it is time for one. */
static void step(aic_p2p *p)
{
    uint32_t now = time_now(p), left;

    advance(p, now);
    if (p->stay.state == AIC_STAY_ON || p->stay.state == AIC_STAY_SWITCHING) {
        if (p->job.state != JOB_NONE &&
            p->job.frequency == p->stay.frequency) {
            p->stay.purpose = AIC_P2P_FOR_FRAME; /* while listening */
            if (p->stay.state == AIC_STAY_ON && p->job.state == JOB_WAITS &&
                expired(now, p->job.next) && !expired(now, p->stay.until))
                transmit(p);
        } else if (p->job.state != JOB_NONE ||
                   p->stay.purpose == AIC_P2P_FOR_FRAME ||
                   (p->stay.purpose == AIC_P2P_FOR_DISCOVERY &&
                    p->discovery.state != DISCOVERY_LISTENING) ||
                   (p->stay.purpose == AIC_P2P_FOR_AVAILABILITY &&
                    !p->availability.on)) {
            cancel_stay(p);
        }
        return;
    }
    if (p->stay.state != AIC_STAY_NONE || p->retry)
        return;
    if (p->discovery.searching)
        return; /* the scan ends by itself */
    if (p->job.state != JOB_NONE) {
        left = p->job.state == JOB_DWELLS
                   ? p->job.next - now
                   : p->job.give_up - now + p->job.dwell_ms;
        request_stay(p, AIC_P2P_FOR_FRAME, p->job.frequency, left);
        return;
    }
    /* Nobody lets it search: the time is over all the same. */
    if (p->discovery.state == DISCOVERY_SEARCH && finding(p) &&
        p->discovery.find_running && expired(now, p->discovery.find_until))
        end_finding(p);
    switch (p->discovery.state) {
    case DISCOVERY_SEARCH:
        search(p, now);
        return;
    case DISCOVERY_LISTEN:
        /* One to three times 100 TU: two devices that search at the same
         * time must not stay in step. */
        p->discovery.state = DISCOVERY_LISTENING;
        request_stay(p, AIC_P2P_FOR_DISCOVERY, p->config.listen_frequency,
                     103u * (1u + p->ops->random(p->owner) % 3u));
        return;
    case DISCOVERY_SEARCHING:
        return;
    default:
        break;
    }
    if (p->availability.on && expired(now, p->availability.next)) {
        p->availability.next = now + p->availability.cycle_ms;
        request_stay(p, AIC_P2P_FOR_AVAILABILITY,
                     p->config.listen_frequency,
                     p->availability.listen_ms);
    }
}

static void pump(aic_p2p *p)
{
    uint8_t payload[AIC_ADD_IF_SIZE];
    uint32_t now, best = 0;

    if (p->state == AIC_P2P_STARTING && p->stop_requested &&
        !p->active.kind)
        p->state = AIC_P2P_STOPPING;
    if (!p->active.kind && p->state == AIC_P2P_STARTING) {
        issue(p, K_ADD_IF, AIC_MM_ADD_IF_REQ, payload,
              aic_put_add_station(payload, sizeof(payload), p->config.mac));
    } else if (!p->active.kind && p->state == AIC_P2P_READY) {
        step(p);
    } else if (!p->active.kind && p->state == AIC_P2P_STOPPING) {
        advance(p, time_now(p));
        if (p->stay.state == AIC_STAY_ON ||
            p->stay.state == AIC_STAY_SWITCHING) {
            cancel_stay(p);
        } else if (p->stay.state == AIC_STAY_NONE) {
            if (p->vif_added) {
                issue(p, K_REMOVE_IF, AIC_MM_REMOVE_IF_REQ, payload,
                      aic_put_remove_if(payload, sizeof(payload), p->vif));
            } else {
                p->state = AIC_P2P_STOPPED;
                if (p->ops->stopped)
                    p->ops->stopped(p->owner);
            }
        }
    }
    if (p->state == AIC_P2P_STOPPED || p->state == AIC_P2P_FAILED) {
        p->ops->set_timer(p->owner, 0);
        return;
    }
    now = time_now(p);
#define EARLIEST(at)                                                          \
    do {                                                                      \
        uint32_t left_ = (at) - now;                                          \
        if (left_ - 1 >= 0x7fffffffu)                                         \
            left_ = 1;                                                        \
        if (!best || left_ < best)                                            \
            best = left_;                                                     \
    } while (0)
    if (p->active.kind)
        EARLIEST(p->active.deadline);
    if (p->stay.state >= AIC_STAY_SWITCHING)
        EARLIEST(p->stay.deadline);
    if (p->retry)
        EARLIEST(p->retry_at);
    if (p->job.state == JOB_WAITS)
        EARLIEST(p->job.give_up);
    if (p->job.state == JOB_IN_FLIGHT || p->job.state == JOB_DWELLS ||
        (p->job.state == JOB_WAITS && p->stay.state == AIC_STAY_ON &&
         p->stay.frequency == p->job.frequency &&
         !expired(now, p->stay.until)))
        EARLIEST(p->job.next);
    if (p->discovery.state == DISCOVERY_PAUSE)
        EARLIEST(p->discovery.next);
    if (p->availability.on && p->stay.state == AIC_STAY_NONE &&
        p->job.state == JOB_NONE && p->discovery.state == DISCOVERY_NONE &&
        !p->active.kind)
        EARLIEST(p->availability.next);
#undef EARLIEST
    p->ops->set_timer(p->owner, best);
}

/* ---------------------------------------------------------- operations --- */

int aic_p2p_init(aic_p2p *p, const aic_p2p_ops *ops, void *owner,
                 const aic_p2p_config *config)
{
    static const uint8_t zero[AIC_ETH_ALEN] = {0};

    if (!p || !ops || !config || !ops->send || !ops->now || !ops->set_timer ||
        !ops->send_frame || !ops->random || !ops->search ||
        config->abi >= AIC_ABI_COUNT || (config->mac[0] & 1) ||
        !memcmp(config->mac, zero, AIC_ETH_ALEN) ||
        config->channel_count > AIC_SCAN_CHANNEL_MAX)
        return AIC_P2P_E_PARAMETER;
    memset(p, 0, sizeof(*p));
    p->ops = ops;
    p->owner = owner;
    p->config = *config;
    if ((config->listen_frequency != 2412 && config->listen_frequency != 2437 &&
         config->listen_frequency != 2462) ||
        !find_channel(p, config->listen_frequency))
        return AIC_P2P_E_PARAMETER;
    return AIC_P2P_OK;
}

int aic_p2p_start(aic_p2p *p)
{
    if (p->state == AIC_P2P_FAILED)
        return AIC_P2P_E_DEAD;
    if (p->state != AIC_P2P_STOPPED)
        return AIC_P2P_E_STATE;
    p->stop_requested = 0;
    p->retry = 0;
    p->state = AIC_P2P_STARTING;
    pump(p);
    return AIC_P2P_OK;
}

int aic_p2p_stop(aic_p2p *p)
{
    if (p->state == AIC_P2P_FAILED)
        return AIC_P2P_E_DEAD;
    if (p->state == AIC_P2P_STOPPED || p->stop_requested)
        return AIC_P2P_E_STATE;
    p->stop_requested = 1;
    p->availability.on = 0;
    end_job(p, AIC_P2P_ABORTED);
    end_discovery(p, 1);
    if (p->state == AIC_P2P_READY)
        p->state = AIC_P2P_STOPPING;
    pump(p);
    return AIC_P2P_OK;
}

int aic_p2p_set_ies(aic_p2p *p, const uint8_t *ies, size_t length)
{
    size_t at;

    if ((length && !ies) || length > AIC_P2P_IES_MAX)
        return AIC_P2P_E_PARAMETER;
    for (at = 0; at < length; at += 2 + (size_t)ies[at + 1])
        if (length - at < 2 || ies[at + 1] > length - at - 2)
            return AIC_P2P_E_PARAMETER;
    if (length)
        memcpy(p->ies, ies, length);
    p->ies_length = (uint16_t)length;
    return AIC_P2P_OK;
}

static int ready(const aic_p2p *p)
{
    return p->state == AIC_P2P_FAILED ? AIC_P2P_E_DEAD
           : p->state != AIC_P2P_READY ? AIC_P2P_E_STATE : AIC_P2P_OK;
}

int aic_p2p_send(aic_p2p *p, uint16_t frequency,
                 const uint8_t mac[AIC_ETH_ALEN], const uint8_t *body,
                 size_t length, uint32_t timeout_ms, uint32_t dwell_ms)
{
    uint8_t *f = p->job.frame;
    int own;

    if (ready(p) != AIC_P2P_OK)
        return ready(p);
    if (!mac || (mac[0] & 1) || !body || !length ||
        length > AIC_P2P_ACTION_MAX || timeout_ms > 60000 ||
        dwell_ms > 60000 || !find_channel(p, frequency))
        return AIC_P2P_E_PARAMETER;
    if (p->job.state == JOB_WAITS || p->job.state == JOB_IN_FLIGHT)
        return AIC_P2P_E_BUSY;
    memset(f, 0, HEADER);
    f[0] = 0xd0;
    memcpy(f + 4, mac, AIC_ETH_ALEN);
    memcpy(f + 10, p->config.mac, AIC_ETH_ALEN);
    /* The third address names the device whose request is being served. */
    own = length >= 7 && body[0] == 4 && body[1] == 9 &&
          !memcmp(body + 2, p2p_type, 4) &&
          (body[6] == AIC_P2P_GO_RESPONSE ||
           body[6] == AIC_P2P_INVITATION_RESPONSE ||
           body[6] == AIC_P2P_DISCOVERABILITY_RESPONSE ||
           body[6] == AIC_P2P_PROVISION_RESPONSE);
    memcpy(f + 16, own ? p->config.mac : mac, AIC_ETH_ALEN);
    memcpy(f + HEADER, body, length);
    p->job.length = (uint16_t)(HEADER + length);
    p->job.frequency = frequency;
    p->job.dwell_ms = dwell_ms;
    p->job.next = time_now(p);
    p->job.give_up = p->job.next +
                     (timeout_ms ? timeout_ms : AIC_P2P_STAY_MAX_MS);
    p->job.state = JOB_WAITS;
    pump(p);
    return AIC_P2P_OK;
}

int aic_p2p_discover(aic_p2p *p, const aic_p2p_discovery *what)
{
    size_t i;

    if (ready(p) != AIC_P2P_OK)
        return ready(p);
    if (!what || (!what->frequency_count && !what->find_ms) ||
        what->frequency_count > AIC_P2P_SEARCH_MAX ||
        what->find_ms > AIC_P2P_FIND_MAX_MS ||
        what->pause_ms > 0x7ffffffeu)
        return AIC_P2P_E_PARAMETER;
    for (i = 0; i < what->frequency_count; i++)
        if (!known_channel(p, what->frequencies[i]))
            return AIC_P2P_E_PARAMETER;
    if (p->discovery.state != DISCOVERY_NONE)
        return AIC_P2P_E_BUSY;
    p->discovery.what = *what;
    p->discovery.round = 0;
    p->discovery.scan_phase = 0;
    p->discovery.find_running = 0;
    p->discovery.finds = 0;
    p->discovery.scans = 0;
    p->discovery.state = DISCOVERY_SEARCH;
    pump(p);
    return AIC_P2P_OK;
}

int aic_p2p_abort_discovery(aic_p2p *p)
{
    if (p->discovery.state == DISCOVERY_NONE)
        return AIC_P2P_E_STATE;
    end_discovery(p, 1);
    pump(p);
    return AIC_P2P_OK;
}

void aic_p2p_search_done(aic_p2p *p)
{
    if (!p->discovery.searching)
        return;
    p->discovery.searching = 0;
    /* Otherwise it was aborted during the scan. */
    if (p->discovery.state == DISCOVERY_SEARCHING) {
        if (p->discovery.what.listen)
            p->discovery.state = DISCOVERY_LISTEN;
        else
            end_turn(p);
    }
    pump(p);
}

int aic_p2p_set_availability(aic_p2p *p, uint32_t cycle_ms, uint32_t listen_ms)
{
    if (ready(p) != AIC_P2P_OK)
        return ready(p);
    if (cycle_ms > 0x7ffffffeu || (listen_ms && listen_ms > cycle_ms))
        return AIC_P2P_E_PARAMETER;
    p->availability.on = listen_ms != 0;
    p->availability.cycle_ms = cycle_ms;
    p->availability.listen_ms = listen_ms;
    p->availability.next = time_now(p);
    pump(p);
    return AIC_P2P_OK;
}

/* -------------------------------------------------------------- events --- */

static void on_probe(aic_p2p *p, const uint8_t *frame, size_t length)
{
    static const uint8_t rates[8] = {0x8c, 0x12, 0x98, 0x24,
                                     0xb0, 0x48, 0x60, 0x6c};
    const uint8_t *e = frame + HEADER;
    size_t left = whole_elements(e, length - HEADER), used;
    aic_p2p_stay_report *r = &p->stay.report;
    aic_p2p_info info;
    aic_p2p_frame answer;
    uint8_t *f = p->scratch;

    if (!(aic_p2p_look(e, left) & AIC_P2P_HAS_NAME))
        return; /* for others */
    r->probes++;
    if (!p->ies_length) {
        r->mute++;
        return;
    }
    if (p->stay.answers >= STAY_ANSWERS)
        return;
    if (!aic_p2p_get_elements(&info, e, left, p->scratch,
                              sizeof(p->scratch))) {
        p->dropped++;
        r->unsuited++;
        return;
    }
    if ((info.present & 1u << AIC_P2P_DEVICE_ID) &&
        memcmp(info.device_id, p->config.mac, AIC_ETH_ALEN)) {
        r->unsuited++;
        return; /* somebody else is wanted */
    }
    p->stay.answers++;
    memset(f, 0, HEADER + 12);
    f[0] = 0x50;
    memcpy(f + 4, frame + 10, AIC_ETH_ALEN);
    memcpy(f + 10, p->config.mac, AIC_ETH_ALEN);
    memcpy(f + 16, p->config.mac, AIC_ETH_ALEN);
    put16(f + HEADER + 8, 100);
    put16(f + HEADER + 10, 0x0420); /* not an access point */
    used = HEADER + 12;
    f[used++] = 0;
    f[used++] = sizeof(wildcard);
    memcpy(f + used, wildcard, sizeof(wildcard));
    used += sizeof(wildcard);
    f[used++] = 1;
    f[used++] = sizeof(rates);
    memcpy(f + used, rates, sizeof(rates));
    used += sizeof(rates);
    f[used++] = 3;
    f[used++] = 1;
    f[used++] = (uint8_t)((p->stay.frequency - 2407) / 5);
    memcpy(f + used, p->ies, p->ies_length);
    used += p->ies_length;
    memset(&answer, 0, sizeof(answer));
    answer.vif = p->vif;
    answer.station = AIC_STA_NONE;
    answer.no_cck = 1;
    answer.token = TOKEN_ANSWER | (uint32_t)p->stay.number << 8;
    answer.frame = f;
    answer.length = used;
    if (p->ops->send_frame(p->owner, &answer))
        r->answers++;
    else
        r->not_taken++;
}

void aic_p2p_on_frame(aic_p2p *p, uint16_t frequency, const uint8_t *frame,
                      size_t length)
{
    int own, everybody;

    if (p->state != AIC_P2P_READY)
        return;
    if (!frame || length < HEADER || (frame[0] & 0x0f) || (frame[1] & 0xc7) ||
        (frame[22] & 0x0f) || (frame[10] & 1)) {
        p->dropped++;
        return;
    }
    own = !memcmp(frame + 4, p->config.mac, AIC_ETH_ALEN);
    everybody = frame[4] == 0xff && !memcmp(frame + 4, frame + 5, 5);
    /* A frame from the channel says as well that the radio is there. Without
     * the firmware's message nobody would ever get an answer. */
    if (p->stay.state == AIC_STAY_SWITCHING && (own || everybody) &&
        frequency == p->stay.frequency) {
        stay_begins(p, 1);
        pump(p);
        if (p->state != AIC_P2P_READY)
            return;
    }
    if (frame[0] == 0xd0 && own) {
        if (length < HEADER + 2)
            p->dropped++;
        else if (p->ops->action)
            p->ops->action(p->owner, frequency, frame, length);
    } else if (frame[0] == 0x40 && (own || everybody)) {
        if (p->stay.state == AIC_STAY_ON &&
            !expired(time_now(p), p->stay.until) &&
            p->stay.frequency == p->config.listen_frequency)
            on_probe(p, frame, length);
        else if (p->outside < 0xffffffffu)
            p->outside++;
    }
}

void aic_p2p_on_sent(aic_p2p *p, uint32_t token, int acknowledged)
{
    if ((token & 0xff) == TOKEN_ANSWER) {
        /* What comes after the stay is not worth a report of its own. */
        if (p->stay.state != AIC_STAY_NONE && token >> 8 == p->stay.number) {
            if (acknowledged)
                p->stay.report.acknowledged++;
            else
                p->stay.report.unacknowledged++;
        }
        return;
    }
    if (p->job.state != JOB_IN_FLIGHT ||
        token != (TOKEN_JOB | (uint32_t)p->job.token << 8))
        return;
    if (!acknowledged) {
        not_acknowledged(p);
    } else {
        end_job(p, AIC_P2P_SENT);
        if (p->job.dwell_ms) {
            p->job.state = JOB_DWELLS;
            p->job.next = time_now(p) + p->job.dwell_ms;
        }
    }
    pump(p);
}

static void confirmed(aic_p2p *p, const uint8_t *in, size_t length)
{
    uint8_t kind = p->active.kind, status;

    p->active.kind = K_NONE;
    switch (kind) {
    case K_ADD_IF:
        if (!aic_get_add_if(in, length, &p->vif) || p->vif >= AIC_VIF_COUNT) {
            p->state = AIC_P2P_STOPPED;
            if (p->stop_requested) {
                if (p->ops->stopped)
                    p->ops->stopped(p->owner);
            } else if (p->ops->started) {
                p->ops->started(p->owner, 0);
            }
            break;
        }
        p->vif_added = 1;
        if (p->stop_requested) {
            p->state = AIC_P2P_STOPPING;
            break;
        }
        p->state = AIC_P2P_READY;
        if (p->ops->started)
            p->ops->started(p->owner, 1);
        break;
    case K_REMAIN:
        if (!aic_get_remain(in, length, &status))
            status = 0xff;
        p->stay.report.status = status;
        if (status) {
            /* Busy, for example: the vendor's driver reports that, too. */
            p->retry = 1;
            p->retry_at = time_now(p) + AIC_P2P_REFUSED_MS;
            end_stay(p, AIC_P2P_STAY_REFUSED);
        } else if (p->stay.state == AIC_STAY_REQUESTED) {
            p->stay.state = AIC_STAY_SWITCHING;
        }
        break;
    case K_REMOVE_IF:
        p->vif_added = 0;
        break;
    default:
        break; /* the end of a cancelled stay is reported on its own */
    }
}

void aic_p2p_on_event(aic_p2p *p, uint16_t id, const uint8_t *payload,
                      size_t length)
{
    uint8_t vif;

    if (p->state == AIC_P2P_STOPPED || p->state == AIC_P2P_FAILED)
        return;
    if (length && !payload) {
        p->ignored++;
        return;
    }
    if (p->active.kind && id == p->active.confirm) {
        confirmed(p, payload, length);
    } else if (id == AIC_MM_CHANNEL_SWITCH_IND) {
        /* Only one stay exists in the firmware, so it is ours. The message
         * may overtake the confirmation. Not aic_get_channel_switch: its
         * limit for the context is that of connections, and nothing says
         * that a stay keeps to it. The vendor's driver looks at the flag
         * only. */
        if (length < 4) {
            p->ignored++;
        } else if (payload[1] && (p->stay.state == AIC_STAY_REQUESTED ||
                                  p->stay.state == AIC_STAY_SWITCHING)) {
            p->stay.report.context = payload[0];
            p->stay.report.vif = payload[2];
            stay_begins(p, 0);
        }
    } else if (id == AIC_MM_REMAIN_ON_CHANNEL_EXP_IND) {
        if (!aic_get_remain_expired(payload, length, &vif) ||
            p->stay.state < AIC_STAY_SWITCHING)
            p->ignored++;
        else
            end_stay(p, AIC_P2P_STAY_ENDED);
    }
    pump(p);
}

void aic_p2p_on_timeout(aic_p2p *p)
{
    if (p->state == AIC_P2P_STOPPED || p->state == AIC_P2P_FAILED)
        return;
    if (p->active.kind && expired(time_now(p), p->active.deadline))
        fail(p, AIC_P2P_FAIL_TIMEOUT, p->active.id);
    else
        advance(p, time_now(p));
    pump(p);
}

void aic_p2p_on_bus_error(aic_p2p *p)
{
    fail(p, AIC_P2P_FAIL_BUS, 0);
    pump(p);
}

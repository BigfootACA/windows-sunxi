/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_data.h"
#include <string.h>

enum {
    HOST_ID_WRAP = 0x40000000,
    HOST_ID_INDEX = 0x3fffffff
};

/* The vendor's driver wants to know what became of a deauthentication frame for
 * PCIe only. The D80 firmware for USB and SDIO confirms any frame that asks. */
static const aic_tx_layout layouts[AIC_TX_LAYOUTS] = {
    /* AIC_TX_USB */
    {4, 1, 1, 0, 0, 1, 28, 0, 4, 8, 14, 20, AIC_TXD_NONE, 22, 23, 24, 25, 26,
     AIC_TXD_NONE, AIC_TXD_NONE, AIC_TXD_NONE, AIC_TXD_NONE},
    /* AIC_TX_SDIO_OLD */
    {4, 0, 1, 0, 1, 1, 28, 0, 4, 8, 14, 20, AIC_TXD_NONE, 22, 23, 24, 25, 26,
     AIC_TXD_NONE, AIC_TXD_NONE, AIC_TXD_NONE, AIC_TXD_NONE},
    /* AIC_TX_SDIO */
    {4, 0, 0, 1, 1, 1, 28, 0, 4, 8, 14, 20, AIC_TXD_NONE, 22, 23, 24, 25, 26,
     AIC_TXD_NONE, AIC_TXD_NONE, AIC_TXD_NONE, AIC_TXD_NONE},
    /* AIC_TX_PCIE: hostdesc, hwq, ready, packet_dma_addr, pattern */
    {0, 0, 0, 0, 0, 1, 44, 0, 4, 8, 14, 20, AIC_TXD_NONE, 22, 23, 24, 25, 26,
     28, 36, 32, 40},
    /* AIC_TX_PCIE_X2: hostdesc with six lengths, ready, pattern */
    {0, 0, 0, 0, 0, 1, 52, 4, 16, 20, 26, 32, 34, 35, 36, 37, 38, 40,
     AIC_TXD_NONE, 0, 44, 48},
};

static const uint8_t rfc1042[6] = {0xaa, 0xaa, 3, 0, 0, 0};
static const uint8_t bridge_tunnel[6] = {0xaa, 0xaa, 3, 0, 0, 0xf8};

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

static uint32_t get32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* CRC-8 with polynomial 0x107, as in the vendor's crc8_ponl_107(). */
static uint8_t crc8(const uint8_t *p, size_t n)
{
    uint32_t crc = 0;

    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc & 0x80) ? (crc << 1) ^ 0x107 : crc << 1;
    }
    return (uint8_t)crc;
}

const aic_tx_layout *aic_tx_layout_get(aic_tx_bus bus)
{
    return (unsigned)bus < AIC_TX_LAYOUTS ? &layouts[bus] : NULL;
}

aic_tx_result aic_tx_parse(const uint8_t *head, size_t head_length,
                           size_t length, int access_point, aic_tx_msdu *msdu)
{
    size_t header = 24, payload;
    uint32_t type;

    memset(msdu, 0, sizeof(*msdu));
    if (head_length > length)
        head_length = length;
    if (head_length < header)
        return AIC_TX_BAD_LENGTH;
    /* Version 0, data; bit 6 of the subtype means "no data". */
    if ((head[0] & 0x0f) != 0x08 || (head[0] & 0x70))
        return AIC_TX_BAD_TYPE;
    if ((head[1] & 3) != (access_point ? 2 : 1))
        return AIC_TX_BAD_DIRECTION;
    if (head[1] & 0x40)
        return AIC_TX_PROTECTED;
    if ((head[1] & 0x04) || (head[22] & 0x0f))
        return AIC_TX_FRAGMENT;
    msdu->tid = AIC_TID_NONE;
    if (head[0] & 0x80) {
        header += 2;
        if (head[1] & 0x80) /* HT control */
            header += 4;
        if (head_length < header)
            return AIC_TX_BAD_LENGTH;
        if (head[24] & 0x80)
            return AIC_TX_AMSDU;
        msdu->tid = (uint8_t)(head[24] & 0x0f);
        if (msdu->tid > 7)
            return AIC_TX_BAD_TID;
    } else if (head[1] & 0x80) {
        /* The bit means something else without a QoS field. */
        return AIC_TX_BAD_TYPE;
    }
    if (access_point) {
        memcpy(msdu->destination, head + 4, 6);
        memcpy(msdu->source, head + 16, 6);
    } else {
        memcpy(msdu->destination, head + 16, 6);
        memcpy(msdu->source, head + 10, 6);
    }
    msdu->group = (uint8_t)(msdu->destination[0] & 1);
    if (msdu->source[0] & 1)
        return AIC_TX_BAD_ADDRESS;
    if (head_length < header + 8)
        return AIC_TX_BAD_LENGTH;
    payload = length - header;
    type = ((uint32_t)head[header + 6] << 8) | head[header + 7];
    /* AARP and IPX behind the RFC 1042 header are not Ethernet II frames. */
    if (type >= 0x600 &&
        ((!memcmp(head + header, rfc1042, 6) && type != 0x80f3 &&
          type != 0x8137) ||
         !memcmp(head + header, bridge_tunnel, 6))) {
        header += 8;
        payload -= 8;
        msdu->ethertype = (uint16_t)type;
    } else {
        /* An 802.3 frame: the field is the length and the LLC header stays. */
        if (payload > 1500)
            return AIC_TX_BAD_LENGTH;
        msdu->ethertype = (uint16_t)payload;
    }
    if (payload > AIC_TX_PAYLOAD_MAX)
        return AIC_TX_BAD_LENGTH;
    msdu->payload_offset = (uint32_t)header;
    msdu->payload_length = (uint32_t)payload;
    return AIC_TX_OK;
}

uint8_t aic_tx_queue(uint8_t tid)
{
    static const uint8_t queue[8] = {AIC_AC_BE, AIC_AC_BK, AIC_AC_BK,
                                     AIC_AC_BE, AIC_AC_VI, AIC_AC_VI,
                                     AIC_AC_VO, AIC_AC_VO};

    return tid < 8 ? queue[tid] : (uint8_t)AIC_AC_BE;
}

/* Without a traffic stream, admission control means the next lower queue. */
static uint8_t downgrade(uint8_t tid, uint32_t admission)
{
    while (admission & (1u << aic_tx_queue(tid))) {
        switch (aic_tx_queue(tid)) {
        case AIC_AC_VO:
            tid = 5;
            break;
        case AIC_AC_VI:
            tid = 3;
            break;
        case AIC_AC_BE:
            tid = 2;
            break;
        default:
            return 1; /* nothing is lower than background */
        }
    }
    return tid;
}

int aic_tx_wants_confirm(const aic_tx_layout *layout, const aic_tx_msdu *msdu)
{
    (void)layout;
    return msdu->ethertype == AIC_ETHERTYPE_EAPOL ||
           msdu->ethertype == AIC_ETHERTYPE_WAPI;
}

int aic_tx_mgmt_wants_confirm(const aic_tx_layout *layout, uint8_t first_byte)
{
    return first_byte == 0xd0 || first_byte == 0x10 || first_byte == 0x30 ||
           (first_byte == 0xc0 && layout->confirm_deauth);
}

static aic_tx_result begin(const aic_tx_layout *layout, uint32_t payload,
                           uint32_t host_id, uint8_t *prefix, size_t capacity,
                           aic_tx_plan *plan)
{
    uint32_t length;

    plan->prefix_length = (uint32_t)layout->bus_header + layout->size;
    plan->payload_length = payload;
    plan->total = plan->prefix_length + payload;
    plan->padding = 0;
    if (capacity < plan->prefix_length)
        return AIC_TX_NO_SPACE;
    if (layout->pad_always || (layout->bus_header && host_id))
        plan->padding = (0u - plan->total) & 3;
    memset(prefix, 0, plan->prefix_length);
    if (layout->bus_header) {
        length = plan->total;
        if (!layout->length_header)
            length -= layout->bus_header;
        if (layout->length_padded)
            length += plan->padding;
        put16(prefix, length); /* 12 bits; AIC_TX_PAYLOAD_MAX keeps it so */
        prefix[2] = 1;         /* data */
        if (layout->checksum)
            prefix[3] = crc8(prefix, 3);
    }
    plan->total += plan->padding;
    prefix += layout->bus_header;
    put16(prefix + layout->packet_length, payload);
    put32(prefix + layout->host_id, host_id);
    if (layout->packet_count != AIC_TXD_NONE)
        prefix[layout->packet_count] = 1;
    if (layout->pattern != AIC_TXD_NONE)
        put32(prefix + layout->pattern, 0xac123456);
    return AIC_TX_OK;
}

static void address(const aic_tx_layout *layout, uint8_t *prefix, uint8_t ac,
                    uint8_t tid, uint8_t vif, uint8_t station, uint32_t flags)
{
    prefix += layout->bus_header;
    prefix[layout->ac] = ac;
    prefix[layout->tid] = tid;
    prefix[layout->vif] = vif;
    prefix[layout->station] = station;
    put16(prefix + layout->flags, flags);
    if (layout->queue != AIC_TXD_NONE)
        put32(prefix + layout->queue, ac);
}

aic_tx_result aic_tx_prepare(const aic_tx_layout *layout,
                             const aic_tx_msdu *msdu, const aic_tx_route *route,
                             uint32_t host_id, uint8_t *prefix, size_t capacity,
                             aic_tx_plan *plan)
{
    uint8_t station = route->station, tid = AIC_TID_NONE, ac = AIC_AC_BE;
    aic_tx_result result;
    uint8_t *descriptor;

    memset(plan, 0, sizeof(*plan));
    if (!route->port_open && msdu->ethertype != AIC_ETHERTYPE_EAPOL)
        return AIC_TX_PORT_CLOSED;
    if (route->vif >= AIC_VIF_MAX)
        return AIC_TX_NO_STATION;
    if (route->access_point && msdu->group) {
        /* The group "stations" follow the real ones, one per interface. */
        station = (uint8_t)(route->station_limit + route->vif);
        if (route->group_delay)
            ac = AIC_AC_GROUP;
    } else {
        if (station >= route->station_limit)
            return AIC_TX_NO_STATION;
        if (route->qos) {
            tid = downgrade(msdu->tid < 8 ? msdu->tid : 0, route->admission);
            ac = aic_tx_queue(tid);
        }
    }
    if (!host_id && aic_tx_wants_confirm(layout, msdu))
        return AIC_TX_NO_CONFIRM;
    if (msdu->payload_length > AIC_TX_PAYLOAD_MAX)
        return AIC_TX_BAD_LENGTH;
    result = begin(layout, msdu->payload_length, host_id, prefix, capacity,
                   plan);
    if (result != AIC_TX_OK)
        return result;
    plan->payload_offset = msdu->payload_offset;
    plan->ac = ac;
    address(layout, prefix, ac, tid, route->vif, station,
            route->flags & (AIC_TXD_MORE_DATA | AIC_TXD_EOSP));
    descriptor = prefix + layout->bus_header;
    memcpy(descriptor + layout->destination, msdu->destination, 6);
    memcpy(descriptor + layout->source, msdu->source, 6);
    /* Network byte order, unlike every other field. */
    descriptor[layout->ethertype] = (uint8_t)(msdu->ethertype >> 8);
    descriptor[layout->ethertype + 1] = (uint8_t)msdu->ethertype;
    return AIC_TX_OK;
}

aic_tx_result aic_tx_prepare_mgmt(const aic_tx_layout *layout,
                                  const uint8_t *head, size_t head_length,
                                  size_t length, const aic_tx_route *route,
                                  uint16_t flags, uint32_t host_id,
                                  uint8_t *prefix, size_t capacity,
                                  aic_tx_plan *plan)
{
    aic_tx_result result;
    int group;

    memset(plan, 0, sizeof(*plan));
    if (head_length < 24 || length < 24 || length > AIC_TX_PAYLOAD_MAX)
        return AIC_TX_BAD_LENGTH;
    if (head[0] & 0x0f)
        return AIC_TX_BAD_TYPE;
    if (head[1] & 3)
        return AIC_TX_BAD_DIRECTION;
    if (!(head[1] & 0x40) != !(flags & AIC_TX_SHIELDED) ||
        (flags & (AIC_TX_SHIELDED | AIC_TXD_MGMT_ROBUST)) ==
            (AIC_TX_SHIELDED | AIC_TXD_MGMT_ROBUST))
        return AIC_TX_PROTECTED;
    if ((head[1] & 0x04) || (head[22] & 0x0f))
        return AIC_TX_FRAGMENT;
    /* The entry of the group, for the frames to everybody that wait until all
     * stations listen: disassociation, deauthentication, action. */
    group = (head[4] & 1) &&
            (head[0] == 0xa0 || head[0] == 0xc0 || head[0] == 0xd0) &&
            route->station == route->station_limit + route->vif;
    if (route->vif >= AIC_VIF_MAX ||
        (route->station != AIC_STA_NONE && !group &&
         route->station >= route->station_limit))
        return AIC_TX_NO_STATION;
    if (!host_id && aic_tx_mgmt_wants_confirm(layout, head[0]))
        return AIC_TX_NO_CONFIRM;
    result = begin(layout, (uint32_t)length, host_id, prefix, capacity, plan);
    if (result != AIC_TX_OK)
        return result;
    plan->ac = AIC_AC_VO;
    address(layout, prefix, AIC_AC_VO, AIC_TID_NONE, route->vif,
            route->station,
            AIC_TXD_MGMT |
                (flags & (AIC_TXD_MGMT_ROBUST | AIC_TXD_MGMT_NO_CCK)));
    return AIC_TX_OK;
}

size_t aic_tx_shield(uint64_t packet, const uint8_t *frame, size_t length,
                     uint8_t *out, size_t capacity)
{
    enum { HEADER = 24, CCMP = 8, MIC = 8 };
    uint8_t *ccmp = out + HEADER;

    if (length < HEADER || length > AIC_TX_PAYLOAD_MAX - CCMP - MIC ||
        capacity < length + CCMP + MIC || packet >> 48)
        return 0;
    /* Management to one station; not encrypted yet and without HT control. */
    if ((frame[0] & 0x0f) || (frame[1] & 0xc3) || (frame[4] & 1))
        return 0;
    memcpy(out, frame, HEADER);
    out[1] |= 0x40;
    ccmp[0] = (uint8_t)packet;
    ccmp[1] = (uint8_t)(packet >> 8);
    ccmp[2] = 0;
    ccmp[3] = 0x20; /* key 0, a header of 8 bytes */
    put32(ccmp + 4, (uint32_t)(packet >> 16));
    memcpy(ccmp + CCMP, frame + HEADER, length - HEADER);
    memset(out + CCMP + length, 0, MIC);
    return length + CCMP + MIC;
}

aic_tx_result aic_tx_finish(const aic_tx_layout *layout, const uint8_t *frame,
                            size_t length, const aic_tx_plan *plan,
                            uint8_t *out, size_t capacity)
{
    if (!layout->bus_header)
        return AIC_TX_BAD_TYPE;
    if (plan->total > capacity)
        return AIC_TX_NO_SPACE;
    if (plan->payload_offset > length ||
        plan->payload_length > length - plan->payload_offset)
        return AIC_TX_BAD_LENGTH;
    memcpy(out + plan->prefix_length, frame + plan->payload_offset,
           plan->payload_length);
    memset(out + plan->prefix_length + plan->payload_length, 0, plan->padding);
    return AIC_TX_OK;
}

int aic_tx_needs_zlp(size_t length, size_t packet_size)
{
    return packet_size && length && length % packet_size == 0;
}

size_t aic_sdio_tail(uint8_t *buffer, size_t length, size_t capacity)
{
    if (length > capacity)
        return 0;
    if (length % 512 == 0)
        return length;
    /* A zero header tells the firmware that no frame follows. */
    if (capacity - length < 4)
        return 0;
    memset(buffer + length, 0, 4);
    return length + 4;
}

void aic_tx_set_dma(const aic_tx_layout *layout, uint8_t *descriptor,
                    uint32_t dma)
{
    if (layout->dma_address != AIC_TXD_NONE)
        put32(descriptor + layout->dma_address, dma);
}

int aic_tx_get_confirm(const uint8_t *body, size_t length,
                       aic_tx_confirm *confirm)
{
    if (length < AIC_CONFIRM_SIZE)
        return 0;
    confirm->status = get32(body);
    confirm->host_id = get32(body + 4);
    return 1;
}

void aic_confirm_init(aic_confirms *confirms)
{
    memset(confirms, 0, sizeof(*confirms));
}

uint32_t aic_confirm_open(aic_confirms *confirms, void *frame)
{
    if (!frame)
        return 0;
    /* A lost confirmation blocks its slot only, not the ones after it. */
    for (uint32_t i = 0; i < AIC_CONFIRM_SLOTS; i++) {
        uint32_t index = confirms->next;
        uint32_t slot = index % AIC_CONFIRM_SLOTS;

        confirms->next = (index + 1) % HOST_ID_WRAP;
        if (!confirms->frame[slot]) {
            confirms->frame[slot] = frame;
            confirms->index[slot] = index;
            return 0x80000000u | index;
        }
    }
    return 0;
}

void *aic_confirm_close(aic_confirms *confirms, uint32_t host_id)
{
    /* Whether the firmware returns the request bit is not documented. */
    uint32_t index = host_id & HOST_ID_INDEX;
    uint32_t slot = index % AIC_CONFIRM_SLOTS;
    void *frame = confirms->frame[slot];

    if (!frame || confirms->index[slot] != index)
        return NULL;
    confirms->frame[slot] = NULL;
    return frame;
}

void *aic_confirm_drain(aic_confirms *confirms)
{
    for (uint32_t i = 0; i < AIC_CONFIRM_SLOTS; i++) {
        void *frame = confirms->frame[i];

        if (frame) {
            confirms->frame[i] = NULL;
            return frame;
        }
    }
    return NULL;
}

int aic_flow_init(aic_tx_flow *flow, uint32_t limit, uint32_t reserve,
                  uint32_t low, uint32_t high, int use_credits)
{
    memset(flow, 0, sizeof(*flow));
    if (!limit || low > high || high >= limit || reserve > low)
        return 0;
    flow->limit = limit;
    flow->reserve = reserve;
    flow->low = low;
    flow->high = high;
    flow->use_credits = use_credits != 0;
    return 1;
}

int aic_flow_take(aic_tx_flow *flow, int urgent)
{
    uint32_t available = flow->limit - flow->outstanding;

    if (!available || (flow->use_credits && !flow->credits))
        return 0;
    if (!urgent && (flow->stopped || available <= flow->reserve))
        return 0;
    flow->outstanding++;
    if (flow->use_credits)
        flow->credits--;
    if (available - 1 < flow->low)
        flow->stopped = 1;
    return 1;
}

int aic_flow_give(aic_tx_flow *flow)
{
    if (flow->outstanding)
        flow->outstanding--;
    if (!flow->stopped || flow->limit - flow->outstanding <= flow->high)
        return 0;
    flow->stopped = 0;
    return 1;
}

void aic_flow_credits(aic_tx_flow *flow, uint32_t credits)
{
    flow->credits = credits;
}

uint32_t aic_sdio_credits(uint8_t reg, int masked)
{
    uint32_t buffers = masked ? reg & 0x7fu : reg;

    /* The firmware keeps two buffers for itself. */
    return buffers > 2 ? buffers - 2 : 0;
}

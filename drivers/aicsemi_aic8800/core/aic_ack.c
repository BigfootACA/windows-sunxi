/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_ack.h"
#include <string.h>

enum {
    TCP = 6,
    FLAG_PSH = 0x08,
    FLAG_ACK = 0x10,
    OPTION_END = 0,
    OPTION_NOP = 1,
    OPTION_TIMESTAMP = 8
};

typedef struct {
    uint8_t key[37];
    uint8_t plain; /* an acknowledgement and nothing else */
    uint8_t flags;
    uint16_t window;
    uint32_t sequence, number;
    uint32_t data; /* bytes behind the TCP header */
} segment;

static uint32_t get16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | p[1];
}

static uint32_t get32(const uint8_t *p)
{
    return (get16(p) << 16) | get16(p + 2);
}

/* Sequence numbers wrap: a is behind b by less than half of them. */
static int before(uint32_t a, uint32_t b)
{
    return a - b >= 0x80000000u;
}

/* Only padding and timestamps, which the next acknowledgement repeats. */
static int plain_options(const uint8_t *p, uint32_t length)
{
    while (length) {
        if (p[0] == OPTION_END)
            return 1;
        if (p[0] == OPTION_NOP) {
            p++;
            length--;
            continue;
        }
        if (p[0] != OPTION_TIMESTAMP || length < 10 || p[1] != 10)
            return 0;
        p += 10;
        length -= 10;
    }
    return 1;
}

/* length: what can be read; the packet may be longer. */
static int parse(const uint8_t *ip, uint32_t length, uint16_t ethertype,
                 int reverse, segment *s)
{
    const uint8_t *tcp, *source, *destination;
    uint32_t total, header, size;

    memset(s, 0, sizeof(*s));
    if (ethertype == 0x0800) {
        /* No IP options and no fragments. */
        if (length < 20 || ip[0] != 0x45 || ip[9] != TCP ||
            (get16(ip + 6) & 0x3fff))
            return 0;
        header = 20;
        total = get16(ip + 2);
        source = ip + 12;
        destination = ip + 16;
        size = 4;
    } else if (ethertype == 0x86dd) {
        if (length < 40 || ip[0] >> 4 != 6 || ip[6] != TCP)
            return 0;
        header = 40;
        total = 40 + get16(ip + 4);
        source = ip + 8;
        destination = ip + 24;
        size = 16;
    } else {
        return 0;
    }
    if (length < header + 20)
        return 0;
    tcp = ip + header;
    header += (uint32_t)(tcp[12] >> 4) * 4;
    if (tcp[12] >> 4 < 5 || total < header)
        return 0;
    s->key[0] = (uint8_t)(ip[0] >> 4);
    memcpy(s->key + 1, reverse ? destination : source, size);
    memcpy(s->key + 17, reverse ? source : destination, size);
    memcpy(s->key + 33, reverse ? tcp + 2 : tcp, 2);
    memcpy(s->key + 35, reverse ? tcp : tcp + 2, 2);
    s->sequence = get32(tcp + 4);
    s->number = get32(tcp + 8);
    s->flags = tcp[13];
    s->window = (uint16_t)get16(tcp + 14);
    s->data = total - header;
    /* tcp[12] & 15: reserved bits and the one of accurate ECN. */
    s->plain = !s->data && tcp[13] == FLAG_ACK && !(tcp[12] & 0x0f) &&
               header <= length &&
               plain_options(tcp + 20, (uint32_t)(ip + header - tcp) - 20);
    return 1;
}

static aic_ack_flow *find(aic_ack *ack, const segment *s)
{
    for (uint32_t i = 0; i < AIC_ACK_FLOWS; i++) {
        aic_ack_flow *f = &ack->flow[i];

        if (f->used && !memcmp(f->key, s->key, sizeof(f->key)))
            return f;
    }
    return NULL;
}

/* A free place, or that of the flow that has been quiet for longest. */
static aic_ack_flow *add(aic_ack *ack, const segment *s, uint32_t now)
{
    aic_ack_flow *best = NULL;

    for (uint32_t i = 0; i < AIC_ACK_FLOWS; i++) {
        aic_ack_flow *f = &ack->flow[i];

        if (!f->used) {
            best = f;
            break;
        }
        if (!f->held && (!best || now - f->seen_at > now - best->seen_at))
            best = f;
    }
    if (!best)
        return NULL;
    memset(best, 0, sizeof(*best));
    best->used = 1;
    memcpy(best->key, s->key, sizeof(best->key));
    return best;
}

static void drop_held(aic_ack *ack, aic_ack_flow *f)
{
    if (f->held)
        ack->dropped++;
    f->held = f->due = 0;
}

void aic_ack_init(aic_ack *ack, uint32_t every, uint32_t hold_us)
{
    memset(ack, 0, sizeof(*ack));
    ack->every = every;
    ack->hold_us = hold_us;
}

void aic_ack_reset(aic_ack *ack)
{
    memset(ack->flow, 0, sizeof(ack->flow));
}

int aic_ack_offer(aic_ack *ack, const uint8_t *frame, uint32_t length,
                  uint32_t offset, uint16_t ethertype, uint8_t priority,
                  uint32_t now)
{
    aic_ack_flow *f;
    segment s;
    int advances;

    if (ack->every < 2 || length > AIC_ACK_FRAME || offset > length ||
        !parse(frame + offset, length - offset, ethertype, 0, &s))
        return 0;
    f = find(ack, &s);
    if (!f) {
        /* Its first acknowledgement leaves; the next ones may wait. */
        if (s.plain && (f = add(ack, &s, now)) != NULL) {
            ack->seen++;
            f->number = s.number;
            f->window = s.window;
            f->seen_at = now;
        }
        return 0;
    }
    f->seen_at = now;
    if (!(s.flags & FLAG_ACK) || before(s.number, f->number))
        return 0;
    advances = s.number != f->number;
    f->number = s.number;
    if (s.plain)
        ack->seen++;
    if (s.plain && advances && s.window && f->window &&
        !(f->pushed && !before(s.number, f->push)) &&
        f->waiting + 1 < ack->every) {
        if (f->held)
            ack->dropped++;
        else
            f->held_at = now;
        f->held = 1;
        f->due = 0;
        f->waiting++;
        f->window = s.window;
        f->priority = priority;
        f->length = length;
        memcpy(f->frame, frame, length);
        return 1;
    }
    f->window = s.window;
    if (f->pushed && !before(s.number, f->push))
        f->pushed = 0;
    f->waiting = 0;
    if (advances)
        drop_held(ack, f);
    else if (f->held)
        /* With the same number: the sender has to see both of them, or it
         * counts one duplicate too few. Their order does not matter. */
        f->due = 1;
    return 0;
}

void aic_ack_received(aic_ack *ack, const uint8_t *packet, uint32_t length,
                      uint16_t ethertype)
{
    aic_ack_flow *f;
    segment s;

    if (ack->every < 2 || !parse(packet, length, ethertype, 1, &s) ||
        !(s.flags & FLAG_PSH))
        return;
    f = find(ack, &s);
    if (!f)
        return;
    f->push = s.sequence + s.data;
    f->pushed = (uint8_t)before(f->number, f->push);
}

uint32_t aic_ack_take(aic_ack *ack, uint32_t now, uint8_t out[AIC_ACK_FRAME],
                      uint8_t *priority)
{
    for (uint32_t i = 0; i < AIC_ACK_FLOWS; i++) {
        aic_ack_flow *f = &ack->flow[i];

        if (!f->held || (!f->due && now - f->held_at < ack->hold_us))
            continue;
        memcpy(out, f->frame, f->length);
        *priority = f->priority;
        f->held = f->due = 0;
        f->waiting = 0;
        ack->taken++;
        return f->length;
    }
    return 0;
}

uint32_t aic_ack_wait(const aic_ack *ack, uint32_t now)
{
    uint32_t next = AIC_ACK_IDLE;

    for (uint32_t i = 0; i < AIC_ACK_FLOWS; i++) {
        const aic_ack_flow *f = &ack->flow[i];
        const uint32_t age = now - f->held_at;
        uint32_t left;

        if (!f->held)
            continue;
        left = f->due || age >= ack->hold_us ? 0 : ack->hold_us - age;
        if (left < next)
            next = left;
    }
    return next;
}

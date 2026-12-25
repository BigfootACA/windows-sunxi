/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_rx.h"
#include <string.h>

enum {
    SEQUENCES = 4096,
    PN_MGMT = AIC_RX_TIDS, /* replay counter of management frames */
    TID_PLAIN = AIC_RX_TIDS, /* fragment key of non-QoS frames */
    RESYNC_FRAMES = 16,
    SUBFRAME = 14
};

static const uint8_t rfc1042[6] = {0xaa, 0xaa, 3, 0, 0, 0};
static const uint8_t pae_group[6] = {0x01, 0x80, 0xc2, 0, 0, 0x03};

/* A data MPDU, taken apart. */
typedef struct {
    const uint8_t *frame; /* at least 24 bytes: addresses */
    const uint8_t *body;  /* behind the security header */
    uint32_t length;      /* of the body */
    uint64_t pn;
    uint16_t sequence;
    uint8_t fragment;
    uint8_t more;
    uint8_t retry;
    uint8_t qos;
    uint8_t tid; /* 0 without QoS: such frames use replay counter 0 */
    uint8_t amsdu;
    uint8_t group;
    uint8_t cipher;
    uint8_t key;
    int8_t rssi;
} mpdu;

static uint32_t get16(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t get16be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | p[1];
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | (get16(p + 2) << 16);
}

static int same(const uint8_t *a, const uint8_t *b)
{
    return !memcmp(a, b, 6);
}

static aic_rx_reason note(aic_rx *rx, aic_rx_reason reason)
{
    rx->count[reason]++;
    return reason;
}

/* ---- Splitting ---- */

void aic_split_init(aic_split *split, aic_split_mode mode, const uint8_t *data,
                    size_t length)
{
    split->data = data;
    split->length = length;
    split->offset = 0;
    split->mode = mode;
}

int aic_split_next(aic_split *split, aic_split_frame *frame)
{
    const uint8_t *p = split->data + split->offset;
    size_t left = split->length - split->offset, length, step;

    /* Fewer bytes than a header are padding; so is a zero length. */
    if (left < 4 || !get16(p))
        return 0;
    length = get16(p);
    if (!(p[2] & 0x10)) {
        length += AIC_RX_DESCRIPTOR;
        if (length > left)
            goto malformed;
        frame->type = AIC_FRAME_DATA;
        frame->data = p;
        frame->length = length;
        step = length;
        if (split->mode != AIC_SPLIT_USB_DATA)
            step = (step + 3) & ~(size_t)3;
    } else {
        if (length > left - 4)
            goto malformed;
        frame->type = (uint8_t)(p[2] & 0x7f);
        frame->data = p + 4;
        frame->length = length;
        step = 4 + ((length + 3) & ~(size_t)3);
    }
    /* The last frame may come without its padding. */
    if (step > left || split->mode == AIC_SPLIT_SINGLE)
        step = left;
    split->offset += step;
    return 1;
malformed:
    split->offset = split->length;
    return -1;
}

int aic_rx_get_info(const uint8_t *data, size_t length, aic_rx_info *info)
{
    uint32_t flags;

    memset(info, 0, sizeof(*info));
    if (length < AIC_RX_DESCRIPTOR)
        return 0;
    info->length = get16(data);
    if (info->length > length - AIC_RX_DESCRIPTOR)
        return 0;
    info->status = get32(data + 36);
    info->cipher = (uint8_t)((info->status >> 2) & 7);
    /* FIFO overflow, undefined, PHY and FCS error. */
    info->error = (info->status & 0x1e0) != 0;
    info->rssi = (int8_t)data[17];
    info->band = data[40];
    info->frequency = (uint16_t)get16(data + 42);
    flags = data[48];
    info->amsdu = (uint8_t)(flags & 1);
    info->management = (uint8_t)((flags >> 1) & 1);
    info->four_address = (uint8_t)((flags >> 2) & 1);
    info->reorder = (uint8_t)((flags >> 5) & 1);
    info->upload = (uint8_t)((flags >> 6) & 1);
    info->monitor = (uint8_t)((flags >> 7) & 1);
    info->vif = data[49];
    info->station = data[50];
    info->destination = data[51];
    return 1;
}

/* ---- Parsing one MPDU ---- */

static int has_pn(uint8_t cipher)
{
    return cipher >= AIC_CIPHER_TKIP && cipher <= AIC_CIPHER_GCMP256;
}

/* Reads the security header at p; returns its length, 0 when invalid. */
static uint32_t security_header(const uint8_t *p, size_t length,
                                uint8_t cipher, uint8_t *key, uint64_t *pn)
{
    uint32_t low;

    *pn = 0;
    if (length < 4)
        return 0;
    *key = (uint8_t)(p[3] >> 6);
    if (cipher == AIC_CIPHER_WEP)
        return 4;
    if (!has_pn(cipher) || length < 8 || !(p[3] & 0x20))
        return 0;
    if (cipher == AIC_CIPHER_TKIP)
        low = ((uint32_t)p[0] << 8) | p[2];
    else
        low = get16(p);
    *pn = ((uint64_t)get32(p + 4) << 16) | low;
    return 8;
}

static aic_rx_reason parse(const uint8_t *frame, uint32_t length,
                           uint8_t cipher, int8_t rssi, mpdu *m)
{
    uint32_t header = 24, security;

    memset(m, 0, sizeof(*m));
    if (length < header || (frame[0] & 0x0f) != 0x08)
        return AIC_RX_MALFORMED;
    if (frame[0] & 0x40)
        return AIC_RX_NO_DATA;
    if (frame[0] & 0x30)
        return AIC_RX_MALFORMED;
    if ((frame[1] & 3) == 3)
        return AIC_RX_FOUR_ADDRESS;
    m->frame = frame;
    m->cipher = cipher;
    m->rssi = rssi;
    m->group = (uint8_t)(frame[4] & 1);
    m->more = (uint8_t)((frame[1] >> 2) & 1);
    m->retry = (uint8_t)((frame[1] >> 3) & 1);
    m->fragment = (uint8_t)(frame[22] & 0x0f);
    m->sequence = (uint16_t)(get16(frame + 22) >> 4);
    if (frame[0] & 0x80) {
        header += 2;
        if (frame[1] & 0x80) /* HT control */
            header += 4;
        if (length < header)
            return AIC_RX_MALFORMED;
        m->qos = 1;
        m->tid = (uint8_t)(frame[24] & 0x0f);
        m->amsdu = (uint8_t)(frame[24] >> 7);
        if (m->tid >= AIC_RX_TIDS)
            return AIC_RX_MALFORMED;
    } else if (frame[1] & 0x80) {
        /* Not used any more; the vendor would skip four bytes here. */
        return AIC_RX_MALFORMED;
    }
    if (cipher != AIC_CIPHER_NONE) {
        if (cipher == AIC_CIPHER_WAPI)
            return AIC_RX_CIPHER;
        security = security_header(frame + header, length - header, cipher,
                                   &m->key, &m->pn);
        if (!security)
            return AIC_RX_MALFORMED;
        header += security;
    } else if (frame[1] & 0x40) {
        return AIC_RX_UNDECRYPTED;
    }
    m->body = frame + header;
    m->length = length - header;
    return AIC_RX_OK;
}

/* ---- Keys and replay ---- */

static aic_rx_key *find_key(aic_rx_peer *peer, const mpdu *m)
{
    aic_rx_key *key = m->group ? &peer->group[m->key] : &peer->pairwise[m->key];

    /* The default WEP keys also serve unicast frames. */
    if (key->cipher == AIC_CIPHER_NONE && m->cipher == AIC_CIPHER_WEP)
        key = &peer->group[m->key];
    return key->cipher == AIC_CIPHER_NONE ? NULL : key;
}

static int has_keys(const aic_rx_peer *peer)
{
    for (uint32_t i = 0; i < 4; i++)
        if (peer->pairwise[i].cipher || peer->group[i].cipher)
            return 1;
    return 0;
}

/*
 * 0: replay, 1: above the counter, 2: above the counter of the replaced key.
 * The descriptor does not say with which of two keys of the same number a
 * frame was decrypted. Packet numbers are common to all TIDs, so a frame of
 * the old key is near the highest old number, while the new key starts at 1.
 * Taking an old frame for a new one would push the counter up and lock out
 * the new key.
 */
static int pn_state(const aic_rx_key *key, uint32_t counter, uint64_t pn,
                    uint32_t now)
{
    if (key->rekey && now - key->installed < AIC_RX_REKEY_MS) {
        uint64_t high = 0;

        for (uint32_t i = 0; i < AIC_RX_COUNTERS_PN; i++)
            if (key->old_pn[i] > high)
                high = key->old_pn[i];
        if (high && pn > high / 2)
            return pn > key->old_pn[counter] ? 2 : 0;
    }
    return pn > key->pn[counter];
}

static int pn_accept(aic_rx_key *key, uint32_t counter, uint64_t pn,
                     uint32_t now)
{
    int state = pn_state(key, counter, pn, now);

    if (state == 2) {
        key->old_pn[counter] = pn;
    } else if (state == 1) {
        key->pn[counter] = pn;
        key->rekey = 0; /* the firmware has switched */
    }
    return state != 0;
}

/* ---- Buffers ---- */

static uint8_t *slot_data(aic_rx *rx, uint32_t number)
{
    return rx->config.buffers + (size_t)(number - 1) * rx->config.slot_size;
}

/* Index + 1, or 0. */
static uint16_t slot_alloc(aic_rx *rx)
{
    for (size_t i = 0; i < rx->config.slot_count; i++) {
        if (!rx->config.slots[i].used) {
            rx->config.slots[i].used = 1;
            return (uint16_t)(i + 1);
        }
    }
    return 0;
}

static void slot_free(aic_rx *rx, uint32_t number)
{
    rx->config.slots[number - 1].used = 0;
}

/* ---- Delivery ---- */

static int is_eapol(const uint8_t *payload, uint32_t length)
{
    return length >= 8 && !memcmp(payload, rfc1042, 6) &&
           get16be(payload + 6) == 0x888e;
}

static aic_rx_reason emit(aic_rx *rx, const aic_rx_peer *peer, const mpdu *m,
                          const uint8_t *destination, const uint8_t *source,
                          const uint8_t *payload, uint32_t length)
{
    aic_rx_msdu msdu;

    if (length < 3) /* not even an LLC header */
        return note(rx, AIC_RX_MALFORMED);
    if (is_eapol(payload, length)) {
        if (!same(destination, peer->local) && !same(destination, pae_group))
            return note(rx, AIC_RX_EAPOL_ADDRESS);
    } else if (!peer->port_open) {
        return note(rx, AIC_RX_PORT_CLOSED);
    }
    memset(&msdu, 0, sizeof(msdu));
    msdu.header[0] = 0x08;
    msdu.header[1] = peer->access_point ? 1 : 2;
    if (peer->access_point) {
        memcpy(msdu.header + 4, peer->local, 6);
        memcpy(msdu.header + 10, source, 6);
        memcpy(msdu.header + 16, destination, 6);
    } else {
        memcpy(msdu.header + 4, destination, 6);
        memcpy(msdu.header + 10, peer->remote, 6);
        memcpy(msdu.header + 16, source, 6);
    }
    msdu.header[22] = (uint8_t)(m->sequence << 4);
    msdu.header[23] = (uint8_t)(m->sequence >> 4);
    msdu.payload = payload;
    msdu.payload_length = length;
    if (length >= 8 && payload[0] == 0xaa && payload[1] == 0xaa)
        msdu.ethertype = (uint16_t)get16be(payload + 6);
    msdu.tid = m->tid;
    msdu.station = peer->station;
    msdu.vif = peer->vif;
    msdu.cipher = m->cipher;
    msdu.rssi = m->rssi;
    note(rx, AIC_RX_MSDUS);
    rx->config.msdu(rx->config.context, &msdu);
    return AIC_RX_OK;
}

static aic_rx_reason deliver_amsdu(aic_rx *rx, const aic_rx_peer *peer,
                                   const mpdu *m)
{
    const uint8_t *p = m->body;
    uint32_t left = m->length, length, step;

    if (!peer->port_open)
        return note(rx, AIC_RX_PORT_CLOSED);
    if (left < SUBFRAME)
        return note(rx, AIC_RX_AMSDU);
    /*
     * Look at all subframes first: when one is bad, the A-MSDU flag itself
     * may be forged and nothing of the frame can be trusted. Fewer bytes
     * than a subframe header at the end are ignored.
     */
    while (left >= SUBFRAME) {
        if (same(p, rfc1042))
            return note(rx, AIC_RX_AMSDU_SPOOF);
        length = get16be(p + 12);
        if (length < 3 || length > left - SUBFRAME)
            return note(rx, AIC_RX_AMSDU);
        step = (SUBFRAME + length + 3) & ~3u;
        if (step >= left)
            break;
        p += step;
        left -= step;
    }
    p = m->body;
    left = m->length;
    while (left >= SUBFRAME) {
        const uint8_t *destination = p, *source = p + 6;

        length = get16be(p + 12);
        if (peer->access_point ? !same(source, peer->remote)
                               : !(destination[0] & 1) &&
                                     !same(destination, peer->local))
            note(rx, AIC_RX_AMSDU_ADDRESS);
        else if (!peer->access_point && same(source, peer->local))
            note(rx, AIC_RX_ECHO);
        else
            emit(rx, peer, m, destination, source, p + SUBFRAME, length);
        step = (SUBFRAME + length + 3) & ~3u;
        if (step >= left)
            break;
        p += step;
        left -= step;
    }
    return AIC_RX_OK;
}

static void fragment_drop(aic_rx *rx, aic_rx_fragment *f)
{
    if (f->slot)
        slot_free(rx, f->slot);
    f->slot = 0;
}

static void fragments_drop(aic_rx *rx, aic_rx_peer *peer)
{
    for (uint32_t i = 0; i < AIC_RX_FRAGMENTS; i++)
        fragment_drop(rx, &peer->fragment[i]);
}

static aic_rx_fragment *fragment_find(aic_rx_peer *peer, uint8_t tid,
                                      uint16_t sequence)
{
    for (uint32_t i = 0; i < AIC_RX_FRAGMENTS; i++) {
        aic_rx_fragment *f = &peer->fragment[i];

        if (f->slot && f->tid == tid && f->sequence == sequence)
            return f;
    }
    return NULL;
}

static aic_rx_reason fragment_start(aic_rx *rx, aic_rx_peer *peer,
                                    const mpdu *m, uint8_t tid, uint32_t now)
{
    aic_rx_fragment *f = fragment_find(peer, tid, m->sequence);
    uint8_t *data;

    /* The same place again, a free one, or the oldest. */
    if (!f) {
        f = &peer->fragment[0];
        for (uint32_t i = 0; i < AIC_RX_FRAGMENTS; i++) {
            aic_rx_fragment *other = &peer->fragment[i];

            if (!other->slot) {
                f = other;
                break;
            }
            if (now - other->time > now - f->time)
                f = other;
        }
    }
    if (f->slot)
        note(rx, AIC_RX_FRAGMENT);
    fragment_drop(rx, f);
    if (m->length > rx->config.slot_size - 24)
        return note(rx, AIC_RX_NO_BUFFER);
    f->slot = slot_alloc(rx);
    if (!f->slot)
        return note(rx, AIC_RX_NO_BUFFER);
    data = slot_data(rx, f->slot);
    memcpy(data, m->frame, 24);
    memcpy(data + 24, m->body, m->length);
    f->length = m->length;
    f->tid = tid;
    f->sequence = m->sequence;
    f->next = 1;
    f->cipher = m->cipher;
    f->key = m->key;
    f->pn = m->pn;
    f->time = now;
    return AIC_RX_OK;
}

static aic_rx_reason deliver_fragment(aic_rx *rx, aic_rx_peer *peer,
                                      const mpdu *m, uint32_t now)
{
    uint8_t tid = m->qos ? m->tid : (uint8_t)TID_PLAIN;
    aic_rx_reason reason;
    aic_rx_fragment *f;
    uint8_t *data;
    mpdu whole;

    if (!m->length)
        return note(rx, AIC_RX_FRAGMENT);
    if (!m->fragment)
        return fragment_start(rx, peer, m, tid, now);
    f = fragment_find(peer, tid, m->sequence);
    if (!f)
        return note(rx, AIC_RX_FRAGMENT);
    data = slot_data(rx, f->slot);
    /*
     * All parts must come from one MSDU: same addresses, same key and
     * packet numbers without a gap. Otherwise an attacker could combine
     * pieces of different frames (CVE-2020-24586, -24587, -26146, -26147).
     */
    if (f->next != m->fragment || f->cipher != m->cipher ||
        f->key != m->key || (has_pn(m->cipher) && m->pn != f->pn + 1) ||
        memcmp(data + 4, m->frame + 4, 18)) {
        fragment_drop(rx, f);
        return note(rx, AIC_RX_FRAGMENT);
    }
    if (now - f->time >= AIC_RX_FRAGMENT_MS) {
        fragment_drop(rx, f);
        return note(rx, AIC_RX_FRAGMENT_TIMEOUT);
    }
    if (m->length > rx->config.slot_size - 24 - f->length) {
        fragment_drop(rx, f);
        return note(rx, AIC_RX_NO_BUFFER);
    }
    memcpy(data + 24 + f->length, m->body, m->length);
    f->length += m->length;
    f->next++;
    f->pn = m->pn;
    if (m->more)
        return AIC_RX_OK;
    whole = *m;
    whole.frame = data;
    whole.body = data + 24;
    whole.length = f->length;
    reason = emit(rx, peer, &whole,
                  peer->access_point ? data + 16 : data + 4,
                  peer->access_point ? data + 10 : data + 16, whole.body,
                  whole.length);
    fragment_drop(rx, f);
    return reason;
}

/* An MPDU in its final order: replay check, then up. */
static aic_rx_reason deliver(aic_rx *rx, aic_rx_peer *peer, const mpdu *m,
                             uint32_t now)
{
    if (m->cipher != AIC_CIPHER_NONE) {
        aic_rx_key *key = find_key(peer, m);

        if (!key)
            return note(rx, AIC_RX_NO_KEY);
        if (has_pn(m->cipher) && !pn_accept(key, m->tid, m->pn, now))
            return note(rx, AIC_RX_REPLAY);
    }
    if (m->more || m->fragment)
        return deliver_fragment(rx, peer, m, now);
    if (m->amsdu)
        return deliver_amsdu(rx, peer, m);
    return emit(rx, peer, m,
                peer->access_point ? m->frame + 16 : m->frame + 4,
                peer->access_point ? m->frame + 10 : m->frame + 16, m->body,
                m->length);
}

/* ---- Reordering ---- */

static uint32_t distance(uint32_t to, uint32_t from)
{
    return (to - from) & (SEQUENCES - 1);
}

static uint64_t place(uint32_t sequence)
{
    return (uint64_t)1 << (sequence % AIC_RX_WINDOW);
}

static void count_time(uint32_t times[AIC_RX_TIMES], uint32_t *most,
                       uint32_t ms)
{
    static const uint8_t limits[AIC_RX_TIMES - 1] = {2, 10, 20, 50, 200};
    uint32_t i = 0;

    while (i < AIC_RX_TIMES - 1 && ms >= limits[i])
        i++;
    times[i]++;
    if (ms > *most)
        *most = ms;
}

/* Moves head over numbers that nobody waits for any more. */
static void skip(aic_rx *rx, aic_rx_tid *t, uint32_t n, aic_rx_cause cause,
                 uint32_t now)
{
    rx->count[AIC_RX_GAPS] += n;
    rx->order.skipped[cause] += n;
    t->head = (uint16_t)distance(t->head + n, 0);
    if (n > AIC_RX_WINDOW)
        n = AIC_RX_WINDOW;
    for (uint32_t i = 1; i <= n; i++) {
        const uint32_t sequence = distance(t->head, i);

        t->given_up |= place(sequence);
        t->given_up_at[sequence % AIC_RX_WINDOW] = now;
    }
}

static void step_head(aic_rx_tid *t)
{
    t->given_up &= ~place(t->head);
    t->last = (uint16_t)(t->head << 4);
    t->last_valid = 1;
    t->head = (uint16_t)((t->head + 1) & (SEQUENCES - 1));
}

static void release(aic_rx *rx, aic_rx_peer *peer, aic_rx_tid *t, uint32_t now)
{
    uint16_t *entry = &t->slot[t->head % AIC_RX_WINDOW];
    uint32_t number = *entry;
    const aic_rx_slot *slot = &rx->config.slots[number - 1];
    mpdu m;

    *entry = 0;
    t->stored--;
    count_time(rx->order.waited, &rx->order.waited_most, now - slot->time);
    step_head(t);
    /* It was parsed before it was stored; the result is the same. */
    if (parse(slot_data(rx, number), slot->length, slot->cipher, slot->rssi,
              &m) == AIC_RX_OK)
        deliver(rx, peer, &m, now);
    slot_free(rx, number);
}

static void release_run(aic_rx *rx, aic_rx_peer *peer, aic_rx_tid *t,
                        uint32_t now)
{
    while (t->stored && t->slot[t->head % AIC_RX_WINDOW])
        release(rx, peer, t, now);
}

/* Moves the window; target is ahead of head. */
static void advance(aic_rx *rx, aic_rx_peer *peer, aic_rx_tid *t,
                    uint32_t target, aic_rx_cause cause, uint32_t now)
{
    while (t->head != target) {
        if (!t->stored) {
            skip(rx, t, distance(target, t->head), cause, now);
            break;
        }
        if (t->slot[t->head % AIC_RX_WINDOW]) {
            release(rx, peer, t, now);
        } else {
            skip(rx, t, 1, cause, now);
        }
    }
}

/* Distance of the first stored frame; only with stored != 0. */
static uint32_t first_stored(const aic_rx_tid *t)
{
    uint32_t i = 0;

    while (i < AIC_RX_WINDOW - 1 && !t->slot[(t->head + i) % AIC_RX_WINDOW])
        i++;
    return i;
}

static void flush(aic_rx *rx, aic_rx_peer *peer, aic_rx_tid *t, uint32_t now)
{
    while (t->stored) {
        advance(rx, peer, t,
                distance(t->head + first_stored(t), 0), AIC_RX_BY_FLUSH, now);
        release_run(rx, peer, t, now);
    }
}

static void start(aic_rx_tid *t, uint32_t head, uint32_t window)
{
    t->head = (uint16_t)head;
    t->window = (uint16_t)window;
    t->old_run = 0;
    t->given_up = 0;
    t->active = 1;
}

static aic_rx_reason reorder(aic_rx *rx, aic_rx_peer *peer, aic_rx_tid *t,
                             const mpdu *m, uint32_t frame_length,
                             uint32_t now)
{
    uint32_t ahead;
    int stale = 0;

    if (has_pn(m->cipher)) {
        const aic_rx_key *key = find_key(peer, m);

        stale = key && !pn_state(key, m->tid, m->pn, now);
    }
    if (!t->active) {
        uint32_t head = m->sequence;

        /* Without the start number of the agreement, go on after the last
         * frame when this one is near it, so that a gap is noticed. */
        if (t->last_valid) {
            uint32_t next = distance((t->last >> 4) + 1u, 0);

            if (distance(head, next) < AIC_RX_WINDOW)
                head = next;
        }
        start(t, head, AIC_RX_WINDOW);
    }
    ahead = distance(m->sequence, t->head);
    if (ahead >= SEQUENCES / 2) {
        if (SEQUENCES - ahead <= AIC_RX_WINDOW &&
            (t->given_up & place(m->sequence))) {
            t->given_up &= ~place(m->sequence);
            count_time(rx->order.late, &rx->order.late_most,
                       now - t->given_up_at[m->sequence % AIC_RX_WINDOW]);
        }
        /*
         * Behind the window. The firmware does not report a new agreement,
         * so a peer that restarts its numbers would be ignored for up to
         * 2048 frames: follow it after a run of such frames. Their packet
         * numbers must still be new.
         */
        if (stale || SEQUENCES - ahead <= AIC_RX_WINDOW ||
            ++t->old_run < RESYNC_FRAMES)
            return note(rx, AIC_RX_OLD);
        note(rx, AIC_RX_RESYNC);
        flush(rx, peer, t, now);
        start(t, m->sequence, t->window);
        ahead = 0;
    }
    /* The sequence number is not authenticated: a replayed frame must not
     * move the window. */
    if (stale)
        return note(rx, AIC_RX_REPLAY);
    t->old_run = 0;
    if (ahead >= t->window) {
        advance(rx, peer, t, distance(m->sequence + 1u, t->window),
                AIC_RX_BY_WINDOW, now);
        release_run(rx, peer, t, now);
        ahead = distance(m->sequence, t->head);
    }
    if (t->slot[m->sequence % AIC_RX_WINDOW])
        return note(rx, AIC_RX_DUPLICATE);
    while (ahead) {
        uint32_t number = 0, first;

        if (frame_length <= rx->config.slot_size)
            number = slot_alloc(rx);
        if (number) {
            aic_rx_slot *slot = &rx->config.slots[number - 1];

            memcpy(slot_data(rx, number), m->frame, frame_length);
            slot->length = frame_length;
            slot->cipher = m->cipher;
            slot->rssi = m->rssi;
            slot->time = now;
            t->slot[m->sequence % AIC_RX_WINDOW] = (uint16_t)number;
            t->stored++;
            return AIC_RX_OK;
        }
        /* No room: give up the first gap, in order, until there is. */
        note(rx, AIC_RX_NO_BUFFER);
        first = t->stored ? first_stored(t) : ahead;
        if (first > ahead)
            first = ahead;
        advance(rx, peer, t, distance(t->head + first, 0), AIC_RX_BY_BUFFER,
                now);
        release_run(rx, peer, t, now);
        ahead = distance(m->sequence, t->head);
    }
    step_head(t);
    {
        aic_rx_reason reason = deliver(rx, peer, m, now);

        release_run(rx, peer, t, now);
        return reason;
    }
}

/* ---- Frames ---- */

static aic_rx_peer *find_peer(aic_rx *rx, uint8_t station)
{
    for (size_t i = 0; i < rx->config.peer_count; i++) {
        aic_rx_peer *peer = &rx->config.peers[i];

        if (peer->used && peer->station == station)
            return peer;
    }
    return NULL;
}

static aic_rx_peer *match_peer(aic_rx *rx, const aic_rx_info *info,
                               const uint8_t *transmitter)
{
    for (size_t i = 0; i < rx->config.peer_count; i++) {
        aic_rx_peer *peer = &rx->config.peers[i];

        if (!peer->used || (info->vif != 0xff && info->vif != peer->vif))
            continue;
        if (info->station != 0xff ? info->station == peer->station
                                  : same(transmitter, peer->remote))
            return peer;
    }
    return NULL;
}

static aic_rx_reason control(aic_rx *rx, const aic_rx_info *info,
                             const uint8_t *frame, uint32_t now)
{
    aic_rx_peer *peer;
    uint32_t kind;

    /* Only a block-ack request with a compressed bitmap is of interest. */
    if (frame[0] != 0x84 || info->length < 20)
        return note(rx, AIC_RX_NOT_FOR_HOST);
    kind = get16(frame + 16);
    peer = match_peer(rx, info, frame + 10);
    if (!peer)
        return note(rx, AIC_RX_UNKNOWN_PEER);
    if (!same(frame + 4, peer->local) || !same(frame + 10, peer->remote))
        return note(rx, AIC_RX_WRONG_ADDRESS);
    if (((kind >> 1) & 0x0f) != 2 ||
        !aic_rx_bar(rx, peer->station, (uint8_t)(kind >> 12),
                    (uint16_t)(get16(frame + 18) >> 4), now))
        return note(rx, AIC_RX_MALFORMED);
    return AIC_RX_OK;
}

static aic_rx_reason management(aic_rx *rx, const aic_rx_info *info,
                                const uint8_t *frame, uint32_t now)
{
    uint32_t header = 24, security;
    aic_rx_mgmt mgmt;
    uint64_t pn;
    uint8_t id;

    if (info->length >= 16 && (frame[0] & 0x0f) == 0x04)
        return control(rx, info, frame, now);
    if (info->length < header || (frame[0] & 0x0f) || (frame[1] & 3))
        return note(rx, AIC_RX_MALFORMED);
    if ((frame[1] & 0x04) || (frame[22] & 0x0f))
        return note(rx, AIC_RX_FRAGMENT);
    if (frame[1] & 0x80) /* HT control */
        header += 4;
    if (info->length < header)
        return note(rx, AIC_RX_MALFORMED);
    memset(&mgmt, 0, sizeof(mgmt));
    if (frame[1] & 0x40) {
        aic_rx_peer *peer = match_peer(rx, info, frame + 10);
        aic_rx_key *key;

        if (info->cipher == AIC_CIPHER_NONE)
            return note(rx, AIC_RX_UNDECRYPTED);
        if (info->cipher < AIC_CIPHER_CCMP128 ||
            info->cipher > AIC_CIPHER_GCMP256)
            return note(rx, AIC_RX_CIPHER);
        if (!peer)
            return note(rx, AIC_RX_UNKNOWN_PEER);
        if (!same(frame + 4, peer->local) || !same(frame + 10, peer->remote))
            return note(rx, AIC_RX_WRONG_ADDRESS);
        security = security_header(frame + header, info->length - header,
                                   info->cipher, &id, &pn);
        if (!security)
            return note(rx, AIC_RX_MALFORMED);
        key = &peer->pairwise[id];
        if (key->cipher == AIC_CIPHER_NONE)
            return note(rx, AIC_RX_NO_KEY);
        if (key->cipher != info->cipher)
            return note(rx, AIC_RX_CIPHER);
        if (!pn_accept(key, PN_MGMT, pn, now))
            return note(rx, AIC_RX_REPLAY);
        header += security;
        mgmt.cipher = info->cipher;
    }
    mgmt.header = frame;
    mgmt.body = frame + header;
    mgmt.body_length = info->length - header;
    mgmt.frequency = info->frequency;
    mgmt.vif = info->vif;
    mgmt.station = info->station;
    mgmt.rssi = info->rssi;
    note(rx, AIC_RX_MANAGEMENT);
    if (rx->config.mgmt)
        rx->config.mgmt(rx->config.context, &mgmt);
    return AIC_RX_OK;
}

/* Rules that do not depend on the order of the frames. */
static aic_rx_reason admit(aic_rx_peer *peer, const mpdu *m)
{
    const uint8_t *frame = m->frame;

    if ((frame[1] & 3) != (peer->access_point ? 1 : 2) ||
        !same(frame + 10, peer->remote))
        return AIC_RX_WRONG_ADDRESS;
    if (!same(frame + 4, peer->local) && (peer->access_point || !m->group))
        return AIC_RX_WRONG_ADDRESS;
    if (!peer->access_point && m->group && same(frame + 16, peer->local))
        return AIC_RX_ECHO;
    /* Neither exists for group frames, and an A-MSDU is never fragmented. */
    if ((m->more || m->fragment) && (m->group || m->amsdu))
        return AIC_RX_FRAGMENT;
    if (m->amsdu && m->group)
        return AIC_RX_AMSDU;
    if (m->cipher != AIC_CIPHER_NONE) {
        const aic_rx_key *key = find_key(peer, m);

        if (!key)
            return AIC_RX_NO_KEY;
        if (key->cipher != m->cipher)
            return AIC_RX_CIPHER;
    } else if (has_keys(peer) &&
               (m->group || m->more || m->fragment || m->amsdu ||
                !is_eapol(m->body, m->length))) {
        /* A repeated handshake message may still come in the clear. */
        return AIC_RX_PLAINTEXT;
    }
    return AIC_RX_OK;
}

aic_rx_reason aic_rx_frame(aic_rx *rx, const uint8_t *data, size_t length,
                           uint32_t now)
{
    const uint8_t *frame;
    aic_rx_reason reason;
    aic_rx_peer *peer;
    aic_rx_info info;
    aic_rx_tid *t;
    uint16_t control_field;
    mpdu m;

    if (!aic_rx_get_info(data, length, &info))
        return note(rx, AIC_RX_MALFORMED);
    frame = data + AIC_RX_DESCRIPTOR;
    if (info.monitor || !info.upload)
        return note(rx, AIC_RX_NOT_FOR_HOST);
    if (info.error)
        return note(rx, AIC_RX_ERROR);
    if (info.management)
        return management(rx, &info, frame, now);
    if (info.four_address)
        return note(rx, AIC_RX_FOUR_ADDRESS);
    reason = parse(frame, info.length, info.cipher, info.rssi, &m);
    if (reason != AIC_RX_OK)
        return note(rx, reason);
    peer = match_peer(rx, &info, frame + 10);
    if (!peer)
        return note(rx, AIC_RX_UNKNOWN_PEER);
    reason = admit(peer, &m);
    if (reason != AIC_RX_OK)
        return note(rx, reason);
    /* Group frames have their own numbers and are never aggregated. Nor may
     * an unprotected EAPOL frame move the window of protected ones. */
    if (m.group || (m.cipher == AIC_CIPHER_NONE && has_keys(peer)))
        return deliver(rx, peer, &m, now);
    t = m.qos ? &peer->tid[m.tid] : &peer->plain;
    if (t->active && !t->manual && !info.reorder) {
        /* The agreement has ended. */
        flush(rx, peer, t, now);
        t->active = 0;
    }
    control_field = (uint16_t)get16(frame + 22);
    if (!t->active && m.retry && t->last_valid && t->last == control_field)
        return note(rx, AIC_RX_DUPLICATE);
    if (m.qos && (info.reorder || t->active)) {
        /* Fragments are not allowed under a block-ack agreement. */
        if (m.more || m.fragment)
            return note(rx, AIC_RX_FRAGMENT);
        return reorder(rx, peer, t, &m, info.length, now);
    }
    t->last = control_field;
    t->last_valid = 1;
    return deliver(rx, peer, &m, now);
}

uint32_t aic_rx_poll(aic_rx *rx, uint32_t now)
{
    uint32_t next = AIC_RX_IDLE;

    for (size_t i = 0; i < rx->config.peer_count; i++) {
        aic_rx_peer *peer = &rx->config.peers[i];

        if (!peer->used)
            continue;
        for (uint32_t tid = 0; tid < AIC_RX_TIDS; tid++) {
            aic_rx_tid *t = &peer->tid[tid];

            while (t->stored) {
                uint32_t target = distance(t->head + first_stored(t), 0);
                uint32_t number = t->slot[target % AIC_RX_WINDOW];
                uint32_t age = now - rx->config.slots[number - 1].time;

                if (age < AIC_RX_REORDER_MS) {
                    if (AIC_RX_REORDER_MS - age < next)
                        next = AIC_RX_REORDER_MS - age;
                    break;
                }
                note(rx, AIC_RX_TIMEOUTS);
                advance(rx, peer, t, target, AIC_RX_BY_TIMEOUT, now);
                release_run(rx, peer, t, now);
            }
        }
        for (uint32_t j = 0; j < AIC_RX_FRAGMENTS; j++) {
            aic_rx_fragment *f = &peer->fragment[j];
            uint32_t age = now - f->time;

            if (!f->slot)
                continue;
            if (age >= AIC_RX_FRAGMENT_MS) {
                note(rx, AIC_RX_FRAGMENT_TIMEOUT);
                fragment_drop(rx, f);
            } else if (AIC_RX_FRAGMENT_MS - age < next) {
                next = AIC_RX_FRAGMENT_MS - age;
            }
        }
    }
    return next;
}

/* ---- Configuration ---- */

int aic_rx_init(aic_rx *rx, const aic_rx_config *config)
{
    memset(rx, 0, sizeof(*rx));
    if (!config->peers || !config->peer_count || !config->msdu ||
        !config->slots || !config->buffers || !config->slot_count ||
        config->slot_count > 65535 || config->slot_size < 256)
        return 0;
    rx->config = *config;
    memset(config->peers, 0, config->peer_count * sizeof(*config->peers));
    memset(config->slots, 0, config->slot_count * sizeof(*config->slots));
    return 1;
}

static void tid_drop(aic_rx *rx, aic_rx_tid *t)
{
    for (uint32_t i = 0; i < AIC_RX_WINDOW; i++)
        if (t->slot[i])
            slot_free(rx, t->slot[i]);
    memset(t, 0, sizeof(*t));
}

static void peer_drop(aic_rx *rx, aic_rx_peer *peer)
{
    for (uint32_t i = 0; i < AIC_RX_TIDS; i++)
        tid_drop(rx, &peer->tid[i]);
    fragments_drop(rx, peer);
    memset(peer, 0, sizeof(*peer));
}

int aic_rx_peer_add(aic_rx *rx, uint8_t station, uint8_t vif,
                    int access_point, const uint8_t local[6],
                    const uint8_t remote[6])
{
    aic_rx_peer *peer = find_peer(rx, station);

    if (station == 0xff || (remote[0] & 1))
        return 0;
    for (size_t i = 0; !peer && i < rx->config.peer_count; i++)
        if (!rx->config.peers[i].used)
            peer = &rx->config.peers[i];
    if (!peer)
        return 0;
    peer_drop(rx, peer);
    peer->used = 1;
    peer->access_point = access_point != 0;
    peer->station = station;
    peer->vif = vif;
    memcpy(peer->local, local, 6);
    memcpy(peer->remote, remote, 6);
    return 1;
}

void aic_rx_peer_remove(aic_rx *rx, uint8_t station)
{
    aic_rx_peer *peer = find_peer(rx, station);

    if (peer)
        peer_drop(rx, peer);
}

int aic_rx_set_port(aic_rx *rx, uint8_t station, int open)
{
    aic_rx_peer *peer = find_peer(rx, station);

    if (!peer)
        return 0;
    peer->port_open = open != 0;
    return 1;
}

int aic_rx_set_key(aic_rx *rx, uint8_t station, int pairwise, uint8_t key_id,
                   aic_cipher cipher, uint64_t rx_pn, uint32_t now)
{
    aic_rx_peer *peer = find_peer(rx, station);
    aic_rx_key *key;

    if (!peer || key_id > 3 || cipher <= AIC_CIPHER_NONE ||
        cipher >= AIC_CIPHER_WAPI || rx_pn >> 48)
        return 0;
    key = pairwise ? &peer->pairwise[key_id] : &peer->group[key_id];
    /* What waits was received under the old rules. */
    aic_rx_flush(rx, station, now);
    fragments_drop(rx, peer);
    if (key->cipher == (uint8_t)cipher) {
        for (uint32_t i = 0; i < AIC_RX_COUNTERS_PN; i++)
            if (!key->rekey || key->pn[i] > key->old_pn[i])
                key->old_pn[i] = key->pn[i];
        key->rekey = 1;
    } else {
        key->rekey = 0;
    }
    key->installed = now;
    key->cipher = (uint8_t)cipher;
    for (uint32_t i = 0; i < AIC_RX_COUNTERS_PN; i++)
        key->pn[i] = rx_pn;
    return 1;
}

int aic_rx_clear_key(aic_rx *rx, uint8_t station, int pairwise, uint8_t key_id)
{
    aic_rx_peer *peer = find_peer(rx, station);
    aic_rx_key *key;

    if (!peer || key_id > 3)
        return 0;
    key = pairwise ? &peer->pairwise[key_id] : &peer->group[key_id];
    memset(key, 0, sizeof(*key));
    fragments_drop(rx, peer);
    return 1;
}

int aic_rx_ba_add(aic_rx *rx, uint8_t station, uint8_t tid, uint16_t begin,
                  uint16_t window, uint32_t now)
{
    aic_rx_peer *peer = find_peer(rx, station);
    aic_rx_tid *t;

    if (!peer || tid >= AIC_RX_TIDS || begin >= SEQUENCES)
        return 0;
    t = &peer->tid[tid];
    flush(rx, peer, t, now);
    if (!window || window > AIC_RX_WINDOW)
        window = AIC_RX_WINDOW;
    start(t, begin, window);
    t->manual = 1;
    return 1;
}

int aic_rx_ba_delete(aic_rx *rx, uint8_t station, uint8_t tid, uint32_t now)
{
    aic_rx_peer *peer = find_peer(rx, station);
    aic_rx_tid *t;

    if (!peer || tid >= AIC_RX_TIDS)
        return 0;
    t = &peer->tid[tid];
    flush(rx, peer, t, now);
    t->active = 0;
    t->manual = 0;
    return 1;
}

int aic_rx_bar(aic_rx *rx, uint8_t station, uint8_t tid, uint16_t begin,
               uint32_t now)
{
    aic_rx_peer *peer = find_peer(rx, station);
    aic_rx_tid *t;

    if (!peer || tid >= AIC_RX_TIDS || begin >= SEQUENCES)
        return 0;
    t = &peer->tid[tid];
    /* Old requests, and those without an agreement, change nothing. */
    if (!t->active || distance(begin, t->head) >= SEQUENCES / 2)
        return 1;
    advance(rx, peer, t, begin, AIC_RX_BY_REQUEST, now);
    release_run(rx, peer, t, now);
    return 1;
}

int aic_rx_flush(aic_rx *rx, uint8_t station, uint32_t now)
{
    aic_rx_peer *peer = find_peer(rx, station);

    if (!peer)
        return 0;
    for (uint32_t i = 0; i < AIC_RX_TIDS; i++)
        flush(rx, peer, &peer->tid[i], now);
    return 1;
}

/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of core/aic_rx.c. With -DAIC_VENDOR_HEADERS the descriptor is also
 * compared with the vendor's rwnx_rx.h. */
#undef NDEBUG
#include "../core/aic_rx.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { STA = 3, SLOTS = 80, SLOT_SIZE = 2048 };
static const uint8_t ap[6] = {0x02, 0xaa, 0, 0, 0, 1};
static const uint8_t me[6] = {0x02, 0xbb, 0, 0, 0, 2};
static const uint8_t server[6] = {0x02, 0xcc, 0, 0, 0, 3};
static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static aic_rx rx;
static aic_rx_peer peers[2];
static aic_rx_slot slots[SLOTS];
static uint8_t *buffers;
static uint32_t now;

/* What came up: the marks of the MSDUs in order. */
static unsigned marks[4096], delivered, managed;
static aic_rx_msdu last;
static uint8_t last_payload[4096];
static aic_rx_mgmt last_mgmt;

static void on_msdu(void *context, const aic_rx_msdu *msdu)
{
    assert(context == &rx);
    last = *msdu;
    if (msdu->payload_length <= sizeof(last_payload))
        memcpy(last_payload, msdu->payload, msdu->payload_length);
    if (delivered < 4096)
        marks[delivered] = msdu->payload_length >= 10
                               ? msdu->payload[8] | msdu->payload[9] << 8
                               : 0;
    delivered++;
}

static void on_mgmt(void *context, const aic_rx_mgmt *frame)
{
    volatile uint8_t sink = 0;

    assert(context == &rx);
    for (size_t i = 0; i < frame->body_length; i++)
        sink ^= frame->body[i];
    (void)sink;
    last_mgmt = *frame;
    managed++;
}

static void setup(int open, size_t slot_count)
{
    aic_rx_config config = {
        .peers = peers, .peer_count = 2, .slots = slots,
        .slot_count = slot_count, .buffers = buffers, .slot_size = SLOT_SIZE,
        .msdu = on_msdu, .mgmt = on_mgmt, .context = &rx};

    assert(aic_rx_init(&rx, &config));
    assert(aic_rx_peer_add(&rx, STA, 0, 0, me, ap));
    assert(aic_rx_set_port(&rx, STA, open));
    delivered = managed = 0;
    now = 0xffffff00; /* wraps during the tests */
}

static unsigned slots_used(void)
{
    unsigned n = 0;

    for (int i = 0; i < SLOTS; i++)
        n += slots[i].used;
    return n;
}

/* Frame under construction. */
typedef struct {
    int tid;        /* < 0: no QoS */
    unsigned seq, frag, more, retry, reorder, amsdu;
    int cipher;
    unsigned key;
    uint64_t pn;
    const uint8_t *a1, *a3;
    unsigned type;  /* EtherType; 0: body as given */
    unsigned mark;
    const uint8_t *body;
    size_t length;
} spec;

static size_t build(uint8_t *p, const spec *s)
{
    uint8_t *f = p + AIC_RX_DESCRIPTOR, *q = f + 24;
    size_t n;

    memset(p, 0, AIC_RX_DESCRIPTOR + 40);
    f[0] = s->tid < 0 ? 0x08 : 0x88;
    f[1] = (uint8_t)(2 | s->more << 2 | s->retry << 3 |
                     (s->cipher ? 0x40 : 0));
    memcpy(f + 4, s->a1 ? s->a1 : me, 6);
    memcpy(f + 10, ap, 6);
    memcpy(f + 16, s->a3 ? s->a3 : server, 6);
    f[22] = (uint8_t)(s->seq << 4 | s->frag);
    f[23] = (uint8_t)(s->seq >> 4);
    if (s->tid >= 0) {
        *q++ = (uint8_t)(s->tid | s->amsdu << 7);
        *q++ = 0;
    }
    if (s->cipher) {
        uint8_t tkip = s->cipher == AIC_CIPHER_TKIP;

        q[0] = (uint8_t)(tkip ? s->pn >> 8 : s->pn);
        q[1] = (uint8_t)(tkip ? 0 : s->pn >> 8);
        q[2] = (uint8_t)(tkip ? s->pn : 0);
        q[3] = (uint8_t)(s->key << 6 | (s->cipher > 1 ? 0x20 : 0));
        q += 4;
        if (s->cipher > 1) {
            for (int i = 2; i < 6; i++)
                *q++ = (uint8_t)(s->pn >> (8 * i));
        }
    }
    if (s->type) {
        memcpy(q, "\xaa\xaa\x03\0\0\0", 6);
        q[6] = (uint8_t)(s->type >> 8);
        q[7] = (uint8_t)s->type;
        q[8] = (uint8_t)s->mark;
        q[9] = (uint8_t)(s->mark >> 8);
        q += 10;
    }
    if (s->length)
        memcpy(q, s->body, s->length);
    q += s->length;
    n = (size_t)(q - f);
    p[0] = (uint8_t)n;
    p[1] = (uint8_t)(n >> 8);
    p[17] = (uint8_t)-55;
    p[36] = (uint8_t)(s->cipher << 2);
    p[48] = (uint8_t)(0x40 | s->reorder << 5);
    p[49] = 0;
    p[50] = STA;
    p[51] = 0xff;
    return AIC_RX_DESCRIPTOR + n;
}

/* Hands the frame over in a buffer of exactly its size. */
static aic_rx_reason raw(const uint8_t *p, size_t n)
{
    uint8_t *copy = malloc(n ? n : 1);
    aic_rx_reason reason;

    memcpy(copy, p, n);
    reason = aic_rx_frame(&rx, copy, n, now);
    free(copy);
    return reason;
}

static aic_rx_reason send(const spec *s)
{
    uint8_t p[8192];

    return raw(p, build(p, s));
}

static aic_rx_reason ba(unsigned seq)
{
    spec s = {.tid = 0, .seq = seq & 4095, .reorder = 1, .type = 0x0800,
              .mark = seq & 4095};

    return send(&s);
}


static void test_split(void)
{
    uint8_t b[600] = {0}, *copy;
    aic_split_frame f;
    aic_split s;
    size_t n = 0;

    /* Two data frames with odd lengths, then a confirmation. */
    b[0] = 5;
    n = 65;
    b[n] = 2;
    n += 62;
    b[n] = 8;
    b[n + 2] = 0x12;
    n += 12;
    copy = malloc(n);
    memcpy(copy, b, n);
    aic_split_init(&s, AIC_SPLIT_USB_DATA, copy, n);
    assert(aic_split_next(&s, &f) == 1 && f.type == AIC_FRAME_DATA);
    assert(f.length == 65 && f.data == copy);
    assert(aic_split_next(&s, &f) == 1 && f.length == 62);
    assert(aic_split_next(&s, &f) == 1 && f.type == 0x12 && f.length == 8);
    assert(f.data == copy + 131);
    assert(aic_split_next(&s, &f) == 0);
    /* Aligned buses skip the padding; the last one may lack it. */
    aic_split_init(&s, AIC_SPLIT_SDIO, copy, 65);
    assert(aic_split_next(&s, &f) == 1 && f.length == 65);
    assert(aic_split_next(&s, &f) == 0);
    aic_split_init(&s, AIC_SPLIT_USB_DATA, copy, 64);
    assert(aic_split_next(&s, &f) == -1 && aic_split_next(&s, &f) == 0);
    free(copy);
    memset(b, 0, sizeof(b));
    b[0] = 5;
    b[2] = 0x91;
    b[12] = 3;
    b[14] = 0x11;
    aic_split_init(&s, AIC_SPLIT_USB_MESSAGE, b, 19);
    assert(aic_split_next(&s, &f) == 1 && f.type == 0x11 && f.length == 5);
    assert(aic_split_next(&s, &f) == 1 && f.length == 3 && f.data == b + 16);
    assert(aic_split_next(&s, &f) == 0);
    aic_split_init(&s, AIC_SPLIT_USB_MESSAGE, b, 18);
    assert(aic_split_next(&s, &f) == 1 && aic_split_next(&s, &f) == -1);
    memset(b, 0, 80);
    b[0] = 1;
    b[64] = 1;
    aic_split_init(&s, AIC_SPLIT_SDIO, b, 128);
    assert(aic_split_next(&s, &f) == 1 && aic_split_next(&s, &f) == 1);
    assert(f.data == b + 64 && aic_split_next(&s, &f) == 0);
    aic_split_init(&s, AIC_SPLIT_SINGLE, b, 128);
    assert(aic_split_next(&s, &f) == 1 && aic_split_next(&s, &f) == 0);
    aic_split_init(&s, AIC_SPLIT_SDIO, b, 3);
    assert(aic_split_next(&s, &f) == 0);
}

static void test_plain(void)
{
    static const uint8_t header[24] = {
        0x08, 0x02, 0, 0, 0x02, 0xbb, 0, 0, 0, 2, 0x02, 0xaa, 0, 0, 0, 1,
        0x02, 0xcc, 0, 0, 0, 3, 0x30, 0x12};
    spec s = {.tid = -1, .seq = 0x123, .type = 0x0800, .mark = 7,
              .body = (const uint8_t *)"abc", .length = 3};
    uint8_t p[4096];
    size_t n;

    setup(1, SLOTS);
    assert(send(&s) == AIC_RX_OK && delivered == 1 && marks[0] == 7);
    assert(!memcmp(last.header, header, 24) && last.payload_length == 13);
    assert(!memcmp(last_payload, "\xaa\xaa\x03\0\0\0\x08\0\x07\0abc", 13));
    assert(last.ethertype == 0x0800 && last.rssi == -55 && last.tid == 0);
    assert(last.station == STA && last.vif == 0 && !last.cipher);
    /* Retry of the same number; the number again without the retry bit. */
    s.retry = 1;
    assert(send(&s) == AIC_RX_DUPLICATE);
    s.seq++;
    assert(send(&s) == AIC_RX_OK);
    s.tid = 6;
    assert(send(&s) == AIC_RX_OK && last.tid == 6);
    s.a1 = broadcast;
    assert(send(&s) == AIC_RX_OK && delivered == 4);
    assert(!memcmp(last.header + 4, broadcast, 6));

    memset(&s, 0, sizeof(s));
    s.type = 0x0800;
#define REJECT(change, reason)                                                \
    do {                                                                      \
        uint32_t before = rx.count[reason];                                   \
        n = build(p, &s);                                                     \
        change;                                                               \
        assert(raw(p, n) == (reason) && rx.count[reason] == before + 1);      \
        assert(delivered == 4);                                               \
    } while (0)
#define F (p + AIC_RX_DESCRIPTOR)
    REJECT(n--, AIC_RX_MALFORMED);
    REJECT(n = 59, AIC_RX_MALFORMED);
    REJECT(n = 0, AIC_RX_MALFORMED);
    REJECT(p[0] = 23, AIC_RX_MALFORMED);
    REJECT(p[0] = 25, AIC_RX_MALFORMED);
    REJECT(p[0] = 28, AIC_RX_MALFORMED);
    REJECT(p[48] = 0, AIC_RX_NOT_FOR_HOST);
    REJECT(p[48] |= 0x80, AIC_RX_NOT_FOR_HOST);
    REJECT(p[37] = 1, AIC_RX_ERROR);
    REJECT(p[36] = 0x20, AIC_RX_ERROR);
    REJECT(p[48] |= 4, AIC_RX_FOUR_ADDRESS);
    REJECT(F[1] |= 1, AIC_RX_FOUR_ADDRESS);
    REJECT(F[0] = 0xc8, AIC_RX_NO_DATA);
    REJECT(F[0] = 0x98, AIC_RX_MALFORMED);
    REJECT(F[0] = 0x80, AIC_RX_MALFORMED);
    REJECT(F[0] |= 1, AIC_RX_MALFORMED);
    REJECT(F[24] = 9, AIC_RX_MALFORMED);
    REJECT(F[1] |= 0x40, AIC_RX_UNDECRYPTED);
    REJECT(p[36] = 7 << 2, AIC_RX_CIPHER);
    REJECT(p[50] = 9, AIC_RX_UNKNOWN_PEER);
    REJECT(p[49] = 2, AIC_RX_UNKNOWN_PEER);
    REJECT((p[50] = 0xff, F[15] = 9), AIC_RX_UNKNOWN_PEER);
    REJECT(F[15] = 9, AIC_RX_WRONG_ADDRESS);
    REJECT(F[9] = 9, AIC_RX_WRONG_ADDRESS);
    REJECT(F[1] = 1, AIC_RX_WRONG_ADDRESS);
    REJECT((memcpy(F + 4, broadcast, 6), memcpy(F + 16, me, 6)), AIC_RX_ECHO);
    REJECT((memcpy(F + 4, broadcast, 6), F[24] |= 0x80), AIC_RX_AMSDU);
    REJECT((memcpy(F + 4, broadcast, 6), F[1] |= 4), AIC_RX_FRAGMENT);
    REJECT((F[0] = 0x08, F[1] |= 0x80), AIC_RX_MALFORMED);
#undef REJECT
    /* No station index, but a known address. HT control field. */
    s.length = 4;
    s.body = (const uint8_t *)"1234";
    n = build(p, &s);
    p[50] = 0xff;
    memmove(F + 30, F + 26, n - 4 - AIC_RX_DESCRIPTOR - 26);
    F[1] |= 0x80;
    assert(raw(p, n) == AIC_RX_OK && last.ethertype == 0x0800);
    assert(delivered == 5);
    aic_rx_peer_remove(&rx, STA);
    assert(send(&s) == AIC_RX_UNKNOWN_PEER && delivered == 5);
}

static void test_access_point(void)
{
    spec s = {.tid = 0, .type = 0x0800};
    uint8_t p[256];
    size_t n;

    setup(1, SLOTS);
    /* The peer is the station "ap", our BSSID is "me". */
    assert(aic_rx_peer_add(&rx, STA, 0, 1, me, ap));
    aic_rx_set_port(&rx, STA, 1);
    n = build(p, &s);
    F[1] = 1;
    assert(raw(p, n) == AIC_RX_OK && last.header[1] == 1);
    assert(!memcmp(last.header + 4, me, 6) && !memcmp(last.header + 10, ap, 6));
    assert(!memcmp(last.header + 16, server, 6));
    F[1] = 2;
    assert(raw(p, n) == AIC_RX_WRONG_ADDRESS);
}

static void test_port(void)
{
    static const uint8_t pae[6] = {0x01, 0x80, 0xc2, 0, 0, 3};
    spec s = {.tid = 0, .type = 0x0800};

    setup(0, SLOTS);
    assert(send(&s) == AIC_RX_PORT_CLOSED);
    s.type = 0x888e;
    assert(send(&s) == AIC_RX_OK && delivered == 1);
    assert(last.ethertype == 0x888e);
    s.a1 = pae;
    assert(send(&s) == AIC_RX_OK);
    s.a1 = broadcast;
    assert(send(&s) == AIC_RX_EAPOL_ADDRESS && delivered == 2);
}

static void test_order(void)
{
    setup(1, SLOTS);
    /* In order; the wrap at 4095. */
    for (unsigned i = 4000; i < 4200; i++)
        assert(ba(i) == AIC_RX_OK);
    assert(delivered == 200 && marks[95] == 4095 && marks[96] == 0);
    assert(!slots_used() && aic_rx_poll(&rx, now) == AIC_RX_IDLE);

    /* Out of order over the wrap. */
    setup(1, SLOTS);
    ba(4093);
    ba(1);
    ba(4095);
    ba(0);
    assert(delivered == 1 && slots_used() == 3);
    assert(ba(4095) == AIC_RX_DUPLICATE);
    ba(4094);
    assert(delivered == 5 && !slots_used());
    for (unsigned i = 0; i < 5; i++)
        assert(marks[i] == ((4093 + i) & 4095));
    assert(ba(0) == AIC_RX_OLD && delivered == 5);
    assert(!rx.count[AIC_RX_GAPS]);

    /* A gap that never closes. */
    setup(1, SLOTS);
    ba(10);
    ba(12);
    now += 20;
    ba(14);
    assert(aic_rx_poll(&rx, now) == 30 && delivered == 1);
    now += 29;
    assert(aic_rx_poll(&rx, now) == 1 && delivered == 1);
    now += 1;
    assert(aic_rx_poll(&rx, now) == 20 && delivered == 2);
    now += 20;
    assert(aic_rx_poll(&rx, now) == AIC_RX_IDLE && delivered == 3);
    assert(rx.count[AIC_RX_TIMEOUTS] == 2 && rx.count[AIC_RX_GAPS] == 2);
    assert(ba(11) == AIC_RX_OLD && !slots_used());
    ba(15);
    assert(delivered == 4);

    /* A jump past the window releases what falls out of it. */
    setup(1, SLOTS);
    ba(100);
    ba(102);
    ba(103);
    ba(166);
    assert(delivered == 3 && marks[1] == 102 && marks[2] == 103);
    assert(slots_used() == 1);
    ba(104);
    assert(delivered == 4);
    ba(1500);
    assert(delivered == 5 && marks[4] == 166 && slots_used() == 1);
    assert(aic_rx_flush(&rx, STA, now) && delivered == 6 && !slots_used());

    /* Fully reversed window. */
    setup(1, SLOTS);
    ba(4080);
    for (unsigned i = 63; i > 0; i--)
        assert(ba(4080 + i) == AIC_RX_OK);
    assert(delivered == 64 && marks[63] == ((4080 + 63) & 4095));

    /* The end of the agreement flushes. */
    setup(1, SLOTS);
    ba(5);
    ba(7);
    {
        spec s = {.tid = 0, .seq = 8, .type = 0x0800, .mark = 8};

        assert(send(&s) == AIC_RX_OK);
    }
    assert(delivered == 3 && marks[1] == 7 && marks[2] == 8);
    /* A new one goes on where the last frame was, so 9 is awaited. */
    ba(10);
    assert(delivered == 3);
    ba(9);
    assert(delivered == 5 && marks[3] == 9 && marks[4] == 10);

    /* The peer starts again with other numbers. */
    setup(1, SLOTS);
    ba(1000);
    for (unsigned i = 0; i < 15; i++)
        assert(ba(100 + i) == AIC_RX_OLD);
    assert(ba(115) == AIC_RX_OK && delivered == 2);
    assert(rx.count[AIC_RX_RESYNC] == 1);
    ba(116);
    assert(delivered == 3);

    /* Fragments under an agreement */
    {
        spec s = {.tid = 0, .seq = 117, .more = 1, .reorder = 1,
                  .type = 0x0800};

        assert(send(&s) == AIC_RX_FRAGMENT);
    }
    /* Removing the peer returns the buffers. */
    ba(120);
    assert(slots_used() == 1);
    aic_rx_peer_remove(&rx, STA);
    assert(!slots_used() && delivered == 3);
}

static void test_agreement(void)
{
    uint8_t p[128] = {20, 0};

    setup(1, SLOTS);
    assert(!aic_rx_ba_add(&rx, STA, 8, 0, 64, now));
    assert(!aic_rx_ba_add(&rx, STA, 0, 4096, 64, now));
    assert(!aic_rx_ba_add(&rx, 9, 0, 0, 64, now));
    assert(aic_rx_ba_add(&rx, STA, 0, 4090, 8, now));
    ba(4091);
    assert(!delivered);
    /* Window of 8: 4098 moves it to 4091. */
    ba(4098);
    assert(delivered == 1 && marks[0] == 4091);
    /* BAR: over a hole, an old one, and as a frame. */
    assert(aic_rx_bar(&rx, STA, 0, 1, now) && delivered == 1);
    assert(aic_rx_bar(&rx, STA, 0, 4095, now) && delivered == 1);
    assert(aic_rx_bar(&rx, STA, 0, 2, now));
    assert(delivered == 2 && marks[1] == 2);
    ba(6);
    F[0] = 0x84;
    memcpy(F + 4, me, 6);
    memcpy(F + 10, ap, 6);
    F[16] = 2 << 1;
    F[18] = 6 << 4;
    p[48] = 0x42;
    p[50] = STA;
    assert(raw(p, 80) == AIC_RX_OK && delivered == 3 && marks[2] == 6);
    F[16] = 0;
    assert(raw(p, 80) == AIC_RX_MALFORMED);
    F[0] = 0xb4;
    assert(raw(p, 80) == AIC_RX_NOT_FOR_HOST);
    ba(9);
    assert(aic_rx_ba_delete(&rx, STA, 0, now) && delivered == 4);
    assert(aic_rx_bar(&rx, STA, 0, 100, now) && delivered == 4);
}

static void test_no_buffer(void)
{
    uint8_t big[3000] = {0};
    spec s = {.tid = 0, .seq = 24, .reorder = 1, .type = 0x0800, .mark = 24,
              .body = big, .length = sizeof(big)};

    setup(1, 3);
    ba(10);
    ba(12);
    ba(14);
    ba(16);
    assert(delivered == 1 && slots_used() == 3);
    /* The first gap is given up, the order stays. */
    assert(ba(18) == AIC_RX_OK && delivered == 2 && marks[1] == 12);
    assert(ba(15) == AIC_RX_OK && delivered == 5);
    assert(marks[2] == 14 && marks[3] == 15 && marks[4] == 16);
    assert(ba(17) == AIC_RX_OK && delivered == 7 && !slots_used());
    /* A frame larger than a buffer cannot wait. */
    ba(20);
    ba(26);
    assert(send(&s) == AIC_RX_OK && delivered == 9);
    assert(marks[7] == 20 && marks[8] == 24 && slots_used() == 1);
    ba(25);
    assert(delivered == 11 && marks[10] == 26);
}

static void test_keys(void)
{
    spec s = {.tid = 0, .type = 0x0800, .cipher = AIC_CIPHER_CCMP128, .pn = 5};
    spec e = {.tid = 0, .type = 0x888e};

    setup(1, SLOTS);
    assert(send(&s) == AIC_RX_NO_KEY);
    assert(!aic_rx_set_key(&rx, STA, 1, 4, AIC_CIPHER_CCMP128, 0, now));
    assert(!aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_WAPI, 0, now));
    assert(!aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_NONE, 0, now));
    assert(!aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 1ull << 48,
                           now));
    assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now));
    assert(send(&s) == AIC_RX_OK && last.cipher == AIC_CIPHER_CCMP128);
    assert(send(&s) == AIC_RX_REPLAY);
    s.pn = 4;
    assert(send(&s) == AIC_RX_REPLAY);
    s.tid = 1; /* own counter */
    assert(send(&s) == AIC_RX_OK);
    s.tid = -1; /* shares the counter of TID 0 */
    assert(send(&s) == AIC_RX_REPLAY);
    s.pn = 6;
    assert(send(&s) == AIC_RX_OK);
    s.pn = 0x123456789abc;
    assert(send(&s) == AIC_RX_OK);
    s.pn--;
    assert(send(&s) == AIC_RX_REPLAY);
    s.pn += 2;
    s.key = 1;
    assert(send(&s) == AIC_RX_NO_KEY);
    s.key = 0;
    s.cipher = AIC_CIPHER_GCMP128;
    assert(send(&s) == AIC_RX_CIPHER);
    /* In the clear only EAPOL, and not to a group. */
    e.type = 0x0800;
    assert(send(&e) == AIC_RX_PLAINTEXT);
    e.type = 0x888e;
    assert(send(&e) == AIC_RX_OK);
    e.amsdu = 1;
    assert(send(&e) == AIC_RX_PLAINTEXT);
    e.amsdu = 0;
    e.more = 1;
    assert(send(&e) == AIC_RX_PLAINTEXT);
    e.more = 0;
    e.a1 = broadcast;
    assert(send(&e) == AIC_RX_PLAINTEXT);

    /* Group key with a start number. */
    s = (spec){.tid = 0, .type = 0x0806, .cipher = AIC_CIPHER_TKIP, .key = 1,
               .pn = 0x10203, .a1 = broadcast};
    assert(send(&s) == AIC_RX_NO_KEY);
    assert(aic_rx_set_key(&rx, STA, 0, 1, AIC_CIPHER_TKIP, 0x10203, now));
    assert(send(&s) == AIC_RX_REPLAY);
    s.pn++;
    assert(send(&s) == AIC_RX_OK);
    s.a1 = NULL;
    assert(send(&s) == AIC_RX_NO_KEY);
    assert(aic_rx_clear_key(&rx, STA, 0, 1));
    s.a1 = broadcast;
    s.pn++;
    assert(send(&s) == AIC_RX_NO_KEY);

    /* A security header without the extended IV bit. */
    {
        uint8_t p[256];
        size_t n;

        s = (spec){.type = 0x0800, .cipher = AIC_CIPHER_CCMP128,
                   .pn = 0x200000000000};
        n = build(p, &s);
        F[29] = 0;
        assert(raw(p, n) == AIC_RX_MALFORMED);
    }

    /* WEP has no packet number. The default keys are group keys. */
    setup(1, SLOTS);
    assert(aic_rx_set_key(&rx, STA, 0, 2, AIC_CIPHER_WEP, 0, now));
    s = (spec){.tid = -1, .type = 0x0800, .cipher = AIC_CIPHER_WEP, .key = 2};
    assert(send(&s) == AIC_RX_OK && send(&s) == AIC_RX_OK);
}

static aic_rx_reason ccmp(int tid, unsigned seq, uint64_t pn)
{
    spec s = {.tid = tid, .seq = seq, .reorder = 1, .type = 0x0800,
              .mark = seq, .cipher = AIC_CIPHER_CCMP128, .pn = pn};

    return send(&s);
}

static void test_replay_order(void)
{
    setup(1, SLOTS);
    assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now));
    /* Late frames have lower numbers; that is no replay. */
    assert(ccmp(0, 1, 101) == AIC_RX_OK);
    assert(ccmp(0, 3, 103) == AIC_RX_OK);
    assert(ccmp(0, 2, 102) == AIC_RX_OK && delivered == 3);
    /* A replay with a sequence number of the future leaves the window. */
    assert(ccmp(0, 500, 102) == AIC_RX_REPLAY);
    assert(ccmp(0, 4, 104) == AIC_RX_OK && delivered == 4);
    /* A replay that waited is found when it is its turn. */
    assert(ccmp(0, 7, 106) == AIC_RX_OK);
    assert(ccmp(0, 6, 106) == AIC_RX_OK);
    assert(ccmp(0, 5, 105) == AIC_RX_OK && delivered == 6);
    assert(rx.count[AIC_RX_REPLAY] == 2);
    /* Restarted numbers with old packet numbers are not followed. */
    for (int i = 0; i < 40; i++)
        assert(ccmp(0, 3000, 50) == AIC_RX_OLD);
    assert(!rx.count[AIC_RX_RESYNC]);
}

static void test_rekey(void)
{
    setup(1, SLOTS);
    assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now));
    assert(ccmp(0, 1, 5000) == AIC_RX_OK && ccmp(1, 1, 5001) == AIC_RX_OK);
    assert(ccmp(0, 3, 5003) == AIC_RX_OK && delivered == 2);
    assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now));
    assert(delivered == 3 && !slots_used());
    /* Frames of the old key that were on the way. */
    assert(ccmp(0, 4, 5004) == AIC_RX_OK && delivered == 4);
    assert(ccmp(0, 5, 5004) == AIC_RX_REPLAY);
    /* The new key. */
    assert(ccmp(1, 2, 1) == AIC_RX_OK && delivered == 5);
    assert(ccmp(0, 5, 2) == AIC_RX_OK && delivered == 6);
    assert(ccmp(0, 6, 2) == AIC_RX_REPLAY);
    assert(ccmp(5, 1, 3) == AIC_RX_OK && delivered == 7);
    assert(ccmp(5, 2, 3) == AIC_RX_REPLAY);
    /* Without a new frame the old counters end with the time. */
    assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now));
    now += AIC_RX_REKEY_MS;
    assert(ccmp(0, 6, 1) == AIC_RX_OK && ccmp(0, 7, 1) == AIC_RX_REPLAY);
}

static void test_fragments(void)
{
    spec a = {.tid = 0, .seq = 9, .more = 1, .type = 0x0800, .mark = 77,
              .cipher = AIC_CIPHER_CCMP128, .pn = 10,
              .body = (const uint8_t *)"one", .length = 3};
    spec b = {.tid = 0, .seq = 9, .frag = 1, .more = 1,
              .cipher = AIC_CIPHER_CCMP128, .pn = 11,
              .body = (const uint8_t *)"two", .length = 3};
    spec c = b;
    static uint8_t big[1500];

    c.frag = 2;
    c.more = 0;
    c.pn = 12;
    c.body = (const uint8_t *)"three";
    c.length = 5;
    setup(1, SLOTS);
#define KEY() assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now))
    KEY();
    assert(send(&a) == AIC_RX_OK && send(&b) == AIC_RX_OK && !delivered);
    assert(slots_used() == 1);
    assert(send(&c) == AIC_RX_OK && delivered == 1 && !slots_used());
    assert(last.payload_length == 21 && marks[0] == 77);
    assert(!memcmp(last_payload + 10, "onetwothree", 11));
    assert(!memcmp(last.header + 16, server, 6));

#define FAIL(change, reason)                                                  \
    do {                                                                      \
        spec x = b;                                                           \
        a.pn += 100;                                                          \
        b.pn = a.pn + 1;                                                      \
        a.seq = b.seq = (a.seq + 1) & 4095;                                   \
        x = b;                                                                \
        x.more = 0;                                                           \
        assert(send(&a) == AIC_RX_OK);                                        \
        change;                                                               \
        assert(send(&x) == (reason) && delivered == 1);                       \
        aic_rx_poll(&rx, now += AIC_RX_FRAGMENT_MS);                          \
        assert(!slots_used());                                                \
    } while (0)
    FAIL(x.pn++, AIC_RX_FRAGMENT);
    FAIL(x.frag = 2, AIC_RX_FRAGMENT);
    FAIL(x.seq++, AIC_RX_FRAGMENT);
    FAIL(x.a3 = ap, AIC_RX_FRAGMENT);
    FAIL(x.tid = -1, AIC_RX_FRAGMENT);
    FAIL(x.cipher = 0, AIC_RX_PLAINTEXT);
    FAIL(x.length = 0, AIC_RX_FRAGMENT);
    FAIL(x.amsdu = 1, AIC_RX_FRAGMENT);
    FAIL(x.pn = a.pn, AIC_RX_REPLAY);
    FAIL(now += AIC_RX_FRAGMENT_MS, AIC_RX_FRAGMENT_TIMEOUT);
    /* A new key clears what was collected (CVE-2020-24586, -24587). */
    FAIL(KEY(), AIC_RX_FRAGMENT);
    FAIL((assert(aic_rx_set_key(&rx, STA, 1, 1, AIC_CIPHER_CCMP128, 0, now)),
          x.key = 1),
         AIC_RX_FRAGMENT);
#undef FAIL
    /* Too long for the buffer. */
    a.pn += 100;
    b.pn = a.pn + 1;
    a.body = b.body = big;
    a.length = b.length = sizeof(big);
    assert(send(&a) == AIC_RX_OK && send(&b) == AIC_RX_NO_BUFFER);
    assert(!slots_used());
    /* The oldest of too many is given up; the timer clears the rest. */
    for (int i = 0; i < 6; i++) {
        a.seq = (a.seq + 1) & 4095;
        a.pn += 100;
        now++;
        assert(send(&a) == AIC_RX_OK);
    }
    assert(slots_used() == AIC_RX_FRAGMENTS);
    assert(aic_rx_poll(&rx, now) == AIC_RX_FRAGMENT_MS - 3);
    now += AIC_RX_FRAGMENT_MS;
    assert(aic_rx_poll(&rx, now) == AIC_RX_IDLE && !slots_used());
#undef KEY
    /* Open network */
    setup(1, SLOTS);
    a = (spec){.tid = -1, .seq = 1, .more = 1, .type = 0x0800, .mark = 5};
    b = (spec){.tid = -1, .seq = 1, .frag = 1,
               .body = (const uint8_t *)"x", .length = 1};
    assert(send(&a) == AIC_RX_OK && send(&b) == AIC_RX_OK && delivered == 1);
    assert(last.payload_length == 11 && !slots_used());
}

static size_t subframe(uint8_t *p, const uint8_t *da, unsigned mark,
                       size_t extra, int pad)
{
    size_t n = 24 + extra;

    memset(p, 0, n + 3);
    memcpy(p, da, 6);
    memcpy(p + 6, server, 6);
    p[12] = (uint8_t)((10 + extra) >> 8);
    p[13] = (uint8_t)(10 + extra);
    memcpy(p + 14, "\xaa\xaa\x03\0\0\0\x08\0", 8);
    p[22] = (uint8_t)mark;
    return pad ? (n + 3) & ~(size_t)3 : n;
}

static void test_amsdu(void)
{
    static const uint8_t llc[6] = {0xaa, 0xaa, 3, 0, 0, 0};
    uint8_t body[4096];
    spec s = {.tid = 0, .amsdu = 1, .body = body};
    size_t n, first;

    setup(1, SLOTS);
    first = n = subframe(body, me, 1, 1, 1);
    n += subframe(body + n, me, 2, 0, 1);
    n += subframe(body + n, broadcast, 3, 5, 0);
    s.length = n;
    assert(send(&s) == AIC_RX_OK && delivered == 3);
    assert(marks[0] == 1 && marks[1] == 2 && marks[2] == 3);
    assert(last.payload_length == 15 && !memcmp(last.header + 4, broadcast, 6));
    assert(!memcmp(last.header + 16, server, 6));
    /* Padding of the last one, and a few bytes that are no subframe. */
    s.length = n + 11;
    s.seq++;
    assert(send(&s) == AIC_RX_OK && delivered == 6);
    /* Someone else's subframe is skipped, our own echo too. */
    body[first + 5] = 9;
    s.length = n;
    assert(send(&s) == AIC_RX_OK && delivered == 8);
    assert(rx.count[AIC_RX_AMSDU_ADDRESS] == 1);
    memcpy(body + first, broadcast, 6);
    memcpy(body + first + 6, me, 6);
    assert(send(&s) == AIC_RX_OK && delivered == 10);
    assert(rx.count[AIC_RX_ECHO] == 1);
    /* One bad subframe condemns the whole. */
    memcpy(body + first, llc, 6);
    assert(send(&s) == AIC_RX_AMSDU_SPOOF && delivered == 10);
    memcpy(body + first, me, 6);
    body[first + 12] = 9;
    assert(send(&s) == AIC_RX_AMSDU);
    body[first + 12] = 0;
    body[first + 13] = 2;
    assert(send(&s) == AIC_RX_AMSDU);
    s.length = 13;
    assert(send(&s) == AIC_RX_AMSDU);
    s.length = 23;
    assert(send(&s) == AIC_RX_AMSDU && delivered == 10);
    /* An MSDU with a forged A-MSDU bit. */
    s.length = 0;
    s.type = 0x0800;
    assert(send(&s) == AIC_RX_AMSDU);
    s.length = 60;
    assert(send(&s) == AIC_RX_AMSDU_SPOOF);
    aic_rx_set_port(&rx, STA, 0);
    assert(send(&s) == AIC_RX_PORT_CLOSED);
    /* Reordered A-MSDUs come from the copy. */
    setup(1, SLOTS);
    s = (spec){.tid = 0, .amsdu = 1, .reorder = 1, .seq = 2, .body = body};
    s.length = subframe(body, me, 20, 0, 1);
    s.length += subframe(body + s.length, me, 21, 0, 0);
    ba(0);
    assert(send(&s) == AIC_RX_OK && delivered == 1);
    ba(1);
    assert(delivered == 4 && marks[2] == 20 && marks[3] == 21);
}

static void test_management(void)
{
    uint8_t p[256];
    size_t n;

    setup(1, SLOTS);
#define MGMT(first)                                                           \
    do {                                                                      \
        memset(p, 0, sizeof(p));                                              \
        n = AIC_RX_DESCRIPTOR + 40;                                           \
        p[0] = 40;                                                            \
        p[42] = 0x6c;                                                         \
        p[43] = 0x09;                                                         \
        p[48] = 0x42;                                                         \
        p[50] = STA;                                                          \
        F[0] = (first);                                                       \
        memcpy(F + 4, me, 6);                                                 \
        memcpy(F + 10, ap, 6);                                                \
        memcpy(F + 16, ap, 6);                                                \
    } while (0)
    MGMT(0xb0);
    p[49] = p[50] = 0xff;
    assert(raw(p, n) == AIC_RX_OK && managed == 1);
    assert(last_mgmt.body_length == 16 && !last_mgmt.cipher);
    assert(last_mgmt.frequency == 2412 && last_mgmt.station == 0xff);
    MGMT(0xd0);
    F[1] = 0x40;
    assert(raw(p, n) == AIC_RX_UNDECRYPTED);
    p[36] = AIC_CIPHER_CCMP128 << 2;
    F[27] = 0x20;
    F[24] = 1;
    assert(raw(p, n) == AIC_RX_NO_KEY);
    assert(aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now));
    assert(raw(p, n) == AIC_RX_OK && managed == 2);
    assert(last_mgmt.body_length == 8 && last_mgmt.cipher);
    assert(raw(p, n) == AIC_RX_REPLAY);
    p[0] = 31;
    assert(raw(p, n) == AIC_RX_MALFORMED);
    p[0] = 40;
    p[36] = AIC_CIPHER_TKIP << 2;
    assert(raw(p, n) == AIC_RX_CIPHER);
    MGMT(0xd0);
    F[22] = 1;
    assert(raw(p, n) == AIC_RX_FRAGMENT);
    MGMT(0x08);
    assert(raw(p, n) == AIC_RX_MALFORMED);
    MGMT(0xd0);
    p[0] = 23;
    assert(raw(p, n) == AIC_RX_MALFORMED && managed == 2);
#undef MGMT
}

static void test_init(void)
{
    aic_rx_config config = {
        .peers = peers, .peer_count = 2, .slots = slots, .slot_count = SLOTS,
        .buffers = buffers, .slot_size = SLOT_SIZE, .msdu = on_msdu};

    assert(aic_rx_init(&rx, &config));
    assert(!aic_rx_peer_add(&rx, 0xff, 0, 0, me, ap));
    assert(!aic_rx_peer_add(&rx, 1, 0, 0, me, broadcast));
    assert(aic_rx_peer_add(&rx, 1, 0, 0, me, ap));
    assert(aic_rx_peer_add(&rx, 2, 1, 0, me, ap));
    assert(!aic_rx_peer_add(&rx, 3, 1, 0, me, ap));
    assert(aic_rx_peer_add(&rx, 2, 0, 0, me, ap));
    assert(!aic_rx_set_port(&rx, 3, 1) && !aic_rx_flush(&rx, 3, 0));
    config.slot_count = 65536;
    assert(!aic_rx_init(&rx, &config));
    config.slot_count = SLOTS;
    config.msdu = NULL;
    assert(!aic_rx_init(&rx, &config));
}

static void test_fuzz(void)
{
    static const int ciphers[4] = {0, AIC_CIPHER_CCMP128, AIC_CIPHER_TKIP,
                                   AIC_CIPHER_WEP};
    unsigned total = 0, waited = 0;
    uint64_t pn = 1;
    unsigned seq = 0;

    srand(8800);
    setup(1, 12);
    for (int i = 0; i < 400000; i++) {
        uint8_t p[8192], body[300], *copy;
        spec s = {.tid = rand() % 9 - 1, .body = body};
        size_t n, length = (size_t)rand() % 120;

        if (i % 5000 == 0) {
            total += delivered;
            setup(1, 12);
            if (i % 10000 == 0) {
                aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now);
                aic_rx_set_key(&rx, STA, 0, 1, AIC_CIPHER_TKIP, 0, now);
            }
        }
        for (size_t k = 0; k < sizeof(body); k++)
            body[k] = (uint8_t)rand();
        if (rand() % 3 == 0) {
            s.amsdu = 1;
            length = subframe(body, me, 1, (size_t)rand() % 40, 1);
            length += subframe(body + length, me, 2, (size_t)rand() % 40, 0);
        } else {
            s.type = rand() % 8 ? 0x0800 : 0x888e;
        }
        seq += (unsigned)(rand() % 4 ? 1 : rand() % 70 - 30);
        s.seq = seq & 4095;
        s.reorder = rand() % 8 != 0;
        s.retry = rand() % 4 == 0;
        if (rand() % 6 == 0) {
            s.reorder = 0;
            s.more = rand() & 1;
            s.frag = (unsigned)rand() % 3;
        }
        s.cipher = ciphers[i % 10000 < 5000 ? 1 : rand() % 4];
        pn += (uint64_t)(rand() % 8 ? 1 : 0);
        s.pn = pn;
        s.length = length;
        if (rand() % 16 == 0)
            s.a1 = broadcast;
        n = build(p, &s);
        for (int k = rand() % 4 ? 0 : rand() % 6; k > 0; k--)
            p[(size_t)rand() % n] = (uint8_t)rand();
        if (rand() % 16 == 0)
            n = (size_t)rand() % (n + 1);
        copy = malloc(n ? n : 1);
        memcpy(copy, p, n);
        {
            aic_split_mode mode = (aic_split_mode)(rand() % 4);
            aic_split_frame f;
            aic_split split;
            int result;

            aic_split_init(&split, mode, copy, n);
            while ((result = aic_split_next(&split, &f)) > 0) {
                assert(f.length <= n && f.data >= copy &&
                       f.data + f.length <= copy + n);
                if (f.type == AIC_FRAME_DATA)
                    aic_rx_frame(&rx, f.data, f.length, now);
            }
        }
        aic_rx_frame(&rx, copy, n, now);
        free(copy);
        now += (uint32_t)rand() % 8;
        waited += slots_used() != 0;
        if (rand() % 4 == 0)
            assert(aic_rx_poll(&rx, now) > 0);
        if (rand() % 512 == 0)
            aic_rx_bar(&rx, STA, (uint8_t)(rand() % 9), (uint16_t)rand(), now);
        if (rand() % 1024 == 0)
            aic_rx_set_key(&rx, STA, 1, 0, AIC_CIPHER_CCMP128, 0, now);
        if (rand() % 512 == 0)
            aic_rx_ba_add(&rx, STA, (uint8_t)(rand() % 8),
                          (uint16_t)(rand() % 4096), (uint16_t)(rand() % 70),
                          now);
        if (rand() % 512 == 0)
            aic_rx_ba_delete(&rx, STA, (uint8_t)(rand() % 8), now);
        if (rand() % 1024 == 0) {
            aic_rx_peer_remove(&rx, STA);
            assert(!slots_used());
            aic_rx_peer_add(&rx, STA, 0, rand() % 8 == 0, me, ap);
            aic_rx_set_port(&rx, STA, rand() % 4 != 0);
        }
        /* Every buffer in use belongs to a window or a fragment. */
        if (i % 64 == 0) {
            unsigned owned = 0;

            for (int k = 0; k < 2; k++) {
                for (int t = 0; t < AIC_RX_TIDS; t++) {
                    unsigned stored = 0;

                    for (int w = 0; w < AIC_RX_WINDOW; w++)
                        stored += peers[k].tid[t].slot[w] != 0;
                    assert(stored == peers[k].tid[t].stored);
                    owned += stored;
                }
                for (int f = 0; f < AIC_RX_FRAGMENTS; f++)
                    owned += peers[k].fragment[f].slot != 0;
            }
            assert(owned == slots_used());
        }
    }
    total += delivered;
    assert(total > 50000 && waited > 10000);
}

#ifdef AIC_VENDOR_HEADERS
#include "lmac_types.h"
#include "rwnx_rx.h"
static void test_vendor(void)
{
    uint8_t data[AIC_RX_DESCRIPTOR + 100] = {0};
    struct hw_rxhdr h;
    aic_rx_info info;

    /* Word aligned by the firmware: 60 bytes on the bus. */
    assert(sizeof(h) == 56 && ((sizeof(h) + 2 + 3) & ~3u) == AIC_RX_DESCRIPTOR);
    /* Bit fields have no offset: set each one alone and look for it. */
#define FIELD(vendor, value, ours)                                            \
    do {                                                                      \
        aic_rx_info zero;                                                     \
        memset(&h, 0, sizeof(h));                                             \
        memset(data, 0, sizeof(data));                                        \
        assert(aic_rx_get_info(data, sizeof(data), &zero));                   \
        h.vendor = (value);                                                   \
        memcpy(data, &h, sizeof(h));                                          \
        assert(aic_rx_get_info(data, sizeof(data), &info));                   \
        assert(info.ours == (value) && zero.ours == 0);                       \
        info.ours = 0;                                                        \
        info.status = 0;                                                      \
        assert(!memcmp(&info, &zero, sizeof(info)));                          \
    } while (0)
    FIELD(hwvect.len, 77, length);
    FIELD(hwvect.rx_vect1.rssi1, -61, rssi);
    FIELD(hwvect.decr_status, 6, cipher);
    FIELD(hwvect.rx_fifo_oflow, 1, error);
    FIELD(hwvect.undef_err, 1, error);
    FIELD(hwvect.phy_err, 1, error);
    FIELD(hwvect.fcs_err, 1, error);
    FIELD(phy_info.phy_band, 1, band);
    FIELD(phy_info.phy_prim20_freq, 5180, frequency);
    FIELD(flags_is_amsdu, 1, amsdu);
    FIELD(flags_is_80211_mpdu, 1, management);
    FIELD(flags_is_4addr, 1, four_address);
    FIELD(flags_need_reord, 1, reorder);
    FIELD(flags_upload, 1, upload);
    FIELD(is_monitor_vif, 1, monitor);
    FIELD(flags_vif_idx, 3, vif);
    FIELD(flags_sta_idx, 31, station);
    FIELD(flags_dst_idx, 30, destination);
#undef FIELD
    assert(RWNX_RX_HD_DECR_CCMP128 == AIC_CIPHER_CCMP128 &&
           RWNX_RX_HD_DECR_GCMP256 == AIC_CIPHER_GCMP256 &&
           RWNX_RX_HD_DECR_WAPI == AIC_CIPHER_WAPI);
    printf("aic_rx: %s descriptor matches\n", AIC_VENDOR_NAME);
}
#endif

int main(void)
{
#ifdef AIC_VENDOR_HEADERS
    test_vendor();
    return 0;
#endif
    buffers = malloc((size_t)SLOTS * SLOT_SIZE);
    assert(buffers);
    test_split();
    test_init();
    test_plain();
    test_access_point();
    test_port();
    test_order();
    test_agreement();
    test_no_buffer();
    test_keys();
    test_replay_order();
    test_rekey();
    test_fragments();
    test_amsdu();
    test_management();
    test_fuzz();
    free(buffers);
    puts("aic_rx: ok");
    return 0;
}

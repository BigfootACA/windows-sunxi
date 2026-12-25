/* SPDX-License-Identifier: GPL-2.0-only */
#include "../core/aic_ack.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HEADER = 34, SEGMENT = 1448 };

static aic_ack ack;
static uint32_t now, random_state = 1;

static uint32_t rnd(uint32_t n)
{
    random_state = random_state * 1103515245 + 12345;
    return (random_state >> 16) % n;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}

typedef struct {
    int v6, inbound;
    unsigned port, window, data;
    uint32_t sequence, number;
    uint8_t flags;
    const char *options;
    unsigned option_length;
    uint8_t reserved; /* the low bits next to the header length */
} spec;

/* The IP packet; returns its length without the data. */
static uint32_t packet(uint8_t *p, const spec *s)
{
    const uint32_t ip = s->v6 ? 40 : 20;
    const uint32_t tcp = 20 + s->option_length;
    const uint32_t address = s->v6 ? 8 : 12, size = s->v6 ? 16 : 4;
    uint8_t *t = p + ip;

    memset(p, 0, ip + tcp);
    if (s->v6) {
        p[0] = 0x60;
        put16(p + 4, tcp + s->data);
        p[6] = 6;
    } else {
        p[0] = 0x45;
        put16(p + 2, ip + tcp + s->data);
        p[6] = 0x40; /* do not fragment */
        p[9] = 6;
    }
    p[address + (s->inbound ? size : 0)] = 10; /* our address */
    p[address + (s->inbound ? 0 : size)] = 20;
    put16(t + (s->inbound ? 2 : 0), s->port);
    put16(t + (s->inbound ? 0 : 2), 5201);
    put32(t + 4, s->sequence);
    put32(t + 8, s->number);
    t[12] = (uint8_t)(tcp / 4 << 4 | s->reserved);
    t[13] = s->flags;
    put16(t + 14, s->window);
    if (s->option_length)
        memcpy(t + 20, s->options, s->option_length);
    return ip + tcp;
}

/* In a buffer of exactly its size. */
static int offer(const spec *s)
{
    uint8_t p[256] = {0}, *copy;
    const uint32_t length = HEADER + packet(p + HEADER, s) + s->data;
    int taken;

    copy = malloc(length);
    assert(copy && length <= sizeof(p));
    memcpy(copy, p, length);
    taken = aic_ack_offer(&ack, copy, length, HEADER, s->v6 ? 0x86dd : 0x0800,
                          3, now);
    free(copy);
    return taken;
}

static void receive(spec s, uint32_t sequence, unsigned data, uint8_t flags)
{
    uint8_t p[128];
    uint32_t length;

    s.inbound = 1;
    s.sequence = sequence;
    s.data = data;
    s.flags = flags;
    length = packet(p, &s);
    aic_ack_received(&ack, p, length, s.v6 ? 0x86dd : 0x0800);
}

/* The number of the frame that is due; 0: none. */
static uint32_t take(void)
{
    uint8_t out[AIC_ACK_FRAME], priority = 0;
    const uint32_t length = aic_ack_take(&ack, now, out, &priority);
    const uint8_t *t;

    if (!length)
        return 0;
    assert(priority == 3 && length > HEADER + 40);
    t = out + HEADER + (out[HEADER] >> 4 == 6 ? 40 : 20);
    return (uint32_t)t[8] << 24 | (uint32_t)t[9] << 16 | (uint32_t)t[10] << 8 |
           t[11];
}

static spec plain(int v6, uint32_t number)
{
    static const char timestamp[] = "\1\1\10\12\0\0\0\1\0\0\0\2";
    const spec s = {.v6 = v6, .port = 4000, .window = 500, .number = number,
                    .flags = 0x10, .options = timestamp, .option_length = 12};
    return s;
}

static void test_merge(int v6)
{
    spec s = plain(v6, 0xfffff000u);

    aic_ack_init(&ack, 4, 1000);
    now = 0xffffff00u;
    assert(!offer(&s)); /* the first one of a flow */
    for (unsigned i = 0; i < 3; i++) {
        s.number += 2 * SEGMENT; /* wraps */
        assert(offer(&s) && !take());
        now += 100;
    }
    assert(aic_ack_wait(&ack, now) == 700);
    s.number += 2 * SEGMENT;
    assert(!offer(&s) && !take()); /* the fourth takes the others along */
    assert(ack.seen == 5 && ack.dropped == 3 && !ack.taken);
    assert(aic_ack_wait(&ack, now) == AIC_ACK_IDLE);
    /* The last ones of a burst leave in time, once and only the newest. */
    s.number += 100;
    assert(offer(&s));
    now += 999;
    s.number += 100;
    assert(offer(&s) && !take() && aic_ack_wait(&ack, now) == 1);
    now++;
    assert(!aic_ack_wait(&ack, now));
    assert(take() == s.number && !take() && ack.taken == 1);
}

/* What must neither wait nor get lost. */
static void test_exact(int v6)
{
    static const char sack[] = "\1\1\5\12\0\0\0\1\0\0\0\2";
    const uint8_t flags[] = {0x11, 0x14, 0x12, 0x18, 0x50, 0x90, 0x30};
    spec s = plain(v6, 1000), t;

    aic_ack_init(&ack, 10, 5000);
    assert(!offer(&s));
    s.number = 2000;
    assert(offer(&s));
    /* Three duplicates: all of them, and the held one before the next. */
    for (unsigned i = 0; i < 3; i++) {
        assert(!offer(&s));
        assert(take() == (i ? 0u : 2000u));
    }
    /* The same with selective acknowledgements. */
    s.number = 3000;
    assert(offer(&s));
    t = s;
    t.options = sack;
    assert(!offer(&t) && take() == 3000 && !offer(&t) && !take());
    /* One of them that advances covers what is held. */
    s.number = 4000;
    assert(offer(&s));
    t.number = 5000;
    assert(!offer(&t) && !take());
    /* A window update has no new number. */
    s.number = 6000;
    assert(offer(&s));
    s.window = 900;
    assert(!offer(&s) && take() == 6000);
    /* The window closes, and opens again. */
    s.number = 7000;
    s.window = 0;
    assert(!offer(&s));
    s.number = 7001;
    s.window = 500;
    assert(!offer(&s));
    /* An old one passes and does not take the held one's place. */
    s.number = 8000;
    assert(offer(&s));
    s.number = 7500;
    assert(!offer(&s) && !take());
    now += 5000;
    assert(take() == 8000);
    /* FIN, RST, SYN, PSH, ECE, CWR, URG */
    for (unsigned i = 0; i < sizeof(flags); i++) {
        s.number = 9000 + i;
        s.flags = flags[i];
        assert(!offer(&s) && !take());
    }
    /* Accurate ECN counts in this bit. */
    s = plain(v6, 9100);
    s.reserved = 1;
    assert(!offer(&s) && !take());
    /* A timestamp that does not fit, at the very end of the frame. */
    s = plain(v6, 9200);
    s.option_length = 4;
    s.options = "\1\1\10\12";
    assert(!offer(&s) && !take());
    /* Data carries an acknowledgement, too. */
    s = plain(v6, 9500);
    assert(offer(&s));
    s.number = 9600;
    s.data = 10;
    assert(!offer(&s) && !take());
    /* Another connection is not affected. */
    s = plain(v6, 9700);
    assert(offer(&s));
    t = plain(v6, 9800);
    t.port++;
    assert(!offer(&t));
    now += 5000;
    assert(take() == 9700 && !take());
}

static void test_push(void)
{
    spec s = plain(0, 1000);

    aic_ack_init(&ack, 10, 5000);
    assert(!offer(&s));
    receive(s, 1000, 2000, 0x18);
    s.number = 2448;
    assert(offer(&s)); /* the message has not arrived in full yet */
    s.number = 3000;
    assert(!offer(&s) && !take());
    s.number = 4000;
    assert(offer(&s)); /* only once */
    receive(s, 2000, 500, 0x18); /* acknowledged already */
    s.number = 5000;
    assert(offer(&s));
}

static void test_off_and_full(void)
{
    spec s = plain(0, 1000);

    aic_ack_init(&ack, 0, 5000);
    for (unsigned i = 0; i < 20; i++, s.number += 1000)
        assert(!offer(&s) && !take());
    assert(aic_ack_wait(&ack, now) == AIC_ACK_IDLE && !ack.seen);
    /* More connections than places: the others are sent as they come. */
    aic_ack_init(&ack, 10, 5000);
    for (unsigned round = 0; round < 3; round++)
        for (unsigned i = 0; i < AIC_ACK_FLOWS + 4; i++) {
            s = plain(0, 1000 * (round + 1));
            s.port += i;
            assert(offer(&s) == (round && i < AIC_ACK_FLOWS));
            if (!round && i == AIC_ACK_FLOWS - 1)
                break;
        }
    aic_ack_reset(&ack);
    now += 5000;
    assert(!take() && aic_ack_wait(&ack, now) == AIC_ACK_IDLE);
}

/*
 * A receiver that acknowledges every second segment, with losses. The sender
 * must see every duplicate, no step back beyond what the receiver sent, and in
 * the end the last number. every: 0 is the way without this code.
 */
static uint32_t download(uint32_t every, uint32_t *duplicates, uint32_t *frames)
{
    spec s = plain(0, 1);
    uint32_t next = 1, hole = 0, seen = 0, sent = 0, late = 0;

    random_state = 42;
    *duplicates = 0;
    aic_ack_init(&ack, every, 2000);
    for (unsigned i = 0; i < 20000; i++) {
        uint32_t got[4], n = 0;

        now += 200;
        if (!hole && rnd(300) == 0)
            hole = 8;
        if (hole) {
            /* Duplicates until the lost segment has been sent again. */
            if (!--hole)
                next += 9 * SEGMENT;
        } else {
            next += SEGMENT;
            if (i & 1)
                goto due;
        }
        s.number = next;
        sent++;
        if (!offer(&s))
            got[n++] = next;
    due:
        while ((got[n] = take()) != 0)
            n++;
        for (uint32_t k = 0; k < n; k++) {
            if (got[k] == seen)
                ++*duplicates;
            else
                assert(got[k] > seen);
            seen = got[k];
        }
        *frames += n;
        /* Never behind by more than the time allows. */
        if (next - seen > late)
            late = next - seen;
    }
    now += 2000;
    {
        const uint32_t last = take();

        if (last) {
            seen = last;
            ++*frames;
        }
    }
    assert(seen == next || seen == s.number);
    assert(ack.seen - ack.dropped == (every ? *frames : 0));
    assert(late <= 21 * SEGMENT);
    return sent;
}

static void test_download(void)
{
    uint32_t plain_duplicates, duplicates, before = 0;

    download(0, &plain_duplicates, &before);
    assert(plain_duplicates);
    for (uint32_t every = 2; every <= 10; every += 4) {
        uint32_t frames = 0;

        download(every, &duplicates, &frames);
        assert(duplicates == plain_duplicates && frames < before);
        printf("  every %u: %u frames instead of %u, %u duplicates kept\n",
               (unsigned)every, (unsigned)frames, (unsigned)before,
               (unsigned)duplicates);
    }
}

static void test_fuzz(void)
{
    aic_ack_init(&ack, 5, 700);
    for (unsigned i = 0; i < 400000; i++) {
        spec s = plain((int)rnd(2), rnd(100000));
        uint8_t p[256] = {0}, *copy;
        uint32_t length = HEADER + packet(p + HEADER, &s), offset = HEADER;

        for (unsigned k = rnd(4); k; k--)
            p[HEADER + rnd(length - HEADER)] = (uint8_t)rnd(256);
        if (!rnd(4))
            length = rnd(length + 1);
        if (!rnd(50))
            offset = rnd(200);
        copy = malloc(length ? length : 1);
        assert(copy);
        memcpy(copy, p, length);
        if (rnd(3))
            aic_ack_offer(&ack, copy, length, offset,
                          s.v6 ? 0x86dd : 0x0800, 3, now);
        else
            aic_ack_received(&ack, copy, length, s.v6 ? 0x86dd : 0x0800);
        free(copy);
        now += rnd(300);
        if (!rnd(3)) {
            uint8_t out[AIC_ACK_FRAME], priority;

            while (aic_ack_take(&ack, now, out, &priority))
                ;
            assert(aic_ack_wait(&ack, now));
        }
    }
}

int main(void)
{
    for (int v6 = 0; v6 < 2; v6++) {
        test_merge(v6);
        test_exact(v6);
    }
    test_push();
    test_off_and_full();
    test_download();
    test_fuzz();
    puts("aic_ack: ok");
    return 0;
}

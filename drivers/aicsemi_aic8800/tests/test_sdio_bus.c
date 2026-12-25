/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * bus/aic_sdio.c against a card that is modelled after the vendor driver:
 * two register layouts, a FIFO with block and byte mode, free buffers, the
 * wake-up handshakes, and a boot ROM that answers memory requests. Nothing
 * here waits: the delays only add up.
 */
#include "../bus/aic_sdio.h"
#include "../core/aic_rx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(c)                                                             \
    do {                                                                     \
        checks++;                                                            \
        if (!(c)) {                                                          \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);          \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static uint32_t seed = 1;
static uint32_t rnd(uint32_t n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}

/* ---- The card ---------------------------------------------------------- */

enum { FUNCTIONS = 3, WAITING = 64, FRAMES = 256 };
enum { STATUS_OPEN = 55, STATUS_BAD = 99 }; /* the frame has to be refused */
enum { BLOCKS, BLOCKS_F2, BYTES };
typedef struct {
    uint8_t *bytes;
    uint32_t length;
    uint8_t status; /* what the status register shows for it */
} transfer;

typedef struct {
    uint8_t chip, v3;
    uint8_t enabled[FUNCTIONS];
    uint8_t reg[FUNCTIONS][256];
    transfer fifo[FUNCTIONS][WAITING + 1];
    uint32_t count[FUNCTIONS];
    uint32_t credits;
    uint32_t frames, messages, transfers, reads, writes;
    uint32_t last_credits; /* what the driver read last */
    uint32_t transfer_frames;
    uint8_t last_message[AIC_SDIO_MESSAGE_MAX];
    uint32_t last_length, last_function, last_transfer;

    /* Faults */
    int refuse_cccr, dead;
    int deaf;        /* no wake-up confirmation */
    int busy;        /* status bit 7 stays set */
    int other;       /* status bit 7 for so many reads */
    int errors;      /* one request in so many fails */
    int fail_fifo;
    int rom;         /* answers memory requests */

    uint64_t microseconds;
    uint32_t woken, slept, soft_cleared, waits;

    /* The driver's queues: 0 data, 1 messages */
    uint8_t queue[2][FRAMES][AIC_TX_FRAME_MAX + 8];
    uint32_t queue_length[2][FRAMES];
    uint32_t put[2], took[2], done[2];
    int status[2][FRAMES];

    uint8_t *got;
    uint32_t got_length, got_transfers;
} card;

static aic_sdio sdio;
static uint8_t *receive_buffer, *send_buffer;

/* Registers by the vendor's list, independent of the table under test. */
static uint8_t r_status(const card *c) { return c->v3 ? 0x04 : 0x12; }
static uint8_t r_length(const card *c) { return c->v3 ? 0x05 : 0x02; }
static uint8_t r_credits(const card *c) { return c->v3 ? 0x03 : 0x0a; }
static uint8_t r_wakeup(const card *c) { return c->v3 ? 0x02 : 0x09; }
static uint8_t r_awake(const card *c) { return c->v3 ? 0x01 : 0x05; }
static uint8_t r_bytes(const card *c) { return c->v3 ? 0x07 : 0x11; }
static uint8_t r_interrupt(const card *c) { return c->v3 ? 0x00 : 0x04; }

static void offer(card *c, uint8_t function, const void *bytes,
                  uint32_t length, int how)
{
    transfer *t = &c->fifo[function][c->count[function]++];
    const uint32_t blocks = (length + 511) / 512;

    CHECK(c->count[function] <= WAITING);
    t->length = how == BYTES ? (length + 3) / 4 * 4 : blocks * 512;
    t->bytes = calloc(1, t->length);
    memcpy(t->bytes, bytes, length);
    if (how == BYTES)
        t->status = c->v3 ? (rnd(2) ? 0x78 : 0x7f) : (uint8_t)(64 + rnd(64));
    else if (how == BLOCKS_F2 && c->v3 && blocks < 7)
        t->status = (uint8_t)((rnd(2) ? 0x78 : 0x70) | blocks);
    else
        t->status = (uint8_t)blocks;
}

static int fault(const card *c)
{
    return c->dead || (c->errors && !rnd((uint32_t)c->errors));
}

static int card_read(void *context, uint8_t function, uint32_t address,
                     uint8_t *value)
{
    card *c = context;

    CHECK(function < FUNCTIONS && address < 256);
    CHECK(!function || c->enabled[function]);
    c->reads++;
    if (fault(c)) {
        *value = 0xff;
        return -5;
    }
    *value = c->reg[function][address];
    if (!function)
        return 0;
    if (address == r_status(c)) {
        *value = c->count[function] ? c->fifo[function][0].status : 0;
        if (c->busy)
            *value |= 0x80;
        if (c->other) {
            c->other--;
            *value |= 0x80;
        }
    } else if (address == r_length(c)) {
        *value = c->count[function]
                     ? (uint8_t)(c->fifo[function][0].length / 4) : 0;
    } else if (address == r_credits(c) && function == 1) {
        c->last_credits = c->credits;
        *value = (uint8_t)(c->v3 ? c->credits : c->credits | 0x80);
    } else if (address == r_wakeup(c) && c->deaf) {
        *value = 0xff;
    }
    return 0;
}

static int card_write(void *context, uint8_t function, uint32_t address,
                      uint8_t value)
{
    card *c = context;

    CHECK(function < FUNCTIONS && address < 256);
    CHECK(!function || c->enabled[function]);
    c->writes++;
    if (fault(c) || (!function && address == 4 && c->refuse_cccr))
        return -5;
    if (function && address == r_wakeup(c)) {
        if (value == 2) {
            CHECK(function == (c->v3 ? 1 : 2));
            c->slept++;
        } else {
            CHECK(function == 1 && value == (c->v3 ? 0x11 : 1));
            c->woken++;
            c->reg[1][r_awake(c)] |= c->deaf ? 0 : 0x10;
        }
        c->reg[function][address] = 0; /* taken */
        return 0;
    }
    if (function && address == r_awake(c)) {
        CHECK(c->v3 && !(value & 1));
        c->soft_cleared++;
    }
    c->reg[function][address] = value;
    return 0;
}

static int fifo_read(void *context, uint8_t function, uint32_t address,
                     uint8_t *data, uint32_t length)
{
    card *c = context;
    transfer *t;

    CHECK(function && function < FUNCTIONS && c->enabled[function]);
    CHECK(address == (c->v3 ? 0x0f : 0x08));
    CHECK(data == receive_buffer && length <= AIC_SDIO_RECEIVE_SIZE);
    CHECK(length % 512 == 0 || (length < 512 && length % 4 == 0));
    if (fault(c) || c->fail_fifo)
        return -5;
    CHECK(c->count[function]);
    t = &c->fifo[function][0];
    CHECK(length == t->length);
    memcpy(data, t->bytes, length);
    free(t->bytes);
    memmove(t, t + 1, --c->count[function] * sizeof(*t));
    return 0;
}

/* Bit by bit, unlike the code under test. */
static uint8_t crc107(const uint8_t *p)
{
    uint8_t crc = 0;

    for (int i = 0; i < 24; i++) {
        const int top = (crc >> 7) ^ ((p[i / 8] >> (7 - i % 8)) & 1);

        crc = (uint8_t)(crc << 1);
        if (top)
            crc ^= 7;
    }
    return crc;
}

static void rom_answer(card *c, const uint8_t *m)
{
    uint8_t reply[24] = {0};
    const uint32_t confirm = (m[8] | (uint32_t)m[9] << 8) + 1;

    reply[0] = 12 + 8;
    reply[2] = 0x11;
    reply[4] = (uint8_t)confirm;
    reply[5] = (uint8_t)(confirm >> 8);
    reply[10] = 8;
    memcpy(reply + 16, m + 16, 4);
    memset(reply + 20, 0x5a, 4);
    offer(c, c->chip == AIC_CHIP_DCDW ? 2 : 1, reply, sizeof(reply),
          rnd(2) ? BYTES : BLOCKS);
}

static int needs_room(const card *c)
{
    return c->chip != AIC_CHIP_DCDW && c->chip != AIC_CHIP_D80N;
}

/* Takes a transfer apart the way the firmware has to. */
static int fifo_write(void *context, uint8_t function, uint32_t address,
                      const uint8_t *data, uint32_t length)
{
    card *c = context;
    uint32_t at = 0, frames = 0, used;
    int message = 0;

    CHECK(function && function < FUNCTIONS && c->enabled[function]);
    CHECK(address == (c->v3 ? 0x10 : 0x07));
    CHECK(data == send_buffer && length <= AIC_SDIO_SEND_SIZE);
    CHECK(length && length % 512 == 0);
    if (fault(c) || c->fail_fifo)
        return -5;
    while (at < length) {
        const uint8_t *h = data + at;
        const uint32_t size = h[0] | (uint32_t)(h[1] & 0x0f) << 8;

        if (!size) { /* the end mark, and nothing but zeros behind it */
            for (uint32_t i = at; i < length; i++)
                CHECK(!data[i]);
            break;
        }
        CHECK(h[3] == (c->v3 ? crc107(h) : 0));
        CHECK(at + 4 + size <= length);
        if (h[2] == 0x11) {
            message = 1;
            CHECK(!frames && size <= AIC_SDIO_MESSAGE_MAX - 4);
            memcpy(c->last_message, h, 4 + size);
            c->last_length = 4 + size;
            c->messages++;
        } else {
            uint32_t i = c->frames % FRAMES;

            CHECK(h[2] == 1 && !message);
            /* As it was queued, in the order of the queue. */
            while (c->status[0][i] == STATUS_BAD)
                i = ++c->frames % FRAMES;
            CHECK(!memcmp(h, c->queue[0][i], c->queue_length[0][i]));
            c->frames++;
        }
        frames++;
        at += (4 + size + 3) & ~3u;
    }
    CHECK(frames);
    c->last_function = function;
    c->last_transfer = length;
    c->transfer_frames = frames;
    c->transfers++;
    used = frames;
    if (message) {
        used = (uint32_t)needs_room(c);
        CHECK(!used || length <= c->credits * 1536);
    } else {
        CHECK(function == 1 && frames + 2 <= c->last_credits);
        CHECK(frames <= AIC_SDIO_BATCH);
    }
    c->credits = c->credits > used ? c->credits - used : 0;
    if (message && c->rom)
        rom_answer(c, c->last_message);
    return 0;
}

static int enable(void *context, uint8_t function)
{
    card *c = context;

    CHECK(function && function < FUNCTIONS);
    if (fault(c))
        return -5;
    c->enabled[function] = 1;
    return 0;
}

static void delay(void *context, uint32_t microseconds)
{
    card *c = context;

    CHECK(microseconds && microseconds <= 10000);
    c->microseconds += microseconds;
}

static uint32_t queued(void *context, int message)
{
    const card *c = context;

    return c->put[message] - c->took[message];
}

static const uint8_t *take(void *context, int message, uint32_t *length)
{
    card *c = context;
    const uint32_t i = c->took[message] % FRAMES;

    if (c->took[message] == c->put[message])
        return NULL;
    c->took[message]++;
    *length = c->queue_length[message][i];
    return c->queue[message][i];
}

static void sent(void *context, int message, int status)
{
    card *c = context;
    const uint32_t i = c->done[message]++ % FRAMES;

    CHECK(c->done[message] <= c->took[message]);
    if (c->status[message][i] == STATUS_BAD)
        CHECK(status);
    c->status[message][i] = status;
    memset(c->queue[message][i], 0xee, sizeof(c->queue[message][i]));
}

static void received(void *context, const uint8_t *data, uint32_t length)
{
    card *c = context;

    CHECK(data == receive_buffer);
    free(c->got);
    c->got = malloc(length);
    memcpy(c->got, data, length);
    c->got_length = length;
    c->got_transfers++;
}

static const aic_sdio_ops ops = {card_read, card_write, fifo_read, fifo_write,
                                 enable, delay, queued, take, sent, received};

static const uint8_t all[] = {AIC_CHIP_8800, AIC_CHIP_DCDW, AIC_CHIP_D80,
                              AIC_CHIP_D80N, AIC_CHIP_D80X2};
enum { ALL = sizeof(all) };

static card *card_new(uint8_t chip)
{
    card *c = calloc(1, sizeof(*c));

    c->chip = chip;
    c->v3 = chip == AIC_CHIP_D80 || chip == AIC_CHIP_D80N ||
            chip == AIC_CHIP_D80X2;
    c->credits = 40;
    memset(send_buffer, 0xcc, AIC_SDIO_SEND_SIZE);
    CHECK(!aic_sdio_init(&sdio, &ops, c, chip, receive_buffer, send_buffer));
    return c;
}

static card *card_running(uint8_t chip)
{
    card *c = card_new(chip);

    CHECK(!aic_sdio_start(&sdio) && !aic_sdio_firmware_started(&sdio));
    CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
    return c;
}

static void card_free(card *c)
{
    for (int f = 0; f < FUNCTIONS; f++) {
        for (uint32_t i = 0; i < c->count[f]; i++)
            free(c->fifo[f][i].bytes);
    }
    free(c->got);
    free(c);
}

static void queue_data(card *c, uint32_t payload)
{
    const uint32_t i = c->put[0]++ % FRAMES, size = (payload + 3) & ~3u;
    const uint32_t field = c->v3 ? payload : size;
    uint8_t *f = c->queue[0][i];

    CHECK(c->put[0] - c->done[0] <= FRAMES);
    memset(f, 0, 4 + size);
    for (uint32_t k = 0; k < payload; k++)
        f[4 + k] = (uint8_t)rnd(256);
    f[0] = (uint8_t)field;
    f[1] = (uint8_t)(field >> 8);
    f[2] = 1;
    f[3] = c->v3 ? crc107(f) : 0;
    c->queue_length[0][i] = 4 + size;
    c->status[0][i] = STATUS_OPEN;
}

static void queue_message(card *c, uint32_t body)
{
    const uint32_t i = c->put[1]++ % FRAMES;
    uint8_t *f = c->queue[1][i];

    memset(f, 0, 4 + body);
    for (uint32_t k = 0; k < body; k++)
        f[4 + k] = (uint8_t)(k + 1);
    f[0] = (uint8_t)body;
    f[1] = (uint8_t)(body >> 8);
    f[2] = 0x11;
    c->queue_length[1][i] = 4 + body;
    c->status[1][i] = STATUS_OPEN;
}

/* The frame that was queued last cannot be sent with this length. */
static void spoil(card *c, int message, uint32_t length)
{
    const uint32_t i = (c->put[message] - 1) % FRAMES;

    c->queue_length[message][i] = length;
    c->status[message][i] = STATUS_BAD;
}

static int last_status(const card *c, int message)
{
    return c->status[message][(c->done[message] - 1) % FRAMES];
}

/* ---- Tests ------------------------------------------------------------- */

static void test_chips(void)
{
    const aic_device_id *id;

    CHECK(!aic_sdio_chip_get(AIC_CHIP_DLN));
    CHECK(!aic_sdio_chip_get(AIC_CHIP_COUNT) && !aic_sdio_chip_get(255));
    CHECK(aic_sdio_init(&sdio, &ops, NULL, AIC_CHIP_DLN, receive_buffer,
                        send_buffer));
    CHECK(aic_sdio_init(&sdio, NULL, NULL, AIC_CHIP_D80, receive_buffer,
                        send_buffer));
    CHECK(aic_sdio_init(&sdio, &ops, NULL, AIC_CHIP_D80, NULL, send_buffer));
    /* Every SDIO device of the chip table has registers. */
    for (size_t i = 0; (id = aic_sdio_device_get(i)) != NULL; i++)
        CHECK(aic_sdio_chip_get(id->chip));
}

static void test_start(void)
{
    for (int i = 0; i < ALL; i++) {
        const int two = all[i] == AIC_CHIP_DCDW;
        card *c = card_new(all[i]);

        CHECK(aic_sdio_run(&sdio, 1) == -1); /* not started */
        CHECK(!aic_sdio_start(&sdio));
        CHECK(c->enabled[1] && c->enabled[2] == two);
        CHECK(c->reg[1][r_bytes(c)] == 1 && c->reg[1][r_interrupt(c)] == 7);
        CHECK(c->reg[0][0xf2] == (c->v3 ? 0x7f : 0));
        CHECK(c->reg[0][4] == (c->v3 ? 7 : 0));
        CHECK(c->reg[1][0x0b] == !c->v3);
        if (two)
            CHECK(c->reg[2][0x11] == 1 && c->reg[2][0x04] == 7 &&
                  c->reg[2][0x0b] == 1);
        CHECK(c->woken == c->v3 && !sdio.interrupt_partial);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);

        CHECK(!aic_sdio_firmware_started(&sdio));
        CHECK(c->enabled[2] == !c->v3);
        aic_sdio_stop(&sdio);
        CHECK(!c->reg[1][r_interrupt(c)]);
        CHECK(aic_sdio_run(&sdio, 1) == -1);
        aic_sdio_stop(&sdio);
        card_free(c);

        /* A card that is not there. */
        c = card_new(all[i]);
        c->dead = 1;
        CHECK(aic_sdio_start(&sdio));
        CHECK(aic_sdio_run(&sdio, 1) == -1);
        aic_sdio_stop(&sdio);
        card_free(c);
    }
}

/* The host does not let the driver enable the interrupts: it polls. */
static void test_refused(void)
{
    static const uint8_t bytes[100] = {1, 0};
    card *c = card_new(AIC_CHIP_D80);

    c->refuse_cccr = 1;
    CHECK(!aic_sdio_start(&sdio) && sdio.interrupt_partial);
    CHECK(!aic_sdio_firmware_started(&sdio) && sdio.interrupt_partial);
    CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_POLL_US);
    offer(c, 1, bytes, sizeof(bytes), BLOCKS);
    CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_POLL_US);
    CHECK(c->got_transfers == 1 && !sdio.counters.empty);
    card_free(c);
}

static void test_receive(void)
{
    static uint8_t bytes[AIC_SDIO_RECEIVE_SIZE];
    int32_t wait;
    uint32_t reads, runs;
    card *c;

    for (size_t k = 0; k < sizeof(bytes); k++)
        bytes[k] = (uint8_t)rnd(256);
    for (int i = 0; i < ALL; i++) {
        c = card_running(all[i]);
        /* In the first generation 64 and more means bytes. */
        const uint32_t most = c->v3 ? 0x70 : 63;

        for (uint32_t blocks = 1; blocks <= most; blocks++) {
            offer(c, 1, bytes, blocks * 512, blocks & 1 ? BLOCKS_F2 : BLOCKS);
            CHECK(aic_sdio_run(&sdio, 1) == AIC_SDIO_IDLE);
            CHECK(c->got_length == blocks * 512 &&
                  !memcmp(c->got, bytes, c->got_length));
        }
        for (uint32_t words = 1; words <= 128; words++) {
            offer(c, 1, bytes, words * 4, BYTES);
            CHECK(aic_sdio_run(&sdio, 1) == AIC_SDIO_IDLE);
            CHECK(c->got_length == words * 4 &&
                  !memcmp(c->got, bytes, c->got_length));
        }
        CHECK(c->got_transfers == most + 128);
        CHECK(sdio.counters.received == most + 128);
        CHECK(sdio.counters.received_bytes ==
              most * (most + 1) / 2 * 512 + 128 * 129 / 2 * 4);
        CHECK(!sdio.counters.empty && !sdio.counters.errors);

        CHECK(aic_sdio_run(&sdio, 1) == AIC_SDIO_IDLE);
        CHECK(sdio.counters.empty == 1);
        /* Without an interrupt the registers stay alone. */
        reads = c->reads;
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE && c->reads == reads);

        /* Many at once: all of them, with a pause in between. */
        for (int n = 0; n < 50; n++)
            offer(c, 1, bytes, 600, BLOCKS);
        c->got_transfers = 0;
        CHECK(!aic_sdio_run(&sdio, 1) && c->got_transfers == 32);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(c->got_transfers == 50);

        /* The bit for other interrupts goes away, or is cleared. */
        c->other = 2;
        c->reg[1][0x01] |= 1; /* the cause of it, second generation */
        offer(c, 1, bytes, 9 * 512, BLOCKS);
        c->got_length = 0;
        CHECK(aic_sdio_run(&sdio, 1) == AIC_SDIO_IDLE);
        CHECK(c->got_length == 9 * 512 && sdio.counters.other == 2);
        CHECK(c->soft_cleared == (c->v3 ? 2u : 0u));

        /* A length that cannot be. The card is given up in the end. */
        offer(c, 1, bytes, 4, BYTES);
        c->fifo[1][0].length = 129 * 4;
        wait = aic_sdio_run(&sdio, 1);
        for (runs = 1; wait >= 0 && runs < 200; runs++) {
            CHECK(wait);
            wait = aic_sdio_run(&sdio, 0);
        }
        CHECK(wait == -1 && runs == 100 && sdio.counters.bad_length == 100);
        aic_sdio_stop(&sdio);
        card_free(c);
    }
    /* A busy status that never ends. */
    c = card_running(AIC_CHIP_8800);
    c->busy = 1;
    wait = aic_sdio_run(&sdio, 1);
    for (runs = 1; wait >= 0 && runs < 200; runs++) {
        CHECK(wait);
        wait = aic_sdio_run(&sdio, 0);
    }
    CHECK(wait == -1 && runs == 100);
    card_free(c);
    /* A busy status that ends in time. */
    c = card_running(AIC_CHIP_8800);
    c->busy = 1;
    for (int n = 0; n < 90; n++)
        CHECK(aic_sdio_run(&sdio, 1) > 0);
    c->busy = 0;
    CHECK(aic_sdio_run(&sdio, 1) == AIC_SDIO_IDLE);
    c->busy = 1;
    for (int n = 0; n < 90; n++)
        CHECK(aic_sdio_run(&sdio, 1) > 0);
    card_free(c);
}

static void test_close(void)
{
    static uint8_t b[4096];

    for (uint32_t length = 1; length <= 2100; length++) {
        for (int message = 0; message < 2; message++) {
            const uint32_t aligned = (length + 3) / 4 * 4;
            uint32_t want, total;

            memset(b, 0xcc, sizeof(b));
            total = aic_sdio_close(b, length, sizeof(b), message);
            /* As both drivers compute it. */
            if (aligned % 512 == 0)
                want = aligned;
            else if (message)
                want = ((aligned + 4) / 512 + 1) * 512;
            else
                want = (aligned + 4 + 511) / 512 * 512;
            CHECK(total == want);
            for (uint32_t k = 0; k < sizeof(b); k++)
                CHECK(b[k] == (k >= length && k < total ? 0 : 0xcc));
            CHECK(!aic_sdio_close(b, length, total - 1, message));
            CHECK(aic_sdio_close(b, length, total, message) == total);
        }
    }
    CHECK(!aic_sdio_close(b, 0, sizeof(b), 0));
    CHECK(!aic_sdio_close(b, 5000, sizeof(b), 0));
}

static void test_messages(void)
{
    for (int i = 0; i < ALL; i++) {
        card *c = card_running(all[i]);
        uint32_t messages, done;

        for (uint32_t body = 12; body <= AIC_SDIO_MESSAGE_MAX - 4; body += 4) {
            c->credits = 40;
            queue_message(c, body);
            CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
            CHECK(!last_status(c, 1));
            CHECK(c->last_length == body + 4 && c->last_function == 1);
            for (uint32_t k = 0; k < body; k++)
                CHECK(c->last_message[4 + k] == (uint8_t)(k + 1));
        }
        /* No room. Data has to wait behind the message. */
        c->credits = 0;
        messages = c->messages;
        done = c->done[1];
        queue_message(c, 40);
        queue_data(c, 100);
        if (needs_room(c)) {
            int32_t before = 0, wait;

            for (int n = 0; n < 60; n++) {
                wait = aic_sdio_run(&sdio, 0);
                CHECK(wait >= 200 && wait <= 10000 && wait >= before);
                before = wait;
            }
            CHECK(before == 10000 && c->done[1] == done && !c->took[0]);
            CHECK(sdio.counters.no_credit == 60);
            /* Data from the card still comes in. */
            offer(c, 1, "x", 1, BLOCKS);
            CHECK(aic_sdio_run(&sdio, 1) == 10000 && c->got_transfers == 1);
        }
        c->credits = 1;
        CHECK(aic_sdio_run(&sdio, 0) == 0);
        CHECK(c->messages == messages + 1 && c->done[1] == done + 1);
        /* The firmware keeps two buffers: no data yet. */
        c->credits = 2;
        CHECK(aic_sdio_run(&sdio, 0) == 200 && !c->took[0]);
        c->credits = 3;
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE && c->frames == 1);

        /* 1532 bytes and the end mark: four blocks, two buffers. */
        if (needs_room(c)) {
            c->credits = 1;
            queue_message(c, 1532 - 4);
            CHECK(aic_sdio_run(&sdio, 0) == 200);
            c->credits = 2;
            CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
            CHECK(c->last_transfer == 2048);
        }

        /* Frames that cannot be sent. */
        done = c->done[1];
        queue_message(c, 0);
        spoil(c, 1, 3);
        queue_message(c, 100);
        spoil(c, 1, AIC_SDIO_MESSAGE_MAX + 1);
        CHECK(aic_sdio_run(&sdio, 0) == 0);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(c->done[1] == done + 2 && sdio.counters.bad_frames == 2);

        /* A failed transfer is reported; the next message goes out. */
        c->credits = 40;
        c->fail_fifo = 1;
        queue_message(c, 100);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(last_status(c, 1) == -5);
        c->fail_fifo = 0;
        queue_message(c, 100);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE && !last_status(c, 1));

        /* Stop with a message that waits. */
        if (needs_room(c)) {
            c->credits = 0;
            queue_message(c, 100);
            CHECK(aic_sdio_run(&sdio, 0) == 200);
            done = c->done[1];
            aic_sdio_stop(&sdio);
            CHECK(c->done[1] == done + 1 && last_status(c, 1) == -1);
            aic_sdio_stop(&sdio);
            CHECK(c->done[1] == done + 1);
        }
        card_free(c);
    }
}

static void test_data(void)
{
    for (int i = 0; i < ALL; i++) {
        card *c = card_running(all[i]);
        uint32_t first;

        /* Every length, one frame each. */
        for (uint32_t payload = 28; payload <= 1532; payload++) {
            c->credits = 40;
            queue_data(c, payload);
            CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
            CHECK(c->transfer_frames == 1 && c->done[0] == c->put[0]);
        }
        /* Batches: limited by the room, by the buffer and by the queue. */
        c->credits = 12;
        for (int n = 0; n < 100; n++)
            queue_data(c, 1532);
        CHECK(aic_sdio_run(&sdio, 0) == 0 && c->transfer_frames == 10);
        CHECK(aic_sdio_run(&sdio, 0) == 200);
        c->credits = c->v3 ? 200 : 127;
        CHECK(aic_sdio_run(&sdio, 0) == 0);
        CHECK(c->transfer_frames == AIC_SDIO_BATCH);
        CHECK(c->last_transfer == AIC_SDIO_BATCH * 1536);
        CHECK(aic_sdio_run(&sdio, 0) == 0);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(c->transfer_frames == 26 && c->done[0] == c->put[0]);

        /* Bad frames between good ones: only they fail. */
        c->credits = 100;
        first = c->put[0];
        for (int n = 0; n < 8; n++) {
            queue_data(c, 60);
            if (n == 0)
                spoil(c, 0, 0);
            if (n == 3)
                spoil(c, 0, 63);
            if (n == 7)
                spoil(c, 0, 1540);
        }
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(c->transfer_frames == 5 && sdio.counters.bad_frames == 3);
        for (uint32_t n = 0; n < 8; n++)
            CHECK((c->status[0][(first + n) % FRAMES] != 0) ==
                  (n == 0 || n == 3 || n == 7));
        CHECK(!sdio.counters.errors);
        CHECK(sdio.counters.sent_frames == 1505 + 100 + 5);

        /* A failed batch: all of its frames fail. */
        c->fail_fifo = 1;
        for (int n = 0; n < 4; n++)
            queue_data(c, 60);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        for (uint32_t n = 8; n < 12; n++)
            CHECK(c->status[0][(first + n) % FRAMES] == -5);
        card_free(c);
    }
}

static void test_power(void)
{
    card *c;

    for (int i = 0; i < ALL; i++) {
        uint32_t woken;

        c = card_new(all[i]);
        sdio.power_save = 1;
        CHECK(!aic_sdio_start(&sdio));
        /* The boot ROM stays awake. */
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE && !c->slept);
        CHECK(!aic_sdio_firmware_started(&sdio));
        woken = c->woken;
        queue_data(c, 100);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_ACTIVE_US);
        CHECK(c->woken == woken + 1 && !c->slept);
        queue_message(c, 100);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_ACTIVE_US);
        CHECK(c->woken == woken + 1 && !c->slept);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE && c->slept == 1);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE && c->slept == 1);
        /* No confirmation: counted, but the message goes out. */
        c->deaf = 1;
        queue_message(c, 100);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_ACTIVE_US);
        CHECK(sdio.counters.wake_failed == 1 && c->messages == 2);
        CHECK(c->woken == woken + 2);
        card_free(c);

        /* Without power_save the running firmware is left alone. */
        c = card_running(all[i]);
        woken = c->woken;
        queue_message(c, 100);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
        CHECK(!c->slept && c->woken == woken);
        card_free(c);
    }
    /* A boot ROM that did not wake up at the start. */
    c = card_new(AIC_CHIP_D80);
    c->deaf = 1;
    CHECK(!aic_sdio_start(&sdio) && sdio.counters.wake_failed == 1);
    c->deaf = 0;
    queue_message(c, 100);
    CHECK(aic_sdio_run(&sdio, 0) == AIC_SDIO_IDLE);
    CHECK(c->woken == 2 && sdio.counters.wake_failed == 1);
    card_free(c);
}

typedef struct {
    aic_sdio_loader loader; /* first, as aic_sdio.h asks */
} platform;

static void load_wait(void *context, uint32_t microseconds)
{
    card *c = context;

    c->waits++;
    c->microseconds += microseconds;
}

static void test_loader(void)
{
    uint8_t payload[1521], reply[16];

    for (size_t k = 0; k < sizeof(payload); k++)
        payload[k] = (uint8_t)k;
    for (int i = 0; i < ALL; i++) {
        card *c = card_new(all[i]);
        uint8_t many[256] = {0};
        uint16_t id = 0, length = 0;
        uint32_t at = 0;
        platform p;

        c->rom = 1;
        aic_sdio_loader_init(&p.loader, &sdio, load_wait, c);
        CHECK(aic_sdio_load_send(&p, 0x400, payload, 4)); /* not started */
        CHECK(aic_sdio_load_receive(&p, &id, reply, 16, &length));
        CHECK(!aic_sdio_start(&sdio));
        for (uint32_t n = 4; n <= 1032; n++) {
            c->credits = 10;
            CHECK(!aic_sdio_load_send(&p, 0x40b, payload, (uint16_t)n));
            CHECK(c->last_function == (all[i] == AIC_CHIP_DCDW ? 2u : 1u));
            CHECK(c->last_length == 16u + n);
            CHECK(!memcmp(c->last_message + 16, payload, n));
            CHECK(c->last_message[8] == 0x0b && c->last_message[9] == 4 &&
                  c->last_message[10] == 1 && c->last_message[12] == 100 &&
                  c->last_message[14] == (uint8_t)n &&
                  c->last_message[15] == n >> 8);
            memset(reply, 0, sizeof(reply));
            CHECK(!aic_sdio_load_receive(&p, &id, reply, sizeof(reply),
                                         &length));
            CHECK(id == 0x40c && length == 8 && reply[4] == 0x5a);
            CHECK(!memcmp(reply, payload, 4) && !reply[8]);
        }
        CHECK(!c->done[1] && !c->waits); /* the queue is not involved */
        CHECK(aic_sdio_load_send(&p, 0x40b, payload, 1521));
        CHECK(aic_sdio_load_send(&p, 0x40b, NULL, 4));

        /* Several messages in one transfer, with two unusable ones. */
        for (uint32_t n = 0; n < 4; n++) {
            many[at] = (uint8_t)(n == 1 ? 6 : 12 + n);
            many[at + 2] = n == 2 ? 0x12 : 0x11;
            many[at + 4] = (uint8_t)n;
            many[at + 10] = (uint8_t)n;
            at += (4u + many[at] + 3) & ~3u;
        }
        offer(c, 1, many, at, BLOCKS);
        CHECK(!aic_sdio_load_receive(&p, &id, reply, 2, &length));
        CHECK(id == 0 && length == 0);
        memset(reply, 0x77, sizeof(reply));
        CHECK(!aic_sdio_load_receive(&p, &id, reply, 2, &length));
        CHECK(id == 3 && length == 3 && p.loader.dropped == 2);
        CHECK(reply[1] != 0x77 && reply[2] == 0x77);
        /* A length beyond the frame, then nothing for long enough. */
        many[10] = 1;
        offer(c, 1, many, 16, BLOCKS);
        c->microseconds = 0;
        CHECK(aic_sdio_load_receive(&p, &id, reply, 16, &length));
        CHECK(p.loader.dropped == 3);
        CHECK(c->microseconds >= AIC_LOAD_REPLY_MS * 1000u &&
              c->microseconds < 2 * AIC_LOAD_REPLY_MS * 1000u);

        /* No room for long. */
        c->credits = 0;
        c->microseconds = 0;
        CHECK((aic_sdio_load_send(&p, 0x400, payload, 4) != 0) ==
              needs_room(c));
        CHECK(!needs_room(c) || (c->microseconds >= 1500000 &&
                                 c->microseconds < 1600000));
        c->dead = 1;
        CHECK(aic_sdio_load_receive(&p, &id, reply, 16, &length));
        CHECK(aic_sdio_load_send(&p, 0x400, payload, 4));
        card_free(c);

        /* The running firmware takes other messages. */
        c = card_running(all[i]);
        aic_sdio_loader_init(&p.loader, &sdio, load_wait, c);
        CHECK(aic_sdio_load_send(&p, 0x400, payload, 4));
        CHECK(aic_sdio_load_receive(&p, &id, reply, 16, &length));
        card_free(c);
    }
}

/* A card that disappears during a busy exchange. */
static void test_removal(void)
{
    static const uint8_t bytes[2048];

    for (int i = 0; i < ALL; i++) {
        for (uint32_t when = 0; when < 60; when++) {
            card *c = card_new(all[i]);
            int32_t wait = 0;

            sdio.power_save = when & 1;
            CHECK(!aic_sdio_start(&sdio) && !aic_sdio_firmware_started(&sdio));
            for (uint32_t n = 0; n < 60 && wait >= 0; n++) {
                if (n < 20) {
                    queue_data(c, 28 + rnd(1500));
                    if (!(n & 3))
                        queue_message(c, 12 + rnd(1400));
                    offer(c, 1, bytes, 1 + rnd(2048), BLOCKS);
                }
                c->credits = rnd(40);
                if (n == when)
                    c->dead = 1;
                wait = aic_sdio_run(&sdio, 1);
                CHECK(wait >= 0 || c->dead);
            }
            CHECK(wait == -1);
            aic_sdio_stop(&sdio);
            CHECK(c->took[1] == c->done[1] && c->took[0] == c->done[0]);
            CHECK(aic_sdio_run(&sdio, 1) == -1);
            card_free(c);
        }
    }
}

/* Requests that fail now and then, and random content from the card. */
static void test_random(void)
{
    static uint8_t junk[3000];

    for (int round = 0; round < 400; round++) {
        card *c = card_new(all[rnd(ALL)]);
        int32_t wait = 0;

        sdio.power_save = (uint8_t)rnd(2);
        CHECK(!aic_sdio_start(&sdio) && !aic_sdio_firmware_started(&sdio));
        c->errors = 20 + (int)rnd(200);
        for (int n = 0; n < 200; n++) {
            const uint32_t length = 1 + rnd(sizeof(junk));
            const uint32_t done = c->done[0];

            for (uint32_t k = 0; k < length; k++)
                junk[k] = (uint8_t)rnd(256);
            if (c->count[1] < 8 && rnd(2))
                offer(c, 1, junk, length, rnd(2) ? BLOCKS : BLOCKS_F2);
            if (c->put[0] - c->done[0] < 100) {
                for (uint32_t k = rnd(12); k; k--)
                    queue_data(c, 28 + rnd(1505));
            }
            if (c->put[1] - c->done[1] < 4 && !rnd(4))
                queue_message(c, 12 + rnd(1520));
            c->credits = rnd(3) ? rnd(120) : 0;
            c->other = !rnd(10);
            wait = aic_sdio_run(&sdio, (int)rnd(2));
            CHECK(wait >= 0); /* single errors do not end it */
            /* A batch that failed never reached the card. */
            if (c->done[0] != done && last_status(c, 0))
                c->frames = c->done[0];
            CHECK(c->took[0] == c->done[0]);
            CHECK(c->took[1] == c->done[1] + sdio.message_pending);
        }
        /* No more errors: everything goes out. */
        c->errors = 0;
        for (int n = 0; n < 200; n++) {
            c->credits = 60;
            wait = aic_sdio_run(&sdio, 1);
            CHECK(wait >= 0);
        }
        CHECK(!c->count[1] && c->done[0] == c->put[0] &&
              c->done[1] == c->put[1]);
        CHECK(wait == AIC_SDIO_IDLE);
        card_free(c);
    }
}

int main(void)
{
    receive_buffer = malloc(AIC_SDIO_RECEIVE_SIZE);
    send_buffer = malloc(AIC_SDIO_SEND_SIZE);
    test_chips();
    test_start();
    test_refused();
    test_receive();
    test_close();
    test_messages();
    test_data();
    test_power();
    test_loader();
    test_removal();
    test_random();
    free(receive_buffer);
    free(send_buffer);
    printf("sdio bus: %lu checks ok\n", checks);
    return 0;
}

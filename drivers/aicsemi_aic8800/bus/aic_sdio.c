/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * See aic_sdio.h.
 *
 * Where the vendor driver and the one submitted to the Linux kernel differ,
 * and what this file does:
 *
 * - Messages to the running firmware. The vendor sends them without a look at
 *   the free buffers (the check is compiled out), the kernel driver checks on
 *   the AIC8800D80, and both check in the boot ROM. This file always checks
 *   on the chips that have message_credits, but does not give up: a firmware
 *   that never has room shows up as a command timeout in the layer above.
 * - Status bit 7 of the second generation ("other interrupt"). Both clear the
 *   cause and then take the bit for a part of the length. Here the length
 *   comes from the other seven bits.
 * - Status that cannot be read, or stays busy. The vendor tries for ever, the
 *   kernel driver 16 times; so does this file.
 * - The pad registers 0xf0, 0xf1 and 0xf8 of function 0. The kernel driver
 *   writes them, the vendor compiled that out. Not written: the values depend
 *   on the clock and the timing, which belong to the host's bus driver.
 * - Sleep of the running firmware. Always on in the kernel driver, off in the
 *   vendor's build. Here power_save decides.
 * - The kernel driver covers only the AIC8800D80 and D80N. For the other
 *   chips the vendor driver is the only source.
 */
#include "aic_sdio.h"
#include "../core/aic_rx.h"
#include <string.h>

enum {
    CCCR_INTERRUPTS = 0x04, /* function 0: interrupt enable */
    CCCR_VENDOR_F2 = 0xf2,

    INTERRUPTS_ALL = 0x07,
    STATUS_OTHER = 0x80,
    STATUS_TRIES = 16,
    ERRORS_MAX = 16,        /* failed requests in a row: the card is gone */
    STALLS_MAX = 100,       /* looks at a FIFO that cannot be read */
    STALL_US = 1000,
    TRANSFERS_MAX = 32,     /* from the card in one aic_sdio_run() */
    BUFFER_SIZE = 1536,     /* one buffer of the firmware */

    AWAKE_CONFIRMED = 0x10,
    WAKEUP_PENDING = 0x01,
    SLEEP_ALLOWED = 0x02,

    FRAME_HEADER = 4,
    FRAME_MESSAGE = 0x11,
    MESSAGE_HEADER = 16,    /* with the frame header and one unused word */
    HOST_TASK = 100,
    DBG_TASK = 1,
    MESSAGE_WAIT_US = 1500000
};

#define FIRST_GENERATION                                                     \
    { 0x02, 0x04, 0x05, 0x09, 0x0a, 0x0b, 0x11, 0x12, 0x07, 0x08 }
#define SECOND_GENERATION                                                    \
    { 0x05, 0x00, 0x01, 0x02, 0x03, AIC_SDIO_NONE, 0x07, 0x04, 0x10, 0x0f }

static const aic_sdio_chip chips[AIC_CHIP_COUNT] = {
    [AIC_CHIP_8800] = {FIRST_GENERATION, 0, 1, 0x7f, 1, 1, AIC_TX_SDIO_OLD},
    [AIC_CHIP_DCDW] = {FIRST_GENERATION, 0, 2, 0x7f, 1, 0, AIC_TX_SDIO_OLD},
    [AIC_CHIP_D80] = {SECOND_GENERATION, 1, 1, 0xff, 0x11, 1, AIC_TX_SDIO},
    [AIC_CHIP_D80N] = {SECOND_GENERATION, 1, 1, 0xff, 0x11, 0, AIC_TX_SDIO},
    [AIC_CHIP_D80X2] = {SECOND_GENERATION, 1, 1, 0xff, 0x11, 1, AIC_TX_SDIO},
};

const aic_sdio_chip *aic_sdio_chip_get(uint8_t chip)
{
    return chip < AIC_CHIP_COUNT && chips[chip].rom_function ? &chips[chip]
                                                             : NULL;
}

static uint32_t get16(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* CRC-8 with polynomial 0x107 over the first three bytes of a frame. */
static uint8_t header_crc(const uint8_t *p)
{
    uint32_t crc = 0;

    for (int i = 0; i < 3; i++) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x80) ? (crc << 1) ^ 0x107 : crc << 1;
    }
    return (uint8_t)crc;
}

/* ---- Requests ---------------------------------------------------------- */

static int account(aic_sdio *s, int status)
{
    if (!status) {
        s->errors_in_row = 0;
        return 0;
    }
    s->counters.errors++;
    if (++s->errors_in_row >= ERRORS_MAX)
        s->failed = 1;
    return status;
}

static int read_register(aic_sdio *s, uint8_t function, uint8_t address,
                         uint8_t *value)
{
    *value = 0;
    return account(s, s->ops->read(s->context, function, address, value));
}

static int write_register(aic_sdio *s, uint8_t function, uint8_t address,
                          uint8_t value)
{
    return account(s, s->ops->write(s->context, function, address, value));
}

/* ---- Set-up ------------------------------------------------------------ */

int aic_sdio_init(aic_sdio *s, const aic_sdio_ops *ops, void *context,
                  uint8_t chip, uint8_t *receive, uint8_t *send)
{
    memset(s, 0, sizeof(*s));
    s->chip = aic_sdio_chip_get(chip);
    if (!s->chip || !ops || !receive || !send)
        return -1;
    s->ops = ops;
    s->context = context;
    s->receive = receive;
    s->send = send;
    return 0;
}

static int start_first_generation(aic_sdio *s)
{
    const aic_sdio_registers *r = &s->chip->registers;
    /* The firmware uses function 2 on every chip, the ROM only on some. */
    uint8_t functions = s->running ? 2 : s->chip->rom_function;
    int status;

    for (uint8_t f = 1; f <= functions; f++) {
        if ((status = account(s, s->ops->enable(s->context, f))) != 0)
            return status;
    }
    for (uint8_t f = functions; f; f--) {
        if ((status = write_register(s, f, r->block, 1)) != 0 ||
            (status = write_register(s, f, r->byte_mode, 1)) != 0)
            return status;
    }
    s->ops->delay(s->context, 10000);
    s->awake = 1;

    if ((status = write_register(s, 1, r->interrupt, INTERRUPTS_ALL)) != 0)
        return status;
    if (!s->running && s->chip->rom_function == 2)
        return write_register(s, 2, r->interrupt, INTERRUPTS_ALL);
    return 0;
}

static int start_second_generation(aic_sdio *s)
{
    const aic_sdio_registers *r = &s->chip->registers;
    uint8_t value;
    int status;

    if ((status = account(s, s->ops->enable(s->context, 1))) != 0 ||
        (status = write_register(s, 0, CCCR_VENDOR_F2, 0x7f)) != 0 ||
        (status = write_register(s, 1, r->byte_mode, 1)) != 0 ||
        (status = write_register(s, 1, r->wakeup,
                                 s->chip->wakeup_value)) != 0)
        return status;
    s->ops->delay(s->context, 5000);
    if ((status = read_register(s, 1, r->awake, &value)) != 0)
        return status;
    /* Without the confirmation the next message wakes the card again. */
    s->awake = (value & AWAKE_CONFIRMED) != 0;
    if (!s->awake)
        s->counters.wake_failed++;

    /*
     * The host's bus driver owns this register and may refuse the write. The
     * vendor goes on as well when it fails.
     */
    s->interrupt_partial =
        write_register(s, 0, CCCR_INTERRUPTS, INTERRUPTS_ALL) != 0;
    return write_register(s, 1, r->interrupt, INTERRUPTS_ALL);
}

int aic_sdio_start(aic_sdio *s)
{
    int status;

    s->started = s->failed = s->errors_in_row = 0;
    s->interrupt_partial = s->idle = s->stalled = 0;
    s->attempts = 0;
    status = s->chip->v3 ? start_second_generation(s)
                         : start_first_generation(s);
    if (status)
        return status;
    /* Something may have come before the interrupts were on. */
    s->more = 1;
    s->started = 1;
    return 0;
}

int aic_sdio_firmware_started(aic_sdio *s)
{
    int status;

    s->running = 1;
    status = aic_sdio_start(s);
    /* The firmware goes to sleep on its own terms: wake it before use. */
    if (s->power_save)
        s->awake = 0;
    return status;
}

void aic_sdio_stop(aic_sdio *s)
{
    if (s->started && !s->failed)
        (void)write_register(s, 1, s->chip->registers.interrupt, 0);
    s->started = 0;
    s->running = 0;
    s->more = 0;
    if (s->message_pending) {
        s->message_pending = 0;
        s->ops->sent(s->context, 1, -1);
    }
}

/* ---- Sleep ------------------------------------------------------------- */

static int wake_boot_rom(aic_sdio *s)
{
    const aic_sdio_registers *r = &s->chip->registers;
    uint8_t value;

    for (int writes = 0; writes < 20 && !s->failed; writes++) {
        if (!write_register(s, 1, r->wakeup, s->chip->wakeup_value)) {
            for (int reads = 0; reads < 10 && !s->failed; reads++) {
                if (!read_register(s, 1, r->awake, &value) &&
                    (value & AWAKE_CONFIRMED))
                    return 1;
                s->ops->delay(s->context, 200);
            }
        }
    }
    return 0;
}

static int wake_firmware(aic_sdio *s)
{
    const uint8_t wakeup = s->chip->registers.wakeup;
    uint8_t value;

    if (write_register(s, 1, wakeup, s->chip->wakeup_value))
        return 0;
    for (int reads = 0; reads < 50 && !s->failed; reads++) {
        if (!read_register(s, 1, wakeup, &value) && !(value & WAKEUP_PENDING))
            return 1;
        s->ops->delay(s->context, 200);
    }
    return 0;
}

/* The card may work although it did not confirm: go on, as both drivers do. */
static void wake(aic_sdio *s)
{
    s->idle = 0;
    if (s->awake)
        return;
    if (!(s->running ? wake_firmware(s) : wake_boot_rom(s)))
        s->counters.wake_failed++;
    s->awake = 1;
}

static void allow_sleep(aic_sdio *s)
{
    const uint8_t wakeup = s->chip->registers.wakeup;
    uint8_t value;

    if (s->chip->v3) {
        (void)write_register(s, 1, wakeup, SLEEP_ALLOWED);
    } else if (!write_register(s, 2, wakeup, SLEEP_ALLOWED)) {
        for (int reads = 0; reads < 100 && !s->failed; reads++) {
            if (!read_register(s, 2, wakeup, &value) &&
                !(value & SLEEP_ALLOWED))
                break;
            s->ops->delay(s->context, 50);
        }
    }
    s->awake = 0;
}

/* ---- From the card ----------------------------------------------------- */

/* Bytes that wait in the FIFO, 0 for none, below 0 for an error. */
static int32_t pending(aic_sdio *s, uint8_t function)
{
    const aic_sdio_registers *r = &s->chip->registers;
    uint8_t status = 0, value;
    uint32_t length;
    int tries = 0, byte_mode;

    for (;; tries++) {
        if (tries == STATUS_TRIES || s->failed)
            return -1;
        if (read_register(s, function, r->status, &status))
            continue;
        if (!(status & STATUS_OTHER))
            break;
        s->counters.other++;
        if (!s->chip->v3)
            continue; /* the register is not valid yet */
        /* The soft interrupt of the card: clear it. */
        if (!read_register(s, function, r->awake, &value))
            (void)write_register(s, function, r->awake,
                                 (uint8_t)(value & ~1u));
        status &= 0x7f;
        break;
    }
    if (!status)
        return 0;

    if (!s->chip->v3) {
        byte_mode = status >= 64;
        length = status * (uint32_t)AIC_SDIO_BLOCK;
    } else if (status > AIC_SDIO_BLOCKS_MAX && status != 0x78) {
        /* 0x71-0x77 and 0x79-0x7f: function 2, all bits set for bytes. */
        byte_mode = (status | 8) == 0x7f;
        length = (status & 7u) * AIC_SDIO_BLOCK;
    } else {
        byte_mode = status == 0x78;
        length = status * (uint32_t)AIC_SDIO_BLOCK;
    }
    if (byte_mode) {
        if (read_register(s, function, r->length, &value))
            return -1;
        length = value * 4u;
        if (!length || length > AIC_SDIO_BLOCK) {
            s->counters.bad_length++;
            return -1;
        }
    }
    return (int32_t)length;
}

/* One transfer into s->receive. Returns its length like pending(). */
static int32_t fetch(aic_sdio *s, uint8_t function)
{
    const int32_t length = pending(s, function);

    if (length <= 0)
        return length;
    if (account(s, s->ops->fifo_read(s->context, function,
                                     s->chip->registers.read_fifo,
                                     s->receive, (uint32_t)length)))
        return -1;
    s->counters.received++;
    s->counters.received_bytes += (uint32_t)length;
    return length;
}

/* While the boot ROM runs, some chips answer through function 2. */
static uint8_t last_function(const aic_sdio *s)
{
    return s->running ? 1 : s->chip->rom_function;
}

static void receive(aic_sdio *s, int interrupt)
{
    uint32_t transfers = 0;
    int32_t length;

    s->more = 0;
    for (uint8_t f = last_function(s); f; f--) {
        while ((length = fetch(s, f)) > 0) {
            s->idle = s->stalled = 0;
            s->ops->received(s->context, s->receive, (uint32_t)length);
            if (++transfers == TRANSFERS_MAX) {
                /* Let the caller send something in between. */
                s->more = 1;
                return;
            }
        }
        if (length < 0) {
            /* Look again, but not for ever: nothing else empties the FIFO. */
            s->more = 1;
            if (++s->stalled >= STALLS_MAX)
                s->failed = 1;
        }
        if (s->failed)
            return;
    }
    if (!s->more)
        s->stalled = 0;
    if (!transfers && interrupt)
        s->counters.empty++;
}

/* ---- To the card ------------------------------------------------------- */

uint32_t aic_sdio_close(uint8_t *buffer, uint32_t length, uint32_t capacity,
                        int message)
{
    uint32_t padded, total;

    if (!length || length > capacity || capacity - length < ((0u - length) & 3))
        return 0;
    padded = (length + 3) & ~3u;
    memset(buffer + length, 0, padded - length);
    length = (uint32_t)aic_sdio_tail(buffer, padded, capacity);
    if (!length)
        return 0;
    total = (length + AIC_SDIO_BLOCK - 1) / AIC_SDIO_BLOCK * AIC_SDIO_BLOCK;
    /* An end mark that fills the last block is followed by another block,
     * but only behind a message. Both drivers do so. */
    if (message && length != padded && total == length)
        total += AIC_SDIO_BLOCK;
    if (total > capacity)
        return 0;
    memset(buffer + length, 0, total - length);
    return total;
}

/* How long to wait for room, which grows as in both drivers. */
static uint32_t backoff(aic_sdio *s)
{
    s->counters.no_credit++;
    if (s->attempts < 40)
        s->attempts++;
    return s->attempts < 30 ? 200 : s->attempts < 40 ? 2000 : 10000;
}

/*
 * Send s->message. 0: done, with the result in *status; otherwise the
 * microseconds after which there may be room.
 */
static uint32_t send_message(aic_sdio *s, int *status)
{
    const aic_sdio_registers *r = &s->chip->registers;
    const uint8_t function = last_function(s);
    uint32_t length;
    uint8_t value;

    wake(s);
    if (s->chip->v3)
        s->message[3] = header_crc(s->message);
    memcpy(s->send, s->message, s->message_length);
    length = aic_sdio_close(s->send, s->message_length, AIC_SDIO_SEND_SIZE, 1);
    if (!length) {
        *status = -1;
        return 0;
    }
    if (s->chip->message_credits) {
        *status = read_register(s, 1, r->credits, &value);
        if (*status)
            return s->failed ? 0 : backoff(s);
        if (length > (uint32_t)(value & s->chip->credit_mask) * BUFFER_SIZE)
            return backoff(s);
    }
    s->attempts = 0;
    *status = account(s, s->ops->fifo_write(s->context, function,
                                            r->write_fifo, s->send, length));
    if (!*status) {
        s->counters.sent_messages++;
        s->counters.sent_transfers++;
    }
    return 0;
}

/* Take the next message. 0: there was none that can be sent. */
static int take_message(aic_sdio *s)
{
    uint32_t length = 0;
    const uint8_t *frame = s->ops->take(s->context, 1, &length);

    if (!frame)
        return 0;
    if (length < FRAME_HEADER || length > AIC_SDIO_MESSAGE_MAX) {
        s->counters.bad_frames++;
        s->ops->sent(s->context, 1, -1);
        return 0;
    }
    memcpy(s->message, frame, length);
    s->message_length = length;
    s->message_pending = 1;
    return 1;
}

/* One batch of data. Returns the microseconds to wait for room, or 0. */
static uint32_t send_data(aic_sdio *s, uint32_t queued)
{
    const aic_sdio_registers *r = &s->chip->registers;
    uint8_t bad[AIC_SDIO_BATCH];
    uint32_t used = 0, taken = 0, good = 0, credits, length;
    const uint8_t *frame;
    uint8_t value;
    int status;

    wake(s);
    if (read_register(s, 1, r->credits, &value))
        return s->failed ? 0 : backoff(s);
    credits = aic_sdio_credits(value, s->chip->credit_mask == 0x7f);
    if (!credits)
        return backoff(s);
    s->attempts = 0;

    while (taken < AIC_SDIO_BATCH && taken < queued && good < credits) {
        length = 0;
        frame = s->ops->take(s->context, 0, &length);
        if (!frame)
            break;
        /* The next frame has to start at a multiple of 4. */
        bad[taken] = length < FRAME_HEADER || length > AIC_TX_FRAME_MAX ||
                     (length & 3);
        if (bad[taken]) {
            s->counters.bad_frames++;
        } else {
            memcpy(s->send + used, frame, length);
            used += length;
            good++;
        }
        taken++;
    }
    status = 0;
    if (good) {
        length = aic_sdio_close(s->send, used, AIC_SDIO_SEND_SIZE, 0);
        status = length ? account(s, s->ops->fifo_write(s->context, 1,
                                                        r->write_fifo,
                                                        s->send, length))
                        : -1;
        if (!status) {
            s->counters.sent_frames += good;
            s->counters.sent_transfers++;
        }
    }
    for (uint32_t i = 0; i < taken; i++)
        s->ops->sent(s->context, 0, bad[i] ? -1 : status);
    return 0;
}

/* ---- The caller's loop ------------------------------------------------- */

int32_t aic_sdio_run(aic_sdio *s, int interrupt)
{
    uint32_t wait = 0, data;
    int status = 0;

    if (!s->started || s->failed)
        return -1;
    if (interrupt || s->more || s->interrupt_partial)
        receive(s, interrupt);
    if (s->failed)
        return -1;

    data = s->ops->queued(s->context, 0);
    if (s->message_pending ||
        (s->ops->queued(s->context, 1) && take_message(s))) {
        wait = send_message(s, &status);
        if (!wait) {
            s->message_pending = 0;
            s->ops->sent(s->context, 1, status);
        }
    } else if (data) {
        wait = send_data(s, data);
    }
    if (s->failed)
        return -1;
    if (s->more)
        return s->stalled ? STALL_US : 0;
    if (wait)
        return (int32_t)wait;
    if (s->ops->queued(s->context, 1) || s->ops->queued(s->context, 0))
        return 0;

    if (s->power_save && s->running && s->awake) {
        if (!s->idle) {
            s->idle = 1;
            return s->interrupt_partial ? AIC_SDIO_POLL_US
                                        : AIC_SDIO_ACTIVE_US;
        }
        allow_sleep(s);
        if (s->failed)
            return -1;
    }
    return s->interrupt_partial ? AIC_SDIO_POLL_US : AIC_SDIO_IDLE;
}

/* ---- Boot ROM ---------------------------------------------------------- */

void aic_sdio_loader_init(aic_sdio_loader *loader, aic_sdio *sdio,
                          void (*wait)(void *, uint32_t), void *context)
{
    memset(loader, 0, sizeof(*loader));
    loader->sdio = sdio;
    loader->wait = wait;
    loader->context = context;
    aic_split_init(&loader->split, AIC_SPLIT_SDIO, sdio->receive, 0);
}

int aic_sdio_load_send(void *context, uint16_t request, const uint8_t *payload,
                       uint16_t length)
{
    aic_sdio_loader *l = (aic_sdio_loader *)context;
    aic_sdio *s = l->sdio;
    uint8_t *m = s->message;
    uint32_t waited = 0, wait;
    int status = -1;

    if (!s->started || s->running || s->failed || s->message_pending ||
        length > AIC_SDIO_MESSAGE_MAX - MESSAGE_HEADER || (length && !payload))
        return -1;
    memset(m, 0, MESSAGE_HEADER);
    put16(m, MESSAGE_HEADER - FRAME_HEADER + (uint32_t)length);
    m[2] = FRAME_MESSAGE;
    put16(m + 8, request);
    put16(m + 10, DBG_TASK);
    put16(m + 12, HOST_TASK);
    put16(m + 14, length);
    if (length)
        memcpy(m + MESSAGE_HEADER, payload, length);
    s->message_length = MESSAGE_HEADER + (uint32_t)length;

    s->attempts = 0;
    while ((wait = send_message(s, &status)) != 0) {
        if (waited >= MESSAGE_WAIT_US)
            return -1;
        s->ops->delay(s->context, wait);
        waited += wait;
    }
    return status;
}

/* The next message in the transfer that was fetched last. */
static int next_reply(aic_sdio_loader *l, uint16_t *id, uint8_t *payload,
                      uint16_t capacity, uint16_t *received)
{
    aic_split_frame frame;
    uint32_t length;
    int result;

    while ((result = aic_split_next(&l->split, &frame)) != 0) {
        /* id, two tasks, length, one unused word */
        if (result < 0 || frame.type != FRAME_MESSAGE || frame.length < 12 ||
            (length = get16(frame.data + 6)) > frame.length - 12) {
            l->dropped++;
            continue;
        }
        *id = (uint16_t)get16(frame.data);
        *received = (uint16_t)length;
        if (length > capacity)
            length = capacity;
        if (length)
            memcpy(payload, frame.data + 12, length);
        return 1;
    }
    return 0;
}

int aic_sdio_load_receive(void *context, uint16_t *id, uint8_t *payload,
                          uint16_t capacity, uint16_t *received)
{
    aic_sdio_loader *l = (aic_sdio_loader *)context;
    aic_sdio *s = l->sdio;
    int32_t length;

    if (!s->started || s->running)
        return -1;
    /*
     * One round takes 1 ms unless the interrupt ends the wait. The short
     * delay behind an interrupt without data keeps a line that never goes
     * quiet from using up all rounds at once.
     */
    for (uint32_t round = 0; round <= AIC_LOAD_REPLY_MS; round++) {
        if (next_reply(l, id, payload, capacity, received))
            return 0;
        length = 0;
        for (uint8_t f = last_function(s); f && length <= 0; f--)
            length = fetch(s, f);
        if (s->failed)
            return -1;
        if (length > 0) {
            aic_split_init(&l->split, AIC_SPLIT_SDIO, s->receive,
                           (size_t)length);
            continue;
        }
        if (round)
            s->ops->delay(s->context, 200);
        l->wait(l->context, 1000);
    }
    return -1;
}

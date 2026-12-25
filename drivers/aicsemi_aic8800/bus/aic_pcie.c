/* SPDX-License-Identifier: GPL-2.0-only */
/* See aic_pcie.h. */
#include "aic_pcie.h"
#include "../chip/aic_load.h"
#include <string.h>

/* Addresses in the chip. */
enum {
    HDMA = 0x40242000,    /* the DMA engine */
    TPCI = 0x40780000,
    MAILBOX = 0x40035000,
    SYSTEM = 0x40500000,

    HDMA_TO_HOST = HDMA + 0x00,   /* starts with the list at this address */
    HDMA_FROM_HOST = HDMA + 0x08,
    HDMA_DONE = HDMA + 0xbc,      /* counts finished list entries */
    TPCI_DOORBELL = TPCI + 0xec,
    MAILBOX_ACK = MAILBOX + 0x208,
    MAILBOX_STATUS = MAILBOX + 0x21c,
    SYSTEM_START = SYSTEM + 0x044, /* first address of the Wi-Fi processor */
    SYSTEM_RESET = SYSTEM + 0x128,
    SYSTEM_RUN = SYSTEM + 0x12c,
    WIFI_PROCESSOR = 1 << 5
};
enum { DOORBELL_MESSAGE = 1, DOORBELL_DATA = 2 };

/* Configuration space. */
enum {
    CONFIG_COMMAND = 0x04,
    COMMAND_MASTER = 1 << 2,
    CONFIG_BAR0 = 0x10,
    CONFIG_CAPABILITIES = 0x34,
    CAPABILITY_PCIE = 0x10,
    LINK_CONTROL = 0x10, /* in the capability */
    LINK_L1 = 1 << 1,
    LINK_CLOCK_REQUEST = 1 << 8,
    WINDOW_SELECT = 0x900
};

/* The shared memory: what both layouts have in common. */
enum {
    SHARED_MESSAGE = 0x004, /* the mailbox */
    SHARED_MESSAGES = 0x61c,
    SHARED_DEBUGS = 0x79c,
    SHARED_PATTERN = 0x820,
    SHARED_RADARS = 0x824,
    SHARED_VECTORS = 0x864,
    SHARED_DESCRIPTORS = 0x884,
    SHARED_RECEIVES = 0xc80, /* number, address, state */
    SHARED_SLOTS = 0x1cf4
};
enum { RECEIVE_STRIDE = 12, RECEIVE_STATE = 8 };

/* Marks that the firmware leaves. */
#define MARK_RECEIVED 0xffffffffu
#define MARK_SENT 0xeeeeeeeeu
#define MARK_MESSAGE 0xaddede2au
#define MARK_CONFIRMATION 0xaddede2bu
#define MARK_PRINT 0xaddede2cu
#define HOST_PATTERN 0xcafefadeu

enum {
    MESSAGE_PARAMETERS = 8,
    MESSAGE_MARK = AIC_PCIE_MESSAGE_SIZE - 4,
    /* In the descriptor in front of a frame. */
    RECEIVE_STATUS = 36,
    RECEIVE_FLAGS = 48,
    FLAG_AMSDU = 1,
    RECEIVE_MARK = 52, /* cleared as the vendor does */
    DMA_POLL_US = 20,
    DMA_POLLS = 10000,
    START_POLL_US = 20000
};

typedef struct {
    uint32_t base, last, address;
} window;

struct aic_pcie_chip {
    uint32_t shared;      /* address in the chip */
    uint32_t size;        /* of the shared memory */
    uint32_t dma_list;    /* offset in it */
    uint32_t area;        /* of memory area 0 with windows */
    uint32_t slots, slot_size;
    uint32_t slot_ready;  /* in a slot */
    uint32_t slot_address;    /* in a slot; 0: in the descriptor only */
    uint32_t slot_list;       /* 0: none */
    uint32_t ready;           /* set by the firmware */
    uint32_t sent, received;  /* counters; 0: none */
    uint32_t start_polls;
    uint8_t start_required;   /* the firmware sets "ready" for certain */
    uint8_t clock_request;    /* has to be off */
    uint8_t splits_amsdu;     /* a receive buffer for each subframe */
    window windows[5];
};

static const aic_pcie_chip chips[2] = {
    { /* AIC8800D80 */
        0x001dc000, 0x3b68, 0x3c00, 0x8000, 177, 44, 32, 36, 0,
        0x3b64, 0, 0, 25, 0, 0, 0,
        { { 0x0000, 0x0fff, HDMA }, { 0x1000, 0x1fff, TPCI },
          { 0x2000, 0x2fff, MAILBOX }, { 0x3000, 0x3fff, SYSTEM },
          { 0x4000, 0x7fff, 0x001dc000 } }
    },
    { /* AIC8800D80X2 */
        0x001d8000, 0x53b4, 0x4000, 0x10000, 250, 52, 44, 0, 0x4fc0,
        0x53a8, 0x53ac, 0x53b0, 200, 1, 1, 1,
        { { 0x0000, 0x0fff, HDMA }, { 0x1000, 0x1fff, TPCI },
          { 0x2000, 0x2fff, MAILBOX }, { 0x3000, 0x3fff, SYSTEM },
          { 0x8000, 0xffff, 0x001d8000 } }
    },
};

static uint32_t get16(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | get16(p + 2) << 16;
}

static void put16(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    put16(p, value);
    put16(p + 2, value >> 16);
}

/* ---- Access ------------------------------------------------------------ */

/* Where the host sees a word of the chip. 0: nowhere. */
static int locate(const aic_pcie *p, uint32_t address, unsigned *bar,
                  uint32_t *offset)
{
    if (address & 3)
        return 0;
    if (p->windowed) {
        for (unsigned i = 0; i < 5; i++) {
            const window *w = &p->chip->windows[i];

            if (address >= w->address &&
                address - w->address <= w->last - w->base) {
                *bar = 0;
                *offset = w->base + (address - w->address);
                return 1;
            }
        }
        return 0;
    }
    *bar = address < 0x40000000 ? 0 : address < 0x40700000 ? 1 : 2;
    *offset = address - (*bar == 0 ? 0 : *bar == 1 ? 0x40000000 : 0x40700000);
    return p->bar_size[*bar] >= 4 && *offset <= p->bar_size[*bar] - 4;
}

/* For addresses that aic_pcie_init() has checked. */
static uint32_t peek(const aic_pcie *p, uint32_t address)
{
    unsigned bar = 0;
    uint32_t offset = 0;

    return locate(p, address, &bar, &offset)
               ? p->ops->read(p->context, bar, offset) : 0;
}

static void poke(const aic_pcie *p, uint32_t address, uint32_t value)
{
    unsigned bar = 0;
    uint32_t offset = 0;

    if (locate(p, address, &bar, &offset))
        p->ops->write(p->context, bar, offset, value);
}

static uint32_t shared_read(const aic_pcie *p, uint32_t offset)
{
    return peek(p, p->chip->shared + offset);
}

static void shared_write(const aic_pcie *p, uint32_t offset, uint32_t value)
{
    poke(p, p->chip->shared + offset, value);
}

/* The status has only a few bits, so it is never all ones. */
static int lost(aic_pcie *p)
{
    if (peek(p, MAILBOX_STATUS) == AIC_PCIE_GONE)
        p->gone = 1;
    return p->gone;
}

/*
 * One transfer with the chip's DMA engine, between p->bounce and any address
 * in the chip. Only while the firmware does not run: the engine is its own
 * then, and the list lies in the shared memory.
 */
static aic_pcie_status transfer(aic_pcie *p, uint32_t address, uint32_t size,
                                int to_chip)
{
    const uint32_t list = p->chip->dma_list;
    uint32_t before, done;

    shared_write(p, list, to_chip ? p->bounce.address : address);
    shared_write(p, list + 4, to_chip ? address : p->bounce.address);
    shared_write(p, list + 8, size | 0x1fu << 16); /* counts in counter 15 */
    shared_write(p, list + 12, 0);
    before = peek(p, HDMA_DONE);
    poke(p, to_chip ? HDMA_FROM_HOST : HDMA_TO_HOST, p->chip->shared + list);
    for (unsigned i = 0; i < DMA_POLLS; i++) {
        p->ops->delay(p->context, DMA_POLL_US);
        done = peek(p, HDMA_DONE);
        if (done == AIC_PCIE_GONE && lost(p))
            return AIC_PCIE_LOST;
        if (done == before)
            continue;
        /* It may have 16 bits or more. */
        if (((done - before) & 0xffff) != 1)
            return AIC_PCIE_DMA;
        /* The vendor waits as well: the data may come after the count. */
        if (!to_chip)
            p->ops->delay(p->context, 1000);
        p->ops->barrier(p->context);
        return AIC_PCIE_OK;
    }
    return AIC_PCIE_DMA;
}

static aic_pcie_status chip_write(aic_pcie *p, uint32_t address,
                                  const uint8_t *bytes, uint32_t size)
{
    unsigned bar = 0;
    uint32_t offset = 0;

    if (!size || size > AIC_PCIE_BOUNCE_SIZE || address & 3 ||
        address > 0xffffffffu - size)
        return AIC_PCIE_INVALID;
    if (p->windowed) {
        memcpy(p->bounce.bytes, bytes, size);
        return transfer(p, address, size, 1);
    }
    for (uint32_t i = 0; i < size; i += 4) {
        uint8_t word[4] = { 0 };

        if (!locate(p, address + i, &bar, &offset))
            return AIC_PCIE_INVALID;
        memcpy(word, bytes + i, size - i < 4 ? size - i : 4);
        p->ops->write(p->context, bar, offset, get32(word));
    }
    return AIC_PCIE_OK;
}

static aic_pcie_status chip_read(aic_pcie *p, uint32_t address,
                                 uint32_t *value)
{
    aic_pcie_status status;
    unsigned bar = 0;
    uint32_t offset = 0;

    if (address & 3)
        return AIC_PCIE_INVALID;
    if (p->windowed) {
        put32(p->bounce.bytes, 0);
        status = transfer(p, address, 4, 0);
        *value = get32(p->bounce.bytes);
        return status;
    }
    if (!locate(p, address, &bar, &offset))
        return AIC_PCIE_INVALID;
    *value = p->ops->read(p->context, bar, offset);
    return *value == AIC_PCIE_GONE && lost(p) ? AIC_PCIE_LOST : AIC_PCIE_OK;
}

/* ---- Set-up ------------------------------------------------------------ */

static int allocate(aic_pcie *p, uint32_t size, aic_pcie_buffer *buffers,
                    unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        if (p->ops->allocate(p->context, size, &buffers[i]))
            return 0;
    }
    return 1;
}

aic_pcie_status aic_pcie_init(aic_pcie *p, const aic_pcie_ops *ops,
                              void *context, aic_tx_bus bus,
                              const uint32_t bar_size[AIC_PCIE_BARS])
{
    static const uint32_t registers[] = {
        TPCI_DOORBELL, MAILBOX_STATUS, SYSTEM_RUN, HDMA + 0xc0
    };
    unsigned bars = 0, bar = 0;
    uint32_t offset = 0;

    memset(p, 0, sizeof(*p));
    if (bus != AIC_TX_PCIE && bus != AIC_TX_PCIE_X2)
        return AIC_PCIE_UNSUPPORTED;
    p->ops = ops;
    p->context = context;
    p->chip = &chips[bus == AIC_TX_PCIE_X2];
    p->layout = aic_tx_layout_get(bus);
    for (unsigned i = 0; i < AIC_PCIE_BARS; i++) {
        p->bar_size[i] = bar_size[i];
        bars += bar_size[i] != 0;
    }
    /* The D80 comes with three areas or with one, the D80X2 with one. */
    p->windowed = bus == AIC_TX_PCIE_X2 || bars == 1;
    if (p->windowed && bar_size[0] < p->chip->area)
        return AIC_PCIE_UNSUPPORTED;
    /* The DMA engine is needed with windows only. */
    for (unsigned i = 0; i < (p->windowed ? 4u : 3u); i++) {
        if (!locate(p, registers[i], &bar, &offset))
            return AIC_PCIE_UNSUPPORTED;
    }
    if (!locate(p, p->chip->shared + p->chip->dma_list + 0x3fc, &bar, &offset)
        || !locate(p, p->chip->shared + p->chip->size - 4, &bar, &offset))
        return AIC_PCIE_UNSUPPORTED;

    if (!allocate(p, AIC_PCIE_BOUNCE_SIZE, &p->bounce, 1) ||
        !allocate(p, 4, &p->pattern, 1) ||
        !allocate(p, AIC_PCIE_MESSAGE_SIZE, p->messages, AIC_PCIE_MESSAGES) ||
        !allocate(p, AIC_PCIE_RECEIVE_SIZE, p->receives, AIC_PCIE_RECEIVES) ||
        /* The firmware has the addresses of these, but uses them for nothing
         * that the vendor's driver reads. */
        !allocate(p, 12, p->descriptors, AIC_PCIE_RECEIVES) ||
        !allocate(p, 260, p->debugs, AIC_PCIE_DEBUGS) ||
        !allocate(p, 24, p->radars, AIC_PCIE_RADARS) ||
        !allocate(p, 98, p->vectors, AIC_PCIE_VECTORS))
        return AIC_PCIE_NO_MEMORY;
    return AIC_PCIE_OK;
}

/* The upper half of such a register pair is a status whose bits a written 1
 * clears, so it is written as 0. */
static void config_change(const aic_pcie *p, uint32_t offset, uint32_t clear,
                          uint32_t set)
{
    uint32_t value = p->ops->config_read(p->context, offset);

    if (value != AIC_PCIE_GONE)
        p->ops->config_write(p->context, offset,
                             ((value & ~clear) | set) & 0xffff);
}

/*
 * The vendor turns L1 off ("msg waitlock at L1"), for the D80X2 the clock
 * request as well. It also means to turn off the L1 substates, but writes to
 * the wrong register; without L1 there are none.
 */
static void configure_link(const aic_pcie *p)
{
    uint32_t at = p->ops->config_read(p->context, CONFIG_CAPABILITIES) & 0xfc;

    for (unsigned i = 0; at >= 0x40 && i < 48; i++) {
        const uint32_t header = p->ops->config_read(p->context, at);

        if (header == AIC_PCIE_GONE)
            return;
        if ((header & 0xff) == CAPABILITY_PCIE) {
            config_change(p, at + LINK_CONTROL,
                          p->chip->clock_request
                              ? LINK_L1 | LINK_CLOCK_REQUEST : LINK_L1, 0);
            return;
        }
        at = header >> 8 & 0xfc;
    }
}

static void set_windows(const aic_pcie *p)
{
    /* The chip compares with the address as the bus sees it. */
    const uint32_t bar0 =
        p->ops->config_read(p->context, CONFIG_BAR0) & ~0xfu;

    for (uint32_t i = 0; i < 5; i++) {
        const window *w = &p->chip->windows[i];
        const uint32_t values[8][2] = {
            { 0x00, 0x80000000 + i }, { 0x0c, bar0 + w->base }, { 0x10, 0 },
            { 0x14, bar0 + w->last }, { 0x18, w->address }, { 0x1c, 0 },
            { 0x04, 0 }, { 0x08, 0x80000000 },
        };

        for (unsigned k = 0; k < 8; k++)
            p->ops->config_write(p->context, WINDOW_SELECT + values[k][0],
                                 values[k][1]);
    }
}

/* A register of each window keeps the bits that it has. Without windows only
 * the shared memory is tried; the vendor tries nothing then. */
static aic_pcie_status check_windows(aic_pcie *p)
{
    const struct {
        uint32_t address, bits;
    } tests[] = {
        { p->chip->shared + 0x7f0, 0xffffffff },
        { HDMA + 0xc0, 0xf }, { TPCI + 0xfc, 0xffffffff },
        { MAILBOX + 0x29c, 0xffffffff }, { SYSTEM + 0x40, 0xffff },
    };

    for (unsigned i = 0; i < (p->windowed ? 5u : 1u); i++) {
        const uint32_t old = peek(p, tests[i].address);
        uint32_t zero, ones;

        poke(p, tests[i].address, 0);
        zero = peek(p, tests[i].address);
        poke(p, tests[i].address, 0xffffffff);
        ones = peek(p, tests[i].address);
        poke(p, tests[i].address, old);
        if (zero != 0 || ones != tests[i].bits)
            return lost(p) ? AIC_PCIE_LOST : AIC_PCIE_WINDOW;
    }
    return AIC_PCIE_OK;
}

static uint32_t test_word(uint32_t i)
{
    return i | i << 8 | i << 16 | i << 24;
}

/* Both directions, with the shared memory as the other side. */
static aic_pcie_status check_dma(aic_pcie *p)
{
    enum { WORDS = AIC_PCIE_BOUNCE_SIZE / 4 };
    aic_pcie_status status;

    for (uint32_t i = 0; i < WORDS; i++)
        put32(p->bounce.bytes + i * 4, test_word(i));
    status = transfer(p, p->chip->shared, WORDS * 4, 1);
    if (status != AIC_PCIE_OK)
        return status;
    for (uint32_t i = 0; i < WORDS; i++) {
        if (shared_read(p, i * 4) != test_word(i))
            return lost(p) ? AIC_PCIE_LOST : AIC_PCIE_DMA;
        shared_write(p, i * 4, ~test_word(i));
    }
    status = transfer(p, p->chip->shared, WORDS * 4, 0);
    if (status != AIC_PCIE_OK)
        return status;
    for (uint32_t i = 0; i < WORDS; i++) {
        if (get32(p->bounce.bytes + i * 4) != ~test_word(i))
            return lost(p) ? AIC_PCIE_LOST : AIC_PCIE_DMA;
    }
    return AIC_PCIE_OK;
}

static void halt(const aic_pcie *p)
{
    poke(p, SYSTEM_RESET, WIFI_PROCESSOR);
    /* Mask and clear the interrupts of both sides. */
    poke(p, MAILBOX + 0x010, 0xfffu << 16);
    poke(p, MAILBOX + 0x008, 0xfffu << 16);
    poke(p, MAILBOX + 0x210, 0x3f);
    poke(p, MAILBOX + 0x208, 0x3f);
}

static void share(const aic_pcie *p, uint32_t offset,
                  const aic_pcie_buffer *buffers, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        shared_write(p, offset + i * 4, buffers[i].address);
}

aic_pcie_status aic_pcie_open(aic_pcie *p)
{
    aic_pcie_status status;

    p->gone = p->running = 0;
    p->reply_length = p->reply_id = 0;
    p->next_message = p->next_receive = p->received = 0;
    p->parts = p->part_total = p->part_filled = 0;
    p->next_slot = p->oldest_slot = p->outstanding = p->transmitted = 0;
    if (p->ops->config_read(p->context, 0) == AIC_PCIE_GONE) {
        p->gone = 1;
        return AIC_PCIE_LOST;
    }
    config_change(p, CONFIG_COMMAND, 0, COMMAND_MASTER);
    configure_link(p);
    if (p->windowed)
        set_windows(p);
    /* Before the halt, which is only a write into the dark until the windows
     * are known to work. */
    status = check_windows(p);
    if (status != AIC_PCIE_OK)
        return status;
    halt(p);
    if (p->windowed) {
        status = check_dma(p);
        if (status != AIC_PCIE_OK)
            return status;
    }

    for (uint32_t i = 0; i < p->chip->size; i += 4)
        shared_write(p, i, 0);
    for (unsigned i = 0; i < AIC_PCIE_MESSAGES; i++)
        put32(p->messages[i].bytes + MESSAGE_MARK, 0);
    put32(p->pattern.bytes, HOST_PATTERN);
    share(p, SHARED_MESSAGES, p->messages, AIC_PCIE_MESSAGES);
    share(p, SHARED_DEBUGS, p->debugs, AIC_PCIE_DEBUGS);
    share(p, SHARED_RADARS, p->radars, AIC_PCIE_RADARS);
    share(p, SHARED_VECTORS, p->vectors, AIC_PCIE_VECTORS);
    share(p, SHARED_PATTERN, &p->pattern, 1);
    share(p, SHARED_DESCRIPTORS, p->descriptors, AIC_PCIE_RECEIVES);
    return lost(p) ? AIC_PCIE_LOST : AIC_PCIE_OK;
}

void aic_pcie_close(aic_pcie *p)
{
    if (!p->gone)
        halt(p);
    p->running = 0;
    config_change(p, CONFIG_COMMAND, COMMAND_MASTER, 0);
    /* The answer comes behind everything that the chip has still written. */
    (void)p->ops->config_read(p->context, 0);
    p->ops->delay(p->context, 1000);
}

/* ---- Loading ----------------------------------------------------------- */

static void give_receive(const aic_pcie *p, uint32_t i)
{
    const uint32_t at = SHARED_RECEIVES + i * RECEIVE_STRIDE;

    put32(p->receives[i].bytes, 0);
    put32(p->receives[i].bytes + RECEIVE_MARK, 0);
    shared_write(p, at, i + 1);
    shared_write(p, at + 4, p->receives[i].address);
    shared_write(p, at + RECEIVE_STATE, 0);
}

static aic_pcie_status start(aic_pcie *p, uint32_t address)
{
    unsigned polls = 0;
    uint32_t ready;

    /* The list of the DMA engine may lie among the descriptors. */
    for (uint32_t i = 0; i < 16; i += 4)
        shared_write(p, p->chip->dma_list + i, 0);
    shared_write(p, p->chip->ready, 0);
    poke(p, SYSTEM_START, address);
    poke(p, SYSTEM_RESET, WIFI_PROCESSOR);
    poke(p, SYSTEM_RUN, WIFI_PROCESSOR);
    for (;;) {
        p->ops->delay(p->context, START_POLL_US);
        ready = shared_read(p, p->chip->ready);
        if (ready == 1)
            break;
        if (ready == AIC_PCIE_GONE && lost(p))
            return AIC_PCIE_LOST;
        if (++polls == p->chip->start_polls) {
            /* The older driver only waits for 500 ms and does not look. */
            if (p->chip->start_required)
                return AIC_PCIE_NOT_READY;
            break;
        }
    }
    p->running = 1;
    for (uint32_t i = 0; i < AIC_PCIE_RECEIVES; i++)
        give_receive(p, i);
    return AIC_PCIE_OK;
}

int aic_pcie_load_send(void *context, uint16_t request, const uint8_t *payload,
                       uint16_t length)
{
    aic_pcie *p = *(aic_pcie **)context;
    uint32_t address, value = 0;
    aic_pcie_status status;

    p->reply_length = 0;
    if (p->gone)
        return AIC_PCIE_LOST;
    if (p->running || length < 4)
        return AIC_PCIE_INVALID;
    address = get32(payload);
    switch (request) {
    case AIC_DBG_MEM_READ_REQ:
        status = chip_read(p, address, &value);
        p->reply_id = AIC_DBG_MEM_READ_CFM;
        p->reply_length = 8;
        break;
    case AIC_DBG_MEM_WRITE_REQ:
        if (length < 8)
            return AIC_PCIE_INVALID;
        value = get32(payload + 4);
        status = chip_write(p, address, payload + 4, 4);
        p->reply_id = AIC_DBG_MEM_WRITE_CFM;
        p->reply_length = 8;
        break;
    case AIC_DBG_MEM_BLOCK_WRITE_REQ:
        if (length < 8 || get32(payload + 4) > length - 8u)
            return AIC_PCIE_INVALID;
        status = chip_write(p, address, payload + 8, get32(payload + 4));
        /* The answer is a status of 0. */
        p->reply_id = AIC_DBG_MEM_BLOCK_WRITE_CFM;
        address = 0;
        p->reply_length = 4;
        break;
    case AIC_DBG_START_APP_REQ:
        status = start(p, address);
        p->reply_id = AIC_DBG_START_APP_CFM;
        p->reply_length = 4;
        break;
    default:
        return AIC_PCIE_INVALID;
    }
    put32(p->reply, address);
    put32(p->reply + 4, value);
    if (status != AIC_PCIE_OK)
        p->reply_length = 0;
    return (int)status;
}

int aic_pcie_load_receive(void *context, uint16_t *id, uint8_t *payload,
                          uint16_t capacity, uint16_t *received)
{
    aic_pcie *p = *(aic_pcie **)context;

    if (!p->reply_length)
        return AIC_PCIE_NOT_READY;
    *id = p->reply_id;
    *received = p->reply_length;
    memcpy(payload, p->reply,
           p->reply_length < capacity ? p->reply_length : capacity);
    p->reply_length = 0;
    return 0;
}

/* ---- From the firmware ------------------------------------------------- */

uint32_t aic_pcie_interrupt(const aic_pcie *p)
{
    const uint32_t status = peek(p, MAILBOX_STATUS);

    if (status && status != AIC_PCIE_GONE)
        poke(p, MAILBOX_ACK, status);
    return status;
}

/* 0: no message in this buffer. */
static int receive_message(aic_pcie *p)
{
    const aic_pcie_buffer *b = &p->messages[p->next_message];
    const uint32_t mark = get32(b->bytes + MESSAGE_MARK);
    uint32_t length;

    if (mark != MARK_MESSAGE && mark != MARK_CONFIRMATION &&
        mark != MARK_PRINT)
        return 0;
    p->ops->barrier(p->context);
    memset(p->message, 0, AIC_PCIE_MESSAGE_FRAME);
    if (mark == MARK_CONFIRMATION) {
        put16(p->message, AIC_CONFIRM_SIZE);
        p->message[2] = AIC_FRAME_CONFIRM;
        memcpy(p->message + 4, b->bytes + MESSAGE_PARAMETERS,
               AIC_CONFIRM_SIZE);
        p->counters.confirmations++;
        p->ops->message(p->context, p->message, 4 + AIC_CONFIRM_SIZE);
    } else if (mark == MARK_MESSAGE) {
        length = get16(b->bytes + 6);
        if (length > MESSAGE_MARK - MESSAGE_PARAMETERS) {
            p->counters.bad_messages++;
        } else {
            put16(p->message, AIC_PCIE_MESSAGE_FRAME - 4 + length);
            p->message[2] = 0x11;
            memcpy(p->message + 4, b->bytes, 6);
            put16(p->message + 10, length);
            memcpy(p->message + AIC_PCIE_MESSAGE_FRAME,
                   b->bytes + MESSAGE_PARAMETERS, length);
            p->counters.messages++;
            p->ops->message(p->context, p->message,
                            AIC_PCIE_MESSAGE_FRAME + length);
        }
    } else {
        p->counters.prints++;
    }
    put32(b->bytes + MESSAGE_MARK, 0);
    /* The register write below makes the cleared mark visible first. */
    shared_write(p, SHARED_MESSAGES + p->next_message * 4, b->address);
    p->next_message = (p->next_message + 1) % AIC_PCIE_MESSAGES;
    return 1;
}

/*
 * How far a counter of the firmware is ahead of ours. A buffer may be marked
 * as done before it is counted, so ours may be ahead for a moment.
 */
static uint32_t ahead(aic_pcie *p, uint32_t offset, uint32_t ours,
                      uint32_t limit)
{
    uint32_t count;

    if (!offset)
        return 0;
    count = shared_read(p, offset) - ours;
    if (count <= limit)
        return count;
    if (count < 0x80000000u)
        p->counters.bad_counts++;
    return 0;
}

/* Where the first subframe of an A-MSDU is in its first buffer; 0: this is
 * none that anyone could read. */
static uint32_t first_subframe(const uint8_t *b)
{
    static const uint8_t security[8] = { 0, 4, 8, 8, 8, 8, 8, 18 };
    const uint8_t *frame = b + AIC_RX_DESCRIPTOR;
    uint32_t at = AIC_RX_DESCRIPTOR + 26;

    if ((frame[0] & 0x8f) != 0x88)
        return 0;
    if ((frame[1] & 3) == 3)
        at += 6;
    if (frame[1] & 0x80)
        at += 4;
    return at + security[get32(b + RECEIVE_STATUS) >> 2 & 7];
}

static void drop_frame(aic_pcie *p)
{
    p->counters.bad_frames++;
    p->part_total = 0;
}

/*
 * One buffer of an A-MSDU from the D80X2, which begins every subframe in a
 * buffer of its own. Puts them behind each other again, as they were sent and
 * as they arrive from every other chip of the family.
 */
static void join_subframe(aic_pcie *p, const uint8_t *b, uint32_t at)
{
    uint32_t size;

    if (!p->subframe) {
        const uint32_t pad = (p->subframe_start - p->part_filled) & 3;

        p->subframe = ((uint32_t)b[at + 12] << 8 | b[at + 13]) + 14;
        if (p->subframe + pad > sizeof(p->frame) - p->part_filled) {
            drop_frame(p);
            return;
        }
        memset(p->frame + p->part_filled, 0, pad);
        p->part_filled += pad;
    }
    size = AIC_PCIE_RECEIVE_SIZE - at;
    if (size > p->subframe)
        size = p->subframe;
    memcpy(p->frame + p->part_filled, b + at, size);
    p->part_filled += size;
    p->subframe -= size;
}

static void accept_frame(aic_pcie *p, uint8_t *b)
{
    const uint32_t total = get16(b) + AIC_RX_DESCRIPTOR;
    uint32_t at = 0;

    if (!p->parts) {
        const int split = p->chip->splits_amsdu &&
                          b[RECEIVE_FLAGS] & FLAG_AMSDU;

        /* The number of buffers. The vendor trusts it only in these cases. */
        p->parts = (split || total > AIC_PCIE_RECEIVE_SIZE) && b[2] ? b[2] : 1;
        p->part_total = total;
        p->part_filled = p->subframe = p->subframe_start = 0;
        if (total == AIC_RX_DESCRIPTOR || total > sizeof(p->frame) ||
            total > p->parts * AIC_PCIE_RECEIVE_SIZE) {
            /* What belongs to it cannot be a frame either. */
            drop_frame(p);
        } else if (p->parts == 1) {
            p->parts = 0;
            p->counters.frames++;
            /* On other buses this byte tells data from messages. */
            b[2] = 0;
            p->ops->data(p->context, b, total);
            return;
        } else if (split) {
            at = first_subframe(b);
            if (!at)
                drop_frame(p);
            memcpy(p->frame, b, at);
            p->part_filled = p->subframe_start = at;
        }
    }
    if (p->part_total && p->subframe_start) {
        join_subframe(p, b, at);
    } else if (p->part_total) {
        uint32_t size = p->part_total - p->part_filled;

        if (size > AIC_PCIE_RECEIVE_SIZE)
            size = AIC_PCIE_RECEIVE_SIZE;
        memcpy(p->frame + p->part_filled, b, size);
        p->part_filled += size;
    }
    if (--p->parts || !p->part_total)
        return;
    if (p->subframe_start) {
        if (p->subframe) {
            drop_frame(p);
            return;
        }
        p->part_total = p->part_filled;
        put16(p->frame, p->part_total - AIC_RX_DESCRIPTOR);
    }
    p->counters.long_frames++;
    p->frame[2] = 0;
    p->ops->data(p->context, p->frame, p->part_total);
}

int aic_pcie_receive(aic_pcie *p, unsigned limit)
{
    uint32_t counted;
    unsigned n;

    if (p->gone)
        return -1;
    if (!p->running)
        return 0;
    for (n = 0; n < limit && receive_message(p); n++)
        ;
    if (n == limit)
        return 1;
    counted = ahead(p, p->chip->received, p->received, AIC_PCIE_RECEIVES);
    for (n = 0; n < limit; n++) {
        const aic_pcie_buffer *b = &p->receives[p->next_receive];

        if (!counted)
            counted = ahead(p, p->chip->received, p->received,
                            AIC_PCIE_RECEIVES);
        if (counted) {
            counted--;
        } else if (shared_read(p, SHARED_RECEIVES + RECEIVE_STATE +
                                      p->next_receive * RECEIVE_STRIDE) !=
                   MARK_RECEIVED) {
            return 0;
        }
        p->ops->barrier(p->context);
        /*
         * A device that is gone answers every read with the mark of a filled
         * buffer. It has not filled the buffer, though: the length, which
         * give_receive() has cleared, is still 0.
         */
        if (!get16(b->bytes) && lost(p))
            return -1;
        accept_frame(p, b->bytes);
        p->received++;
        give_receive(p, p->next_receive);
        p->next_receive = (p->next_receive + 1) % AIC_PCIE_RECEIVES;
    }
    return 1;
}

/* ---- To the firmware --------------------------------------------------- */

int aic_pcie_message_size(const uint8_t *frame, uint32_t length)
{
    uint32_t size;

    if (length < AIC_PCIE_MESSAGE_FRAME || frame[2] != 0x11)
        return -1;
    size = get16(frame + 14);
    return size <= AIC_PCIE_SEND_PARAMETERS &&
           size <= length - AIC_PCIE_MESSAGE_FRAME ? (int)size : -1;
}

aic_pcie_status aic_pcie_send_message(aic_pcie *p, const uint8_t *frame,
                                      uint32_t length)
{
    const int parameters = aic_pcie_message_size(frame, length);
    uint32_t size;

    if (p->gone || !p->running)
        return AIC_PCIE_NOT_READY;
    if (parameters < 0)
        return AIC_PCIE_INVALID;
    size = (uint32_t)parameters + 8;
    /* Identifier, tasks, length and parameters; what comes in front of them
     * belongs to USB. */
    for (uint32_t i = 0; i < size; i += 4) {
        uint8_t word[4] = { 0 };

        memcpy(word, frame + 8 + i, size - i < 4 ? size - i : 4);
        shared_write(p, SHARED_MESSAGE + i, get32(word));
    }
    poke(p, TPCI_DOORBELL, DOORBELL_MESSAGE);
    return AIC_PCIE_OK;
}

int aic_pcie_transmit(aic_pcie *p, uint8_t *frame, uint32_t address,
                      uint32_t length)
{
    const uint32_t slot = p->next_slot;
    const uint32_t at = SHARED_SLOTS + slot * p->chip->slot_size;
    const uint32_t descriptor = p->layout->size;

    if (p->gone || !p->running || length <= descriptor ||
        length - descriptor > 0xffff || p->outstanding == p->chip->slots)
        return -1;
    if (p->chip->slot_address) {
        shared_write(p, at, length - descriptor);
        shared_write(p, at + p->chip->slot_address, address + descriptor);
    } else {
        aic_tx_set_dma(p->layout, frame, address + descriptor);
    }
    /* This write comes after the ones to memory. */
    shared_write(p, at + p->chip->slot_ready, address);
    if (p->chip->slot_list)
        shared_write(p, p->chip->slot_list + slot * 4, address);
    poke(p, TPCI_DOORBELL, DOORBELL_DATA);
    p->next_slot = (slot + 1) % p->chip->slots;
    p->outstanding++;
    return (int)slot;
}

int aic_pcie_transmitted(aic_pcie *p)
{
    const uint32_t slot = p->oldest_slot;

    if (!p->outstanding || p->gone)
        return -1;
    if (!ahead(p, p->chip->sent, p->transmitted, p->outstanding) &&
        shared_read(p, SHARED_SLOTS + slot * p->chip->slot_size +
                           p->chip->slot_ready) != MARK_SENT)
        return -1;
    p->transmitted++;
    p->outstanding--;
    p->counters.sent++;
    p->oldest_slot = (slot + 1) % p->chip->slots;
    return (int)slot;
}

/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of bus/aic_pcie.c and of the firmware loading for PCIe devices,
 * see test_pcie.sh. */
#include "../bus/aic_pcie.h"
#include "../chip/aic_load.h"
#include "test_pcie.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static long checks;
#define CHECK(x)                                                            \
    do {                                                                    \
        checks++;                                                           \
        if (!(x)) {                                                         \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);         \
            exit(1);                                                        \
        }                                                                   \
    } while (0)
/* The same for the inner loops, counted only when it fails. */
#define MUST(x) do { if (!(x)) CHECK(!#x); } while (0)

static uint32_t get16(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | get16(p + 2) << 16;
}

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

static uint32_t seed = 1;
static uint32_t random32(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

/* ---- The layout of the shared memory ------------------------------------ */

/* Not taken from aic_pcie.c: test_pcie.sh compares this with the headers of
 * the vendor's drivers, and the tests run aic_pcie.c against it. */
typedef struct {
    uint32_t message, messages, debugs, pattern, radars, vectors, descriptors;
    uint32_t receives, slots, slot_size, slot_count;
    uint32_t length, address, ready; /* in a slot */
    uint32_t init_done, size;
    uint32_t slot_list, sent, received; /* D80X2 only */
    uint32_t dma_list, base;            /* not in the structure */
} layout;
static const layout layouts[2] = {
    { 0, 0x61c, 0x79c, 0x820, 0x824, 0x864, 0x884, 0xc80, 0x1cf4, 44, 177, 0,
      36, 32, 0x3b64, 0x3b68, 0, 0, 0, 0x3c00, 0x1dc000 },
    { 0, 0x61c, 0x79c, 0x820, 0x824, 0x864, 0x884, 0xc80, 0x1cf4, 52, 250, 4,
      0, 44, 0x53a8, 0x53b4, 0x4fc0, 0x53ac, 0x53b0, 0x4000, 0x1d8000 },
};

/* ---- The chip ---------------------------------------------------------- */

enum { SLOTS = 1 << 20 };
static struct { uint32_t key, value; } slots[SLOTS]; /* key: address + 1 */
static uint32_t used[SLOTS / 2], slots_used;
typedef struct { uint32_t address, value; } change;
static change *trace;
static uint32_t changes, trace_size;

#define HOST 0x90000000u
#define BAR0 0x60000000u
enum { HOST_SIZE = 2 << 20 };
enum { FAULT_NONE, FAULT_STALL, FAULT_TWICE, FAULT_CORRUPT, FAULTS };
static struct {
    const layout *l;
    int x2, bars;
    uint32_t bar_size[3];
    uint32_t config[1024];
    unsigned window_step;
    struct { uint32_t base, limit, address, enabled; } windows[8];
    int gone;       /* 1: now, > 1: after so many accesses */
    uint32_t stuck; /* this register does not take writes */
    int fault, halted, started, never_ready, busy, polls, bluetooth_polls;
    uint32_t start_address, start_at, ready_after, now;
    uint32_t interrupts, acknowledged;
    int message_bells, data_bells;
    uint32_t allocated, allocations, fail_allocation;
    uint32_t next_message, next_receive, next_slot; /* of the firmware */
} chip;
static uint8_t *host;

static uint32_t *slot(uint32_t address)
{
    uint32_t i = address * 2654435761u >> 12;

    MUST(address % 4 == 0 && address != 0xfffffffcu);
    while (slots[i].key && slots[i].key != address + 1)
        i = (i + 1) % SLOTS;
    if (!slots[i].key) {
        MUST(slots_used < SLOTS / 2);
        used[slots_used++] = i;
        slots[i].key = address + 1;
        slots[i].value = 0;
    }
    return &slots[i].value;
}

static uint32_t shared(uint32_t offset)
{
    return *slot(chip.l->base + offset);
}

static uint8_t *bus_memory(uint32_t address, uint32_t size)
{
    MUST(chip.config[1] & 4); /* bus master */
    MUST(address >= HOST && address - HOST < chip.allocated &&
         size <= chip.allocated - (address - HOST));
    return host + (address - HOST);
}

static void run_dma(uint32_t list, int to_chip)
{
    const uint32_t source = *slot(list), target = *slot(list + 4);
    const uint32_t size = *slot(list + 8) & 0xffff;

    MUST(chip.halted && !chip.busy);
    MUST(list == chip.l->base + chip.l->dma_list);
    MUST(*slot(list + 8) >> 16 == 0x1f && *slot(list + 12) == 0);
    MUST(size && size <= 1024);
    if (chip.fault == FAULT_STALL)
        return;
    for (uint32_t i = 0; i < size; i += 4) {
        const uint32_t left = size - i < 4 ? size - i : 4;
        uint8_t word[4] = { 0 };

        if (to_chip) {
            memcpy(word, bus_memory(source + i, left), left);
            if (chip.fault == FAULT_CORRUPT && i == 512)
                word[1] ^= 0x10;
            sim_write(target + i, get32(word));
        } else {
            put32(word, sim_read(source + i));
            memcpy(bus_memory(target + i, left), word, left);
        }
    }
    chip.busy = 1;
    chip.polls = 0;
}

uint32_t sim_read(uint32_t address)
{
    if (address == 0x402420bc && chip.busy && ++chip.polls == 3) {
        chip.busy = 0;
        /* A counter of 16 bits that wraps. */
        *slot(address) = (*slot(address) + 1 + (chip.fault == FAULT_TWICE)) &
                         0xffff;
    }
    if (address == 0x4003521c)
        return chip.interrupts;
    if (address == chip.l->base + chip.l->init_done && chip.started &&
        !chip.never_ready && chip.now - chip.start_at >= chip.ready_after)
        *slot(address) = 1;
    /* Bluetooth, some time after its tables. */
    if (address == 0x40500150 && chip.x2 && ++chip.bluetooth_polls > 5)
        *slot(address) = 1u << 16;
    return *slot(address);
}

void sim_write(uint32_t address, uint32_t value)
{
    uint32_t bits = 0xffffffff;

    if (address == chip.stuck)
        return;
    /* Not the shared memory, the DMA engine and the doorbell. */
    if ((address < 0x1d8000 || address >= 0x1e0000) &&
        address >> 12 != 0x40242 && address >> 12 != 0x40780) {
        if (changes == trace_size) {
            trace_size = trace_size ? trace_size * 2 : 1 << 16;
            trace = realloc(trace, trace_size * sizeof(*trace));
            CHECK(trace);
        }
        trace[changes++] = (change){ address, value };
    }
    switch (address) {
    case 0x40242000:
        run_dma(value, 0);
        return;
    case 0x40242008:
        run_dma(value, 1);
        return;
    case 0x402420c0:
        bits = 0xf;
        break;
    case 0x40500040:
        bits = 0xffff;
        break;
    case 0x40035208:
        chip.acknowledged |= value;
        chip.interrupts &= ~value;
        return;
    case 0x40500128: /* one bit for each processor; 5: Wi-Fi */
        if (value != 32)
            break;
        chip.halted = 1;
        chip.started = 0;
        break;
    case 0x4050012c:
        if (value != 32)
            break;
        MUST(chip.halted);
        chip.halted = 0;
        chip.started = 1;
        chip.start_at = chip.now;
        chip.start_address = *slot(0x40500044);
        break;
    case 0x407800ec:
        MUST(value == 1 || value == 2);
        chip.message_bells += value == 1;
        chip.data_bells += value == 2;
        return;
    default:
        break;
    }
    *slot(address) = value & bits;
}

/* ---- The bus ------------------------------------------------------------ */

static int present(void)
{
    if (chip.gone > 1)
        chip.gone--;
    return chip.gone != 1;
}

/* 0: nothing answers there. */
static uint32_t translate(unsigned bar, uint32_t offset)
{
    MUST(bar < 3 && offset % 4 == 0 && offset < chip.bar_size[bar]);
    if (chip.bars == 3)
        return offset + (bar == 0 ? 0 : bar == 1 ? 0x40000000 : 0x40700000);
    for (int i = 0; i < 5; i++) {
        if (chip.windows[i].enabled && BAR0 + offset >= chip.windows[i].base &&
            BAR0 + offset <= chip.windows[i].limit)
            return chip.windows[i].address + BAR0 + offset -
                   chip.windows[i].base;
    }
    return 0;
}

static uint32_t bar_read(void *context, unsigned bar, uint32_t offset)
{
    const uint32_t address = translate(bar, offset);

    (void)context;
    if (!present())
        return 0xffffffff;
    return address ? sim_read(address) : 0;
}

static void bar_write(void *context, unsigned bar, uint32_t offset,
                      uint32_t value)
{
    const uint32_t address = translate(bar, offset);

    (void)context;
    if (present() && address)
        sim_write(address, value);
}

static uint32_t config_read(void *context, uint32_t offset)
{
    (void)context;
    MUST(offset % 4 == 0 && offset < 4096);
    return present() ? chip.config[offset / 4] : 0xffffffff;
}

static void config_write(void *context, uint32_t offset, uint32_t value)
{
    static const uint32_t order[8] = { 0, 0xc, 0x10, 0x14, 0x18, 0x1c, 4, 8 };
    uint32_t index;

    (void)context;
    MUST(offset % 4 == 0 && offset < 4096);
    if (!present())
        return;
    if (offset < 0x900) {
        CHECK(offset == 4 || offset == 0x80);
        CHECK(value >> 16 == 0); /* a 1 there would clear a status bit */
        chip.config[offset / 4] = (chip.config[offset / 4] & 0xffff0000) |
                                  value;
        return;
    }
    /* The order of the vendor. */
    CHECK(chip.bars == 1 &&
          offset == 0x900 + order[chip.window_step++ % 8]);
    chip.config[offset / 4] = value;
    index = chip.config[0x900 / 4] & 7;
    if (offset == 0x900)
        CHECK(value >> 3 == 0x10000000 && index < 5);
    else if (offset == 0x90c)
        chip.windows[index].base = value;
    else if (offset == 0x914)
        chip.windows[index].limit = value;
    else if (offset == 0x918)
        chip.windows[index].address = value;
    else if (offset == 0x908)
        chip.windows[index].enabled = value == 0x80000000;
    else
        CHECK(!value);
}

static void do_delay(void *context, uint32_t microseconds)
{
    (void)context;
    MUST(microseconds && microseconds <= 100000);
    chip.now += microseconds;
}

static void do_barrier(void *context)
{
    (void)context;
}

static int do_allocate(void *context, uint32_t size, aic_pcie_buffer *buffer)
{
    (void)context;
    if (++chip.allocations == chip.fail_allocation)
        return -1;
    size = (size + 63) & ~63u;
    CHECK(size <= HOST_SIZE - chip.allocated);
    buffer->bytes = host + chip.allocated;
    buffer->address = HOST + chip.allocated;
    memset(buffer->bytes, 0, size);
    chip.allocated += size;
    return 0;
}

/* ---- What the driver hands on ------------------------------------------- */

static uint8_t last[AIC_PCIE_FRAME_MAX];
static uint32_t last_length, got_messages, got_data;

static void take(aic_split_mode mode, int data, const uint8_t *frame,
                 uint32_t length)
{
    aic_split split;
    aic_split_frame f;

    MUST(length && length <= sizeof(last));
    aic_split_init(&split, mode, frame, length);
    MUST(aic_split_next(&split, &f) == 1);
    MUST(data ? f.type == AIC_FRAME_DATA && f.length == length
              : f.type == 0x11 || f.type == AIC_FRAME_CONFIRM);
    MUST(aic_split_next(&split, &f) == 0);
    memcpy(last, frame, length);
    last_length = length;
}

static void do_message(void *context, const uint8_t *frame, uint32_t length)
{
    (void)context;
    take(AIC_SPLIT_USB_MESSAGE, 0, frame, length);
    got_messages++;
}

static void do_data(void *context, const uint8_t *frame, uint32_t length)
{
    (void)context;
    take(AIC_SPLIT_SINGLE, 1, frame, length);
    got_data++;
}

static const aic_pcie_ops ops = {
    bar_read, bar_write, config_read, config_write, do_delay, do_barrier,
    do_allocate, do_message, do_data
};

/* ---- Files ------------------------------------------------------------- */

enum { FILES = AIC_FIRMWARE_PCIE_END - AIC_FIRMWARE_PCIE_FIRST };
static uint8_t *files[FILES];
#define BYTES(id) files[AIC_FIRMWARE_PCIE_##id - AIC_FIRMWARE_PCIE_FIRST]

uint8_t *sim_file(const char *name, uint32_t *size)
{
    for (uint32_t i = 0; i < FILES; i++) {
        const aic_firmware *f = aic_firmware_get(AIC_FIRMWARE_PCIE_FIRST + i);

        if (!strcmp(f->name, name)) {
            uint8_t *copy = malloc(f->size); /* exact, to catch overruns */

            CHECK(copy);
            memcpy(copy, files[i], f->size);
            *size = f->size;
            return copy;
        }
    }
    fprintf(stderr, "no file %s\n", name);
    return NULL;
}

static uint8_t *section(uint8_t *at, uint32_t type, uint32_t count)
{
    memset(at, 0, 24 + count * 8);
    put32(at + 16, type);
    put32(at + 20, count);
    return at + 24;
}

/* A Bluetooth table that fills its file. */
static void make_table(uint8_t *at, uint32_t size)
{
    uint8_t *end = at + size;
    uint32_t rest;

    memset(at, 0, 16);
    memcpy(at, "AICBT_PT_TAG", 12);
    at = section(at + 16, 0, 6);
    for (uint32_t i = 0; i < 4; i++)
        put32(at + i * 8, 0x300000 + i * 4);
    put32(at + 4, 0x3018f8);
    put32(at + 12, 0x30b490);
    put32(at + 36, 1);
    put32(at + 44, 0x4061d000);
    at = section(at + 48, 3, 9);
    for (uint32_t i = 0; i < 9; i++, at += 8)
        put32(at, 0x300100 + i * 4);
    at = section(at, 4, 1);
    put32(at, 0x40500100);
    rest = ((uint32_t)(end - at) - 32) / 8;
    at = section(at + 8, 1, rest);
    for (uint32_t i = 0; i < rest; i++, at += 8) {
        put32(at, 0x300200 + i * 4);
        put32(at + 4, i * 0x01010101);
    }
    CHECK(at == end);
}

static void make_files(void)
{
    for (uint32_t i = 0; i < FILES; i++) {
        const uint32_t size =
            aic_firmware_get(AIC_FIRMWARE_PCIE_FIRST + i)->size;

        files[i] = malloc(size);
        CHECK(files[i]);
        for (uint32_t k = 0; k < size; k++)
            files[i][k] = (uint8_t)(k * 7 + i);
    }
    put32(BYTES(D80_FMAC) + 0x1c, 0x06090101);
    put32(BYTES(D80_FMAC) + 0x198, 0x1708d8);
    put32(BYTES(D80_FMAC) + 0x1a0, 0x171800);
    put32(BYTES(D80_FMAC) + 0x1a4, 0x176f18);
    put32(BYTES(D80X2_FMAC) + 0x1a8, 0x189954);
    put32(BYTES(D80X2_FMAC) + 0x1b0, 0x18a000);
    put32(BYTES(D80X2_FMAC) + 0x1b4, 0x18f714);
    make_table(BYTES(D80X2_TABLE),
               aic_firmware_get(AIC_FIRMWARE_PCIE_D80X2_TABLE)->size);
}

/* Lines of "sha256 path", in the order of aic_firmware_id. */
static void read_files(const char *list)
{
    FILE *in = fopen(list, "r");
    char hash[65], path[1024];

    CHECK(in);
    for (uint32_t i = 0; i < FILES; i++) {
        const aic_firmware *f = aic_firmware_get(AIC_FIRMWARE_PCIE_FIRST + i);
        FILE *image;

        CHECK(fscanf(in, "%64s %1023s", hash, path) == 2);
        files[i] = malloc(f->size + 1);
        CHECK(files[i] && (image = fopen(path, "rb")));
        CHECK(fread(files[i], 1, f->size + 1, image) == f->size);
        fclose(image);
        for (int k = 0; k < AIC_SHA256_SIZE; k++) {
            unsigned byte;

            CHECK(sscanf(hash + k * 2, "%2x", &byte) == 1);
            CHECK(f->sha256[k] == byte);
        }
    }
    fclose(in);
}

/* ---- Loading ------------------------------------------------------------ */

static aic_pcie pcie;
static aic_loader loader;
typedef struct {
    aic_pcie *chip; /* first, for aic_pcie_load_send() */
    int images;
    uint8_t *allocated[AIC_LOAD_IMAGE_MAX];
} platform;

static void load_delay(void *context, uint32_t milliseconds)
{
    (void)context;
    do_delay(NULL, milliseconds * 1000);
}

static int load_image(void *context, const aic_firmware *firmware,
                      const uint8_t **bytes, uint32_t *size,
                      uint8_t sha256[AIC_SHA256_SIZE])
{
    platform *p = context;

    CHECK(p->images < AIC_LOAD_IMAGE_MAX);
    CHECK(firmware->abi == (chip.x2 ? AIC_ABI_PCIE_X2 : AIC_ABI_PCIE));
    p->allocated[p->images] = sim_file(firmware->name, size);
    *bytes = p->allocated[p->images++];
    memcpy(sha256, firmware->sha256, AIC_SHA256_SIZE);
    return 0;
}

static const aic_load_ops load_ops = {
    aic_pcie_load_send, aic_pcie_load_receive, load_delay, load_image
};

static void reset(int x2, int bars)
{
    while (slots_used)
        slots[used[--slots_used]].key = 0;
    changes = 0;
    memset(&chip, 0, sizeof(chip));
    chip.l = &layouts[x2];
    chip.x2 = x2;
    chip.bars = bars;
    chip.bar_size[0] = bars == 3 ? 0x200000 : x2 ? 0x10000 : 0x8000;
    if (bars == 3) {
        chip.bar_size[1] = 0x700000;
        chip.bar_size[2] = 0x100000;
    }
    chip.ready_after = 30000;
    chip.config[0] = x2 ? 0x8d90a69c : 0x8d80a69c;
    chip.config[1] = 0xf9000402; /* errors that nobody has looked at */
    chip.config[4] = BAR0 | 8;
    chip.config[0x34 / 4] = 0x40;
    chip.config[0x40 / 4] = 0x00037001; /* power management, then PCIe */
    chip.config[0x70 / 4] = 0x00020010;
    chip.config[0x80 / 4] = 0x10110143;
    *slot(0x402420bc) = 0xfffe;
    *slot(0x40500000) = 0x00070000;
    got_messages = got_data = 0;
    if (!host)
        host = malloc(HOST_SIZE);
    CHECK(host);
}

static aic_pcie_status init(void)
{
    return aic_pcie_init(&pcie, &ops, NULL,
                         chip.x2 ? AIC_TX_PCIE_X2 : AIC_TX_PCIE,
                         chip.bar_size);
}

static aic_load_status load(uint16_t subsystem_vendor)
{
    platform p = { &pcie, 0, { NULL } };
    aic_load_status status;

    aic_load_init(&loader, &load_ops, &p,
                  aic_device_find(AIC_BUS_PCIE, 0xa69c,
                                  chip.x2 ? 0x8d90 : 0x8d80));
    loader.subsystem_vendor = subsystem_vendor;
    status = aic_load(&loader);
    for (int i = 0; i < p.images; i++)
        free(p.allocated[i]);
    return status;
}

static void bring_up(int x2, int bars)
{
    reset(x2, bars);
    CHECK(init() == AIC_PCIE_OK);
    CHECK(aic_pcie_open(&pcie) == AIC_PCIE_OK);
    CHECK(load(0) == AIC_LOAD_OK);
    CHECK(pcie.running && !pcie.gone);
}

/* In a process of its own, since the vendor's loader changes its tables. */
static void compare_vendor(uint16_t subsystem_vendor)
{
#ifdef AIC_VENDOR_SOURCE
    const change *ours = trace;
    const uint32_t count = changes;
    const int x2 = chip.x2;
    int status;
    pid_t child;

    fflush(stdout);
    child = fork();
    CHECK(child >= 0);
    if (child) {
        CHECK(waitpid(child, &status, 0) == child);
        if (status)
            exit(1);
        checks += count;
        return;
    }
    trace = NULL;
    trace_size = 0;
    reset(x2, 1);
    status = x2 ? vendor_load_d80x2() : vendor_load_d80(subsystem_vendor);
    /* The driver for the D80X2 does not halt the processor before; we do as
     * the older one, which knows this chip as well: five writes. */
    for (uint32_t i = x2 ? 5 : 0, k = 0; i < count || k < changes; i++, k++) {
        if (i >= count || k >= changes || ours[i].address != trace[k].address
            || ours[i].value != trace[k].value) {
            fprintf(stderr, "write %u/%u of %u/%u: ours %08x %08x, vendor"
                    " %08x %08x\n", i, k, count, changes, ours[i].address,
                    ours[i].value, trace[k].address, trace[k].value);
            _exit(1);
        }
    }
    CHECK(status == 0);
    _exit(0);
#else
    (void)subsystem_vendor;
#endif
}

static void test_shared(void)
{
    const layout *l = chip.l;

    /* No list of the DMA engine is left among the descriptors. */
    for (uint32_t i = 0; i < 16; i += 4)
        CHECK(!shared(l->dma_list + i));
    for (uint32_t i = 0; i < AIC_PCIE_RECEIVES; i++) {
        CHECK(shared(l->receives + i * 12) == i + 1);
        bus_memory(shared(l->receives + i * 12 + 4), AIC_PCIE_RECEIVE_SIZE);
        CHECK(!shared(l->receives + i * 12 + 8));
        bus_memory(shared(l->descriptors + i * 4), 12);
    }
    for (uint32_t i = 0; i < AIC_PCIE_MESSAGES; i++)
        bus_memory(shared(l->messages + i * 4), 1036);
    for (uint32_t i = 0; i < AIC_PCIE_DEBUGS; i++)
        bus_memory(shared(l->debugs + i * 4), 260);
    for (uint32_t i = 0; i < AIC_PCIE_RADARS; i++)
        bus_memory(shared(l->radars + i * 4), 24);
    for (uint32_t i = 0; i < AIC_PCIE_VECTORS; i++)
        bus_memory(shared(l->vectors + i * 4), 98);
    CHECK(get32(bus_memory(shared(l->pattern), 4)) == 0xcafefade);
}

static void test_load(void)
{
    change *first = NULL;
    uint32_t count = 0;

    for (int k = 0; k < 6; k++) {
        /* D80 with windows and with three areas, for two board makers; D80X2
         * without and with Bluetooth that already runs. */
        const int x2 = k >= 4, bars = k & 1 && !x2 ? 3 : 1;
        const uint16_t maker = k == 2 || k == 3;
        const uint8_t read[4] = { 0 };
        platform p = { &pcie, 0, { NULL } };
        uint32_t halt = 0;

        reset(x2, bars);
        if (k == 5)
            *slot(0x40500150) = 1u << 16;
        CHECK(init() == AIC_PCIE_OK);
        CHECK(aic_pcie_open(&pcie) == AIC_PCIE_OK);
        CHECK(chip.halted && pcie.windowed == (bars == 1));
        /* L1 is off, the other bits are as before. */
        CHECK(chip.config[0x80 / 4] == (x2 ? 0x10110041u : 0x10110141u));
        CHECK(chip.config[1] == 0xf9000406);
        /* The registers of the self-test are as they were. */
        CHECK(!*slot(0x402420c0) && !*slot(0x407800fc) &&
              !*slot(0x4003529c) && !*slot(0x40500040));
        while (halt < changes && trace[halt].address != 0x40500128)
            halt++;
        CHECK(changes == halt + 5);
        changes = 5;
        memmove(trace, trace + halt, 5 * sizeof(*trace));
        if (load(maker) != AIC_LOAD_OK) {
            fprintf(stderr, "load %d: address %08x\n", k, loader.last_address);
            CHECK(!"load");
        }
        CHECK(chip.started && loader.committed);
        CHECK(!loader.register_mismatches && loader.mcu_variant == x2);
        CHECK(chip.start_address == (x2 ? 0x128000u : 0x120000u));
        test_shared();

        if (!x2 && bars == 1) {
            first = realloc(first, changes * sizeof(*first));
            CHECK(first);
            memcpy(first, trace, changes * sizeof(*first));
            count = changes;
        } else if (!x2) {
            /* The same sequence through windows and without. */
            CHECK(changes == count &&
                  !memcmp(first, trace, count * sizeof(*first)));
        }
        if (bars == 1 && k != 5)
            compare_vendor(maker);
        if (k == 4)
            count = changes;
        CHECK(k != 5 || changes < count);

        /* The loader's messages end with the start. */
        CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_READ_REQ, read, 4));
        changes = 0;
        aic_pcie_close(&pcie);
        CHECK(changes == 5 && trace[0].address == 0x40500128);
        CHECK(chip.halted && !(chip.config[1] & 4) && !pcie.running);
        CHECK(aic_pcie_receive(&pcie, 1) == 0);

        /* And again, on a chip that is in use. */
        CHECK(aic_pcie_open(&pcie) == AIC_PCIE_OK);
        CHECK(load(maker) == AIC_LOAD_OK);
        test_shared();
    }
    free(first);
}

static void test_requests(void)
{
    platform p = { &pcie, 0, { NULL } };
    uint8_t request[1032] = { 0 }, reply[8];
    uint16_t id, received;

    reset(0, 3);
    CHECK(init() == AIC_PCIE_OK && aic_pcie_open(&pcie) == AIC_PCIE_OK);
    CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_MASK_WRITE_REQ, request, 12));
    CHECK(aic_pcie_load_receive(&p, &id, reply, 8, &received));
    CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_READ_REQ, request, 3));
    put32(request, 0x200000);
    CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_READ_REQ, request, 4));
    put32(request, 0x120001);
    CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_WRITE_REQ, request, 8));
    put32(request, 0x1fff00);
    put32(request + 4, 1024);
    CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_BLOCK_WRITE_REQ, request, 1032));
    CHECK(aic_pcie_load_receive(&p, &id, reply, 8, &received));
    put32(request, 0x120000);
    put32(request + 4, 1025);
    CHECK(aic_pcie_load_send(&p, AIC_DBG_MEM_BLOCK_WRITE_REQ, request, 1032));
    put32(request + 4, 0x12345678);
    CHECK(!aic_pcie_load_send(&p, AIC_DBG_MEM_WRITE_REQ, request, 8));
    CHECK(!aic_pcie_load_receive(&p, &id, reply, 8, &received));
    CHECK(id == AIC_DBG_MEM_WRITE_CFM && received == 8);
    CHECK(*slot(0x120000) == 0x12345678 && get32(reply) == 0x120000);
    CHECK(aic_pcie_load_receive(&p, &id, reply, 8, &received));
}

static void test_faults(void)
{
    static const uint32_t registers[] = {
        0x402420c0, 0x407800fc, 0x4003529c, 0x40500040
    };

    for (int k = 0; k < 3; k++) {
        const int x2 = k == 2, bars = k == 1 ? 3 : 1;
        uint32_t count;

        /* Memory areas that are too small, or not there. */
        for (int bar = 0; bar < bars; bar++) {
            reset(x2, bars);
            chip.bar_size[bar] = bars == 3 ? 0x1000 : chip.bar_size[0] - 4096;
            CHECK(init() == AIC_PCIE_UNSUPPORTED && !chip.allocations);
        }
        reset(x2, bars);
        chip.bar_size[0] = 0;
        CHECK(init() == AIC_PCIE_UNSUPPORTED);

        reset(x2, bars);
        CHECK(init() == AIC_PCIE_OK);
        count = chip.allocations;
        for (uint32_t i = 1; i <= count; i += i < 4 ? 1 : 37) {
            reset(x2, bars);
            chip.fail_allocation = i;
            CHECK(init() == AIC_PCIE_NO_MEMORY);
        }

        for (int i = 0; i < 5; i++) {
            reset(x2, bars);
            chip.stuck = i == 4 ? chip.l->base + 0x7f0 : registers[i];
            CHECK(init() == AIC_PCIE_OK);
            CHECK(aic_pcie_open(&pcie) ==
                  (bars == 1 || i == 4 ? AIC_PCIE_WINDOW : AIC_PCIE_OK));
        }
        for (int fault = 1; bars == 1 && fault < FAULTS; fault++) {
            reset(x2, bars);
            CHECK(init() == AIC_PCIE_OK);
            chip.fault = fault;
            CHECK(aic_pcie_open(&pcie) == AIC_PCIE_DMA && chip.now < 1000000);
            chip.fault = chip.busy = 0;
            CHECK(aic_pcie_open(&pcie) == AIC_PCIE_OK);
            if (fault == FAULT_CORRUPT)
                continue;
            chip.fault = fault; /* while it loads */
            CHECK(load(0) == AIC_LOAD_BUS);
            CHECK(loader.callback_status == AIC_PCIE_DMA && !pcie.running);
        }

        /* The firmware does not get ready. */
        reset(x2, bars);
        CHECK(init() == AIC_PCIE_OK && aic_pcie_open(&pcie) == AIC_PCIE_OK);
        chip.never_ready = 1;
        CHECK(load(0) == (x2 ? AIC_LOAD_BUS : AIC_LOAD_OK));
        CHECK(chip.started && chip.now - chip.start_at ==
              (x2 ? 4000000u : 500000u));
        CHECK(!x2 || loader.callback_status == AIC_PCIE_NOT_READY);
        aic_pcie_close(&pcie);
        CHECK(chip.halted && !(chip.config[1] & 4));

        /* The device goes away at any moment. */
        for (int at = 2; at < 60000; at += at < 300 ? 7 : 1913) {
            int lost;

            reset(x2, bars);
            CHECK(init() == AIC_PCIE_OK);
            chip.gone = at;
            lost = aic_pcie_open(&pcie) != AIC_PCIE_OK ||
                   load(0) != AIC_LOAD_OK || aic_pcie_receive(&pcie, 8) < 0;
            CHECK(lost == (chip.gone == 1) && chip.now < 6000000);
            aic_pcie_close(&pcie);
        }
    }
}

/* ---- The running firmware ------------------------------------------------ */

static void fw_message(uint32_t mark, const uint8_t *body, uint32_t size)
{
    uint8_t *b = bus_memory(shared(chip.l->messages + chip.next_message * 4),
                            1036);

    MUST(!get32(b + 1032));
    memcpy(b, body, size);
    put32(b + 1032, mark);
    chip.next_message = (chip.next_message + 1) % AIC_PCIE_MESSAGES;
}

/* The D80X2 counts; whether it also marks every buffer is not known. */
static void fw_buffer(const uint8_t *bytes, uint32_t size, int mark)
{
    const uint32_t at = chip.l->receives + chip.next_receive * 12;

    MUST(shared(at) == chip.next_receive + 1 && !shared(at + 8));
    memcpy(bus_memory(shared(at + 4), AIC_PCIE_RECEIVE_SIZE), bytes, size);
    if (mark || !chip.x2)
        *slot(chip.l->base + at + 8) = 0xffffffff;
    if (chip.x2)
        ++*slot(chip.l->base + chip.l->received);
    chip.next_receive = (chip.next_receive + 1) % AIC_PCIE_RECEIVES;
}

static uint32_t make_frame(uint8_t *b, uint32_t length)
{
    for (uint32_t i = 0; i < length + 60; i++)
        b[i] = (uint8_t)random32();
    put16(b, length);
    b[2] = b[48] = 0;
    return length + 60;
}

static void test_messages(int x2)
{
    uint8_t body[1032];
    uint32_t sent = 0;

    bring_up(x2, 1);
    CHECK(aic_pcie_receive(&pcie, 8) == 0 && !got_messages && !got_data);
    for (int round = 0; round < 400; round++) {
        const uint32_t length = round < 3 ? (uint32_t)round * 512
                                          : random32() % 1025;
        const int kind = round % 7;

        for (uint32_t i = 0; i < sizeof(body); i++)
            body[i] = (uint8_t)random32();
        put16(body + 6, kind == 5 ? 1025 + random32() % 60000 : length);
        fw_message(kind == 3 ? 0xaddede2b : kind == 4 ? 0xaddede2c
                                                      : 0xaddede2a,
                   body, sizeof(body));
        if (kind != 4 && kind != 5)
            sent++;
        CHECK(aic_pcie_receive(&pcie, 8) == 0 && got_messages == sent);
        if (kind == 3) {
            CHECK(last_length == 12 && get16(last) == 8);
            CHECK(last[2] == AIC_FRAME_CONFIRM &&
                  !memcmp(last + 4, body + 8, 8));
        } else if (kind != 4 && kind != 5) {
            CHECK(get16(last) == length + 12 && last[2] == 0x11);
            CHECK(last_length == length + 16 && !memcmp(last + 4, body, 8));
            CHECK(!memcmp(last + 16, body + 8, length));
        }
    }
    CHECK(pcie.counters.bad_messages == 57 && pcie.counters.prints == 57);
    CHECK(pcie.counters.messages + pcie.counters.confirmations == sent);
    /* All buffers at once, in order, and no more than asked for. */
    for (uint32_t i = 0; i < AIC_PCIE_MESSAGES; i++) {
        put16(body + 6, i);
        fw_message(0xaddede2a, body, 8 + i);
    }
    for (uint32_t i = 0; i < AIC_PCIE_MESSAGES; i++)
        CHECK(aic_pcie_receive(&pcie, 1) == 1 && last_length == 16 + i);
    CHECK(aic_pcie_receive(&pcie, 1) == 0);

    /* To the firmware. */
    for (uint32_t length = 0; length <= 501; length++) {
        uint8_t frame[AIC_PCIE_SEND_MAX + 1];

        memset(frame, 0xee, sizeof(frame));
        put16(frame, length + 12);
        frame[2] = 0x11;
        for (uint32_t i = 8; i < 14; i++)
            frame[i] = (uint8_t)(i + length);
        put16(frame + 14, length);
        CHECK(aic_pcie_message_size(frame, 16 + length) ==
              (length <= 500 ? (int)length : -1));
        CHECK(aic_pcie_message_size(frame, 15 + length) == -1);
        CHECK(aic_pcie_send_message(&pcie, frame, 16 + length) ==
              (length <= 500 ? AIC_PCIE_OK : AIC_PCIE_INVALID));
        CHECK(chip.message_bells == (int)length + (length <= 500));
        for (uint32_t i = 0; length <= 500 && i < 8 + length; i++)
            MUST((uint8_t)(shared(4 + (i & ~3u)) >> i % 4 * 8) ==
                 frame[8 + i]);
        CHECK(!shared(0x200)); /* the end of the mailbox */
    }
}

/* One MPDU with an A-MSDU, and the same as the D80X2 delivers it. */
static uint32_t make_amsdu(uint8_t *whole, uint8_t (*parts)[2048],
                           uint32_t *sizes, uint32_t *count, uint32_t cipher,
                           int control, uint32_t subframes)
{
    static const uint32_t security[8] = { 0, 4, 8, 8, 8, 8, 8, 18 };
    const uint32_t first = 60 + 26 + (control ? 4 : 0) + security[cipher];
    uint32_t at = first, n = 0;

    make_frame(whole, first);
    put32(whole + 36, cipher << 2);
    whole[48] = 1;
    whole[60] = 0x88;
    whole[61] = (uint8_t)(2 | (control ? 0x80 : 0));
    memcpy(parts[0], whole, first);
    sizes[0] = first;
    for (uint32_t i = 0; i < subframes; i++) {
        const uint32_t length = 20 + random32() % (random32() % 8 ? 1500
                                                                  : 2300);

        if (i) {
            while ((at - first) % 4)
                whole[at++] = 0;
            sizes[++n] = 0;
        }
        for (uint32_t k = 0; k < length; k++) {
            uint8_t byte = (uint8_t)random32();

            if (k == 12)
                byte = (uint8_t)((length - 14) >> 8);
            if (k == 13)
                byte = (uint8_t)(length - 14);
            if (sizes[n] == 2048)
                sizes[++n] = 0;
            whole[at++] = byte;
            parts[n][sizes[n]++] = byte;
        }
    }
    *count = n + 1;
    put16(whole, at - 60);
    put16(parts[0], at - 60);
    whole[2] = 0;
    parts[0][2] = (uint8_t)*count;
    return at;
}

static void test_data(int x2, int bars)
{
    static uint8_t frame[16384], parts[64][2048];
    uint32_t expected = 0, bad = 0;

    bring_up(x2, bars);
    for (int round = 0; round < 3000; round++) {
        const uint32_t kind = random32() % 12, mark = random32() % 2;
        uint32_t total, sizes[64], n;

        if (kind < 8) {
            total = make_frame(frame, random32() % 1988 + 1);
            /* The number of buffers means nothing here. */
            frame[2] = (uint8_t)random32();
            fw_buffer(frame, total, mark);
            expected++;
        } else if (kind < 10) {
            total = make_frame(frame, 1989 + random32() % 11000);
            frame[2] = (uint8_t)((total + 2047) / 2048);
            for (uint32_t i = 0; i < total; i += 2048)
                fw_buffer(frame + i, total - i < 2048 ? total - i : 2048,
                          mark);
            expected++;
        } else if (kind == 10 && x2) {
            total = make_amsdu(frame, parts, sizes, &n, random32() % 8,
                               random32() % 2, 1 + random32() % 6);
            for (uint32_t i = 0; i < n; i++)
                fw_buffer(parts[i], sizes[i], mark);
            expected++;
        } else {
            /* Too long for its buffer, or empty: dropped. */
            make_frame(frame, 4000 + random32() % 12000);
            frame[2] = (uint8_t)(random32() % 2);
            if (random32() % 2)
                put16(frame, 0);
            fw_buffer(frame, 2048, mark);
            bad++;
            total = 0;
        }
        frame[2] = 0;
        if (random32() % 3)
            continue;
        while (aic_pcie_receive(&pcie, 7) > 0)
            ;
        CHECK(got_data == expected && pcie.counters.bad_frames == bad);
        if (total)
            CHECK(last_length == total && !memcmp(last, frame, total));
    }
    CHECK(pcie.counters.bad_counts == 0 && !pcie.gone);
    while (aic_pcie_receive(&pcie, 100) > 0)
        ;

    /* All buffers in use. */
    make_frame(frame, 100);
    for (uint32_t i = 0; i < AIC_PCIE_RECEIVES; i++)
        fw_buffer(frame, 160, 1);
    got_data = 0;
    CHECK(aic_pcie_receive(&pcie, 1000) == 0);
    CHECK(got_data == AIC_PCIE_RECEIVES);

    if (x2) {
        /* A buffer that is marked first, and counted later. */
        fw_buffer(frame, 160, 1);
        --*slot(chip.l->base + chip.l->received);
        CHECK(aic_pcie_receive(&pcie, 9) == 0);
        CHECK(got_data == AIC_PCIE_RECEIVES + 1);
        ++*slot(chip.l->base + chip.l->received);
        CHECK(aic_pcie_receive(&pcie, 9) == 0);
        CHECK(got_data == AIC_PCIE_RECEIVES + 1 && !pcie.counters.bad_counts);
        /* A counter that cannot be true does not make frames. */
        *slot(chip.l->base + chip.l->received) += 1000;
        CHECK(aic_pcie_receive(&pcie, 1000) == 0);
        CHECK(got_data == AIC_PCIE_RECEIVES + 1 && pcie.counters.bad_counts);
        *slot(chip.l->base + chip.l->received) -= 1000;
    }

    /* A frame of several buffers, of which the rest comes later. */
    got_data = 0;
    make_frame(frame, 5000);
    frame[2] = 3;
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(aic_pcie_receive(&pcie, 10) == 0 && !got_data);
        fw_buffer(frame + i * 2048, i < 2 ? 2048 : 964, 1);
    }
    CHECK(aic_pcie_receive(&pcie, 10) == 0 && got_data == 1);
    frame[2] = 0;
    CHECK(last_length == 5060 && !memcmp(last, frame, 5060));

    /* Every buffer looks filled when the device is gone. */
    chip.gone = 1;
    CHECK(aic_pcie_receive(&pcie, 1000) == -1);
    CHECK(got_data == 1 && pcie.gone);
    chip.gone = 0; /* once is enough */
    CHECK(aic_pcie_receive(&pcie, 1000) == -1);
    CHECK(aic_pcie_transmitted(&pcie) == -1);
}

static void test_bad_amsdu(void)
{
    static uint8_t frame[16384], parts[64][2048];
    uint32_t sizes[64], n;

    bring_up(1, 1);
    for (int kind = 0; kind < 5; kind++) {
        const uint32_t before = got_data, bad = pcie.counters.bad_frames;
        const uint32_t good = kind == 4;

        do
            make_amsdu(frame, parts, sizes, &n, 3, 0, 4);
        while (n != 4);
        if (kind == 0)
            parts[2][12] = 0x3f; /* longer than the longest frame */
        if (kind == 1)
            parts[3][12] = 0xff;
        if (kind == 2)
            parts[0][60] = 0x08; /* no QoS, so no A-MSDU */
        if (kind == 3) {         /* longer than all that follows */
            parts[3][12] = 0x08;
            sizes[3] = 1500;
        }
        for (uint32_t i = 0; i < n; i++)
            fw_buffer(parts[i], sizes[i], 1);
        CHECK(aic_pcie_receive(&pcie, 100) == 0);
        CHECK(got_data == before + good);
        CHECK(pcie.counters.bad_frames == bad + !good);
        /* The next frame is not affected. */
        make_frame(frame, 200);
        fw_buffer(frame, 260, 1);
        CHECK(aic_pcie_receive(&pcie, 100) == 0);
        CHECK(got_data == before + good + 1 && !memcmp(last, frame, 260));
    }
}

/* Reads what the driver has queued, as the firmware does. */
static void fw_transmit(uint32_t address, uint32_t length)
{
    const uint32_t at = chip.l->slots + chip.next_slot * chip.l->slot_size;
    const uint32_t size = chip.l->slot_size;
    const uint8_t *descriptor = bus_memory(shared(at + chip.l->ready), size);

    MUST(shared(at + chip.l->ready) == address);
    if (chip.x2) {
        MUST(shared(chip.l->slot_list + chip.next_slot * 4) == address);
        MUST(get32(descriptor + chip.l->address) == address + size);
    } else {
        MUST((shared(at + chip.l->length) & 0xffff) == length - size);
        MUST(shared(at + chip.l->address) == address + size);
    }
    chip.next_slot = (chip.next_slot + 1) % chip.l->slot_count;
}

static void test_transmit(int x2, int bars)
{
    const uint32_t count = layouts[x2].slot_count;
    const uint32_t size = layouts[x2].slot_size;
    uint32_t done = 0, queued = 0, slots_at, bad;
    aic_pcie_buffer b;

    bring_up(x2, bars);
    slots_at = chip.l->base + chip.l->slots;
    CHECK(!do_allocate(NULL, 2048, &b));
    CHECK(aic_pcie_transmitted(&pcie) == -1);
    CHECK(aic_pcie_transmit(&pcie, b.bytes, b.address, size) == -1);
    for (int round = 0; round < 4000; round++) {
        if (random32() % 2 && queued - done < count) {
            const uint32_t length = size + 1 + random32() % 1500;

            CHECK(aic_pcie_transmit(&pcie, b.bytes, b.address, length) ==
                  (int)(queued % count));
            CHECK(chip.data_bells == (int)++queued);
            fw_transmit(b.address, length);
        } else if (queued != done) {
            CHECK(aic_pcie_transmitted(&pcie) == -1);
            if (x2 && random32() % 2)
                *slot(chip.l->base + chip.l->sent) = done + 1;
            else
                *slot(slots_at + done % count * size + chip.l->ready) =
                    0xeeeeeeee;
            CHECK(aic_pcie_transmitted(&pcie) == (int)(done++ % count));
            CHECK(aic_pcie_transmitted(&pcie) == -1);
        }
    }
    while (queued - done < count)
        CHECK(aic_pcie_transmit(&pcie, b.bytes, b.address, 200) ==
              (int)(queued++ % count));
    CHECK(aic_pcie_transmit(&pcie, b.bytes, b.address, 200) == -1);
    if (x2) {
        bad = pcie.counters.bad_counts;
        *slot(chip.l->base + chip.l->sent) = done + count + 1;
        CHECK(aic_pcie_transmitted(&pcie) == -1);
        CHECK(pcie.counters.bad_counts == bad + 1);
        *slot(chip.l->base + chip.l->sent) = done + count;
    } else {
        for (uint32_t i = 0; i < count; i++)
            *slot(slots_at + i * size + chip.l->ready) = 0xeeeeeeee;
    }
    for (uint32_t i = 0; i < count; i++)
        CHECK(aic_pcie_transmitted(&pcie) == (int)(done++ % count));
    CHECK(aic_pcie_transmitted(&pcie) == -1 && pcie.counters.sent == done);

    /* Interrupts. */
    CHECK(aic_pcie_interrupt(&pcie) == 0);
    chip.interrupts = 5;
    chip.acknowledged = 0;
    CHECK(aic_pcie_interrupt(&pcie) == (AIC_PCIE_IRQ_MESSAGE |
                                        AIC_PCIE_IRQ_SENT));
    CHECK(chip.acknowledged == 5 && !chip.interrupts);
    chip.gone = 1;
    CHECK(aic_pcie_interrupt(&pcie) == AIC_PCIE_GONE);
    chip.gone = 0;
    changes = 0;
    pcie.gone = 1;
    CHECK(aic_pcie_transmit(&pcie, b.bytes, b.address, 200) == -1);
    aic_pcie_close(&pcie);
    CHECK(!changes && !(chip.config[1] & 4));
}

/* A chip that writes anything, wherever it may. */
static void test_fuzz(void)
{
    for (uint32_t round = 0; round < 60; round++) {
        const int x2 = round & 1;
        aic_pcie_buffer b;

        seed = (round + 1) * 2654435761u;
        bring_up(x2, 1);
        CHECK(!do_allocate(NULL, 2048, &b));
        for (int step = 0; step < 4000; step++) {
            uint8_t *p;

            switch (random32() % 8) {
            case 0:
                p = pcie.messages[random32() % 2 ? pcie.next_message
                                                 : random32() % 96].bytes;
                put32(p + random32() % 259 * 4, random32());
                put32(p + 1032, 0xaddede2a + random32() % 4);
                break;
            case 1:
            case 2:
                p = pcie.receives[pcie.next_receive].bytes;
                for (int k = 0; k < 40; k++)
                    p[random32() % 2048] = (uint8_t)random32();
                put16(p, random32() % 2 ? random32() % 3000 : random32());
                p[2] = (uint8_t)(random32() % 4 ? random32() % 5 : random32());
                p[60] = 0x88;
                *slot(chip.l->base + chip.l->receives +
                      pcie.next_receive * 12 + 8) = 0xffffffff;
                break;
            case 3:
                *slot(chip.l->base + (random32() % chip.l->size & ~3u)) =
                    random32();
                break;
            case 4:
                *slot(chip.l->base + (x2 ? random32() % 2 ? chip.l->received
                                                          : chip.l->sent
                                         : 0x1874)) += random32() % 4;
                break;
            case 5:
                aic_pcie_transmit(&pcie, b.bytes, b.address,
                                  random32() % 2048);
                break;
            case 6:
                while (aic_pcie_transmitted(&pcie) >= 0)
                    ;
                break;
            default:
                aic_pcie_receive(&pcie, 1 + random32() % 100);
                break;
            }
            MUST(pcie.outstanding <= layouts[x2].slot_count);
            MUST(pcie.part_filled <= sizeof(pcie.frame));
        }
        CHECK(!pcie.gone && got_data && got_messages);
    }
}

static void test_tables(void)
{
    const aic_device_id *id;
    size_t count = 0;

    for (; (id = aic_pcie_device_get(count)) != NULL; count++) {
        CHECK(id->bus == AIC_BUS_PCIE && id->stage == AIC_STAGE_ROM);
        CHECK(aic_device_find(AIC_BUS_PCIE, id->vendor, id->product) == id);
        CHECK(!aic_device_find(AIC_BUS_SDIO, id->vendor, id->product));
        CHECK(aic_chip_get(id->chip));
    }
    CHECK(count == 2);
    CHECK(!aic_firmware_get(AIC_FIRMWARE_PCIE_END));
    CHECK(!aic_firmware_get(AIC_FIRMWARE_PCIE_FIRST - 1));
    for (uint32_t i = 0; i < FILES; i++) {
        const aic_firmware *f = aic_firmware_get(AIC_FIRMWARE_PCIE_FIRST + i);

        CHECK(f && f->size && f->abi == (f->chip == AIC_CHIP_D80X2
                                             ? AIC_ABI_PCIE_X2 : AIC_ABI_PCIE));
        CHECK(strlen(f->name) < AIC_FIRMWARE_NAME_MAX);
    }
    for (int bus = 0; bus < AIC_TX_LAYOUTS; bus++) {
        if (bus == AIC_TX_PCIE || bus == AIC_TX_PCIE_X2)
            continue;
        reset(0, 1);
        CHECK(aic_pcie_init(&pcie, &ops, NULL, (aic_tx_bus)bus, chip.bar_size)
              == AIC_PCIE_UNSUPPORTED);
    }
}

static void print_layouts(void)
{
    for (int i = 0; i < 2; i++) {
        const layout *l = &layouts[i];

        printf("%#x %#x %#x %#x %#x %#x %#x %#x %#x %u %u %u %u %u %#x %#x",
               l->message, l->messages, l->debugs, l->pattern, l->radars,
               l->vectors, l->descriptors, l->receives, l->slots, l->slot_size,
               l->slot_count, l->length, l->address, l->ready, l->init_done,
               l->size);
        if (i)
            printf(" %#x %#x %#x", l->slot_list, l->sent, l->received);
        putchar('\n');
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "-l")) {
        for (uint32_t i = 0; i < FILES; i++) {
            const aic_firmware *f = aic_firmware_get(
                AIC_FIRMWARE_PCIE_FIRST + i);

            printf("%s,%u,", f->name, f->size);
            for (int k = 0; k < AIC_SHA256_SIZE; k++)
                printf("%02x", f->sha256[k]);
            printf(",%s\n", f->chip == AIC_CHIP_D80X2 ? "D80X2,PCIE_X2"
                                                      : "D80,PCIE");
        }
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "-s")) {
        print_layouts();
        return 0;
    }
    test_tables();
    if (argc > 1)
        read_files(argv[1]);
    else
        make_files();
    test_load();
    if (argc == 1) {
        test_requests();
        test_faults();
        for (int k = 0; k < 3; k++) {
            test_messages(k == 2);
            test_data(k == 2, k == 1 ? 3 : 1);
            test_transmit(k == 2, k == 1 ? 3 : 1);
        }
        test_bad_amsdu();
        test_fuzz();
    }
    printf("pcie: %ld checks passed (%s)\n", checks,
           argc > 1 ? "real firmware, compared with the vendor's loaders"
                    : "synthetic firmware");
    return 0;
}

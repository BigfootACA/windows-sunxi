/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of the firmware loading for SDIO devices, see test_sdio.sh. */
#include "../chip/aic_load.h"
#include "test_sdio.h"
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

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> 8 * i);
}

/* ---- The chip ---------------------------------------------------------- */

enum { SLOTS = 1 << 19, TRACE = 4096 };
static struct { uint32_t key, value; } slots[SLOTS]; /* key: address + 1 */
typedef struct { uint32_t kind, address, a, b; } change;
static change trace[TRACE];
static int changes;
static uint32_t block_end, used[SLOTS / 2], slots_used;

static uint32_t *slot(uint32_t address)
{
    uint32_t i = address * 2654435761u >> 13;

    if (address % 4 || address == 0xffffffffu)
        CHECK(!"bad address");
    while (slots[i].key && slots[i].key != address + 1)
        i = (i + 1) % SLOTS;
    if (!slots[i].key) {
        CHECK(slots_used < SLOTS / 2);
        used[slots_used++] = i;
        slots[i].key = address + 1;
        slots[i].value = 0;
    }
    return &slots[i].value;
}

uint32_t sim_read(uint32_t address)
{
    return *slot(address);
}

static void record(uint32_t kind, uint32_t address, uint32_t a, uint32_t b)
{
    CHECK(changes < TRACE);
    trace[changes++] = (change){ kind, address, a, b };
}

void sim_write(uint32_t address, uint32_t value)
{
    record(SIM_WRITE, address, value, 0);
    *slot(address) = value;
}

void sim_mask(uint32_t address, uint32_t mask, uint32_t value)
{
    record(SIM_MASK, address, mask, value);
    *slot(address) = (*slot(address) & ~mask) | (value & mask);
}

/* Blocks that follow each other become one entry: the vendor splits some
 * files into smaller pieces than we do. a: size, b: hash. */
void sim_block(uint32_t address, const uint8_t *bytes, uint32_t size)
{
    change *c;

    if (!changes || trace[changes - 1].kind != SIM_BLOCK ||
        block_end != address)
        record(SIM_BLOCK, address, 0, 2166136261u);
    c = &trace[changes - 1];
    c->a += size;
    block_end = address + size;
    for (uint32_t i = 0; i < size; i++)
        c->b = (c->b ^ bytes[i]) * 16777619u;
    for (uint32_t i = 0; i + 4 <= size; i += 4)
        *slot(address + i) = get32(bytes + i);
}

void sim_start(uint32_t address, uint32_t type)
{
    record(SIM_START, address, type, 0);
}

/* ---- Files ------------------------------------------------------------- */

enum { FILES = AIC_FIRMWARE_SDIO_END - AIC_FIRMWARE_SDIO_FIRST };
static uint8_t *files[FILES];

#define BYTES(id) files[AIC_FIRMWARE_SDIO_##id - AIC_FIRMWARE_SDIO_FIRST]
#define SIZE(id) aic_firmware_get(AIC_FIRMWARE_SDIO_##id)->size

uint8_t *sim_file(const char *name, uint32_t *size)
{
    for (uint32_t i = 0; i < FILES; i++) {
        const aic_firmware *f = aic_firmware_get(AIC_FIRMWARE_SDIO_FIRST + i);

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

/* A Bluetooth table that fills its file. adid 0: no section with addresses. */
static void make_table(uint8_t *at, uint32_t size, uint32_t ram, uint32_t adid,
                       uint32_t patch, uint32_t extension)
{
    uint8_t *end = at + size;
    uint32_t rest;

    memset(at, 0, 16);
    memcpy(at, "AICBT_PT_TAG", 12);
    at += 16;
    if (adid) {
        at = section(at, 0, extension ? 6 : 4);
        for (uint32_t i = 0; i < 4; i++)
            put32(at + i * 8, ram + i * 4);
        put32(at + 4, adid);
        put32(at + 12, patch);
        at += 32;
        if (extension) {
            put32(at + 4, 1);
            put32(at + 12, extension);
            at += 16;
        }
    }
    at = section(at, 3, 9);
    for (uint32_t i = 0; i < 9; i++, at += 8)
        put32(at, ram + 0x100 + i * 4);
    at = section(at, 4, 1);
    put32(at, 0x40500000);
    at = section(at + 8, 6, 2);
    memcpy(at, "version string", 15);
    at += 16;
    rest = ((uint32_t)(end - at) - 24) / 8;
    at = section(at, 1, rest);
    for (uint32_t i = 0; i < rest; i++, at += 8) {
        put32(at, ram + 0x200 + i * 4);
        put32(at + 4, i * 0x01010101);
    }
    CHECK(at == end);
}

static void make_pairs(uint8_t *at, uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes / 8; i++, at += 8) {
        put32(at, 0x00110000 + i * 4);
        put32(at + 4, 0x00180001 + i * 16);
    }
}

static void make_files(void)
{
    for (uint32_t i = 0; i < FILES; i++) {
        uint32_t size = aic_firmware_get(AIC_FIRMWARE_SDIO_FIRST + i)->size;

        files[i] = malloc(size);
        CHECK(files[i]);
        for (uint32_t k = 0; k < size; k++)
            files[i][k] = (uint8_t)(k * 7 + i);
    }
    for (int h = 0; h < 2; h++) {
        uint8_t *p = h ? BYTES(D80_H_FMAC) : BYTES(D80_FMAC);

        put32(p + 0x1c, 0x06090101);
        put32(p + 0x198, 0x177158);
        put32(p + 0x1a0, 0x177c00);
        put32(p + 0x1a4, 0x17d318);
        p = h ? BYTES(DCDW_H_TABLE) : BYTES(DCDW_TABLE);
        put32(p, 0x00187f00);
        make_pairs(p + 128, (h ? SIZE(DCDW_H_TABLE) : SIZE(DCDW_TABLE)) - 128);
    }
    put32(BYTES(D80X2_FMAC) + 0x1a8, 0x194acc);
    put32(BYTES(D80X2_FMAC) + 0x1b0, 0x196000);
    put32(BYTES(D80X2_FMAC) + 0x1b4, 0x19b714);
    make_pairs(BYTES(D80N_TABLE), SIZE(D80N_TABLE));
    make_table(BYTES(8800_TABLE), SIZE(8800_TABLE), 0x160000, 0, 0, 0);
    make_table(BYTES(8800_U03_TABLE), SIZE(8800_U03_TABLE), 0x160000, 0, 0, 0);
    make_table(BYTES(DCDW_BT_TABLE), SIZE(DCDW_BT_TABLE), 0x190000, 0x1017d8,
               0x10a800, 0x194000);
    make_table(BYTES(DCDW_H_BT_TABLE), SIZE(DCDW_H_BT_TABLE), 0x190000,
               0x1017d8, 0x10a800, 0);
    make_table(BYTES(D80_TABLE), SIZE(D80_TABLE), 0x1e8000, 0x201940, 0x1e0000,
               0x20b43c);
    make_table(BYTES(D80N_BT_TABLE), SIZE(D80N_BT_TABLE), 0x1a8000, 0x101560,
               0x107bb0, 0x4061c000);
    make_table(BYTES(D80X2_TABLE), SIZE(D80X2_TABLE), 0x300000, 0x3018f8,
               0x30b490, 0x4061d000);
}

/* Lines of "sha256 path", in the order of aic_firmware_id. */
static void read_files(const char *list)
{
    FILE *in = fopen(list, "r");
    char hash[65], path[1024];

    CHECK(in);
    for (uint32_t i = 0; i < FILES; i++) {
        const aic_firmware *f = aic_firmware_get(AIC_FIRMWARE_SDIO_FIRST + i);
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

/* ---- Platform ---------------------------------------------------------- */

typedef enum {
    FAULT_NONE, FAULT_SEND, FAULT_SILENT, FAULT_SHORT, FAULT_LONG,
    FAULT_ADDRESS, FAULT_STATUS, FAULT_FLOOD, FAULTS
} fault;

typedef struct {
    int commands, fault_at, hit;
    fault fault;
    int images, bad_image, bad_kind;
    uint16_t id, received;
    uint8_t reply[16];
    uint32_t fuzz, seed;
    uint8_t *allocated[AIC_LOAD_IMAGE_MAX];
} platform;

static uint32_t random32(platform *p)
{
    p->seed = p->seed * 1664525u + 1013904223u;
    return p->seed >> 8 ^ p->seed << 11;
}

static int do_send(void *context, uint16_t request, const uint8_t *payload,
                   uint16_t length)
{
    platform *p = context;
    uint32_t address = get32(payload), count;
    fault f = p->commands++ == p->fault_at ? p->fault : FAULT_NONE;

    CHECK(!p->hit); /* nothing may follow a failure */
    p->id = request + 1;
    p->received = 8;
    memset(p->reply, 0, sizeof(p->reply));
    put32(p->reply, address);
    if (f == FAULT_SEND) {
        p->hit = 1;
        return -5;
    }
    switch (request) {
    case AIC_DBG_MEM_READ_REQ:
        CHECK(length == 4);
        put32(p->reply + 4, sim_read(address));
        break;
    case AIC_DBG_MEM_WRITE_REQ:
        CHECK(length == 8);
        sim_write(address, get32(payload + 4));
        put32(p->reply + 4, get32(payload + 4));
        break;
    case AIC_DBG_MEM_MASK_WRITE_REQ:
        CHECK(length == 12);
        sim_mask(address, get32(payload + 4), get32(payload + 8));
        put32(p->reply + 4, sim_read(address));
        break;
    case AIC_DBG_MEM_BLOCK_WRITE_REQ:
        count = get32(payload + 4);
        CHECK(length == 8 + 1024 && count && count <= 1024);
        for (uint32_t i = count; i < 1024; i++)
            if (payload[8 + i])
                CHECK(!"padding");
        sim_block(address, payload + 8, count);
        put32(p->reply, f == FAULT_STATUS);
        p->received = 4;
        break;
    case AIC_DBG_START_APP_REQ:
        CHECK(length == 8);
        sim_start(address, get32(payload + 4));
        put32(p->reply, 0);
        p->received = 4;
        break;
    default:
        CHECK(!"unknown request");
    }
    p->hit = f == FAULT_SILENT || f == FAULT_LONG || f == FAULT_FLOOD ||
             (f == FAULT_SHORT && request != AIC_DBG_START_APP_REQ) ||
             (f == FAULT_ADDRESS && p->received == 8) ||
             (f == FAULT_STATUS && request == AIC_DBG_MEM_BLOCK_WRITE_REQ);
    if (f == FAULT_SHORT)
        p->received--;
    if (f == FAULT_LONG)
        p->received = 17;
    if (f == FAULT_ADDRESS && p->received == 8)
        p->reply[0] ^= 4;
    if (f == FAULT_FLOOD)
        p->id = 0x7e;
    return 0;
}

static int do_receive(void *context, uint16_t *id, uint8_t *payload,
                      uint16_t capacity, uint16_t *received)
{
    platform *p = context;

    if (p->hit && p->fault == FAULT_SILENT)
        return -7;
    *id = p->id;
    *received = p->received;
    memcpy(payload, p->reply, capacity < 16 ? capacity : 16);
    if (p->fuzz && random32(p) % p->fuzz == 0) {
        uint32_t kind = random32(p) % 4;

        if (kind == 0)
            *received = (uint16_t)random32(p);
        else if (kind == 1)
            *id = (uint16_t)random32(p);
        else
            put32(payload + (kind == 2 ? 4 : 0), random32(p));
    }
    return 0;
}

static void do_delay(void *context, uint32_t milliseconds)
{
    (void)context;
    CHECK(milliseconds && milliseconds <= 100);
}

static int do_image(void *context, const aic_firmware *firmware,
                    const uint8_t **bytes, uint32_t *size,
                    uint8_t sha256[AIC_SHA256_SIZE])
{
    platform *p = context;
    int index = p->images++, bad = index == p->bad_image;

    CHECK(index < AIC_LOAD_IMAGE_MAX && firmware->abi == AIC_ABI_SDIO);
    CHECK(!changes); /* all files before the first change */
    p->allocated[index] = sim_file(firmware->name, size);
    *bytes = p->allocated[index];
    memcpy(sha256, firmware->sha256, AIC_SHA256_SIZE);
    if (bad && p->bad_kind == 0)
        return -2;
    if (bad && p->bad_kind == 1)
        *size -= 1;
    if (bad && p->bad_kind == 2)
        sha256[31] ^= 1;
    if (bad && p->bad_kind == 3)
        *bytes = NULL;
    return 0;
}

static const aic_load_ops ops = { do_send, do_receive, do_delay, do_image };

/* ---- Scenarios --------------------------------------------------------- */

enum { NOT_MCU = 1 << 25, BT = 1 << 26, WORDS = 8 };
typedef struct {
    const char *name;
    uint16_t vendor, product;
    uint32_t revision, flags; /* of the identity word */
    aic_load_status expected;
    int images;
    uint32_t start, type;
    uint32_t words[WORDS][2];
} scenario;

static const scenario scenarios[] = {
    { "8801 U02", 0x5449, 0x145, 3, 0, AIC_LOAD_OK, 5, 0x120000, 1, {{0}} },
    { "8801 U03", 0x5449, 0x145, 7, 0, AIC_LOAD_OK, 5, 0x120000, 1, {{0}} },
    { "8801 U01", 0x5449, 0x145, 1, 0, AIC_LOAD_UNSUPPORTED, 0, 0, 0, {{0}} },
    { "DC", 0xc8a1, 0xc08d, 3, NOT_MCU | BT, AIC_LOAD_OK, 7, 0x120000, 5,
      { { 0x20, 1 } } },
    { "DC H", 0xc8a1, 0xc08d, 0xc3, NOT_MCU | BT, AIC_LOAD_OK, 6, 0x120000, 5,
      { { 0x20, 2 } } },
    { "DW", 0xc8a1, 0xc08d, 7, NOT_MCU, AIC_LOAD_OK, 3, 0x120000, 5,
      { { 0x20, 1 } } },
    { "DW MCU H, host clock", 0xc8a1, 0xc08d, 0xc7, 0, AIC_LOAD_OK, 3,
      0x120000, 5,
      { { 0x20, 2 }, { 0x40500148, 1 }, { 0x40505010, 0x9c301010 } } },
    { "DW, clock set", 0xc8a1, 0xc08d, 3, NOT_MCU, AIC_LOAD_OK, 3, 0x120000, 5,
      { { 0x20, 1 }, { 0x40500148, 1 }, { 0x40505010, 0x7c301010 } } },
    { "DC calibrated", 0xc8a1, 0xc08d, 3, NOT_MCU | BT, AIC_LOAD_OK, 7,
      0x120000, 5,
      { { 0x20, 1 }, { 0x134004, 0x800fffff }, { 0x13400c, 0xff } } },
    { "DC U01", 0xc8a1, 0xc08d, 1, NOT_MCU, AIC_LOAD_UNSUPPORTED, 0, 0, 0,
      { { 0x20, 1 } } },
    { "DC unknown ROM", 0xc8a1, 0xc08d, 3, NOT_MCU, AIC_LOAD_UNSUPPORTED, 0, 0,
      0, { { 0x20, 0 } } },
    { "D80 U02", 0xc8a1, 0x82, 3, 0, AIC_LOAD_OK, 5, 0x120000, 1, {{0}} },
    { "D80 U03", 0xc8a1, 0x82, 7, 0, AIC_LOAD_OK, 5, 0x120000, 1, {{0}} },
    { "D80 H", 0xc8a1, 0x82, 0xc3, 0, AIC_LOAD_OK, 5, 0x120000, 1, {{0}} },
    { "D80 U01", 0xc8a1, 0x82, 1, 0, AIC_LOAD_UNSUPPORTED, 0, 0, 0, {{0}} },
    { "D80N", 0xc8a1, 0x9081, 3, NOT_MCU, AIC_LOAD_OK, 8, 0x120000, 5,
      { { 0x20, 1 } } },
    { "D80LN, initialised", 0xc8a1, 0x9082, 7, NOT_MCU, AIC_LOAD_OK, 8,
      0x120000, 5, { { 0x20, 1 }, { 0x40500184, 3u << 12 } } },
    { "D80WN", 0xc8a1, 0x9083, 3, NOT_MCU, AIC_LOAD_OK, 4, 0x120000, 5,
      { { 0x20, 1 } } },
    { "D40N", 0xc8a1, 0x9084, 0xc3, 0, AIC_LOAD_OK, 8, 0x120000, 5, {{0}} },
    { "D40LN", 0xc8a1, 0x9085, 3, NOT_MCU, AIC_LOAD_OK, 8, 0x120000, 5,
      {{0}} },
    { "D40WN", 0xc8a1, 0x9086, 3, NOT_MCU, AIC_LOAD_OK, 4, 0x120000, 5,
      {{0}} },
    { "D80N U01", 0xc8a1, 0x9081, 1, 0, AIC_LOAD_UNSUPPORTED, 0, 0, 0, {{0}} },
    { "D80X2 U04", 0xc8a1, 0x2082, 0xf, 0, AIC_LOAD_OK, 5, 0x128000, 1,
      {{0}} },
    { "D80X2 U05", 0xc8a1, 0x2082, 0x1f, 0, AIC_LOAD_OK, 5, 0x128000, 1,
      {{0}} },
    { "D80X2 U03", 0xc8a1, 0x2082, 7, 0, AIC_LOAD_UNSUPPORTED, 0, 0, 0,
      {{0}} },
};
enum { SCENARIOS = sizeof(scenarios) / sizeof(scenarios[0]) };

static void setup(const scenario *s)
{
    while (slots_used)
        slots[used[--slots_used]].key = 0;
    changes = 0;
    *slot(0x40500000) = s->revision << 16 | s->flags;
    /* Pointers that the ROMs publish; 0x10178: calibration. */
    for (uint32_t i = 0; i < 7; i++)
        *slot(0x10164 + i * 4) = 0x130000 + (i > 1 ? i - 1 : i) * 0x1000;
    *slot(0x10178) = 0x134000;
    for (int i = 0; i < WORDS && s->words[i][0]; i++)
        *slot(s->words[i][0]) = s->words[i][1];
}

static aic_load_status run(const scenario *s, platform *p, aic_loader *l)
{
    const aic_device_id *id = aic_device_find(AIC_BUS_SDIO, s->vendor,
                                              s->product);
    aic_load_status status;

    CHECK(id && id->stage == AIC_STAGE_ROM);
    p->commands = p->hit = p->images = 0;
    setup(s);
    aic_load_init(l, &ops, p, id);
    status = aic_load(l);
    for (int i = 0; i < p->images; i++)
        free(p->allocated[i]);
    return status;
}

static const platform normal = { .fault_at = -1, .bad_image = -1 };

/* In a process of its own, since the vendor's loader changes its tables. */
static void compare_vendor(const scenario *s)
{
#ifdef AIC_VENDOR_SOURCE
    static change ours[TRACE];
    int count = changes, status;
    pid_t child;

    memcpy(ours, trace, sizeof(ours));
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
    setup(s);
    status = vendor_load(s->vendor, s->product);
    for (int i = 0; i < count || i < changes; i++) {
        if (i >= count || i >= changes ||
            memcmp(&ours[i], &trace[i], sizeof(change)) != 0) {
            fprintf(stderr, "%s: change %d of %d/%d: ours %u %08x %08x %08x,"
                    " vendor %u %08x %08x %08x\n", s->name, i, count, changes,
                    ours[i].kind, ours[i].address, ours[i].a, ours[i].b,
                    trace[i].kind, trace[i].address, trace[i].a, trace[i].b);
            _exit(1);
        }
    }
    CHECK(status == 0);
    _exit(0);
#else
    (void)s;
#endif
}

static void test_scenarios(void)
{
    static aic_loader l;

    for (int i = 0; i < SCENARIOS; i++) {
        const scenario *s = &scenarios[i];
        platform p = normal;
        aic_load_status status = run(s, &p, &l);

        if (status != s->expected)
            fprintf(stderr, "%s: status %d after %d commands, %08x\n",
                    s->name, status, p.commands, l.last_address);
        CHECK(status == s->expected && p.images == s->images);
        CHECK((s->expected == AIC_LOAD_OK) == (changes != 0));
        if (status != AIC_LOAD_OK)
            continue;
        CHECK(trace[changes - 1].kind == SIM_START);
        CHECK(trace[changes - 1].address == s->start);
        CHECK(trace[changes - 1].a == s->type);
        compare_vendor(s);
    }
}

static void test_faults(void)
{
    static aic_loader l;

    for (int i = 0; i < SCENARIOS; i++) {
        const scenario *s = &scenarios[i];
        platform p = normal;
        int commands;

        if (s->expected != AIC_LOAD_OK)
            continue;
        run(s, &p, &l);
        commands = p.commands;
        for (int image = 0; image < s->images; image++) {
            for (int kind = 0; kind < 4; kind++) {
                p = normal;
                p.bad_image = image;
                p.bad_kind = kind;
                CHECK(run(s, &p, &l) == (kind ? AIC_LOAD_FIRMWARE
                                              : AIC_LOAD_BUS));
                CHECK(!changes && !l.committed);
            }
        }
        for (int f = 1; f < FAULTS; f++) {
            /* Every command near both ends, a sample of those between. */
            for (int at = 0; at < commands;
                 at += at < 20 || at > commands - 24 ? 1 : 41) {
                aic_load_status status;

                p = normal;
                p.fault = f;
                p.fault_at = at;
                status = run(s, &p, &l);
                CHECK(p.hit ? status != AIC_LOAD_OK : status == AIC_LOAD_OK);
            }
        }
        for (uint32_t seed = 1; seed <= 60; seed++) {
            p = normal;
            p.fuzz = 1 + seed * 7 % 200;
            p.seed = seed;
            run(s, &p, &l);
        }
    }
}

static void test_tables(void)
{
    const aic_device_id *id;
    size_t count = 0;

    for (; (id = aic_sdio_device_get(count)) != NULL; count++) {
        CHECK(id->bus == AIC_BUS_SDIO && aic_device_abi(id) == AIC_ABI_SDIO);
        CHECK(aic_device_find(AIC_BUS_SDIO, id->vendor, id->product) == id);
        CHECK(!aic_device_find(AIC_BUS_USB, id->vendor, id->product));
        CHECK(aic_chip_get(id->chip));
    }
    CHECK(count == 10);
    CHECK(!aic_firmware_get(AIC_FIRMWARE_SDIO_END));
    CHECK(!aic_firmware_get(AIC_FIRMWARE_SDIO_FIRST - 1));
    for (uint32_t i = 0; i < FILES; i++) {
        const aic_firmware *f = aic_firmware_get(AIC_FIRMWARE_SDIO_FIRST + i);

        CHECK(f && f->abi == AIC_ABI_SDIO && f->size);
        CHECK(strlen(f->name) < AIC_FIRMWARE_NAME_MAX);
    }
}

int main(int argc, char **argv)
{
    static const char *chips[] = { "8800", "DCDW", "DLN", "D80", "D80N",
                                   "D80X2" };

    if (argc > 1 && !strcmp(argv[1], "-l")) {
        for (uint32_t i = 0; i < FILES; i++) {
            const aic_firmware *f = aic_firmware_get(
                AIC_FIRMWARE_SDIO_FIRST + i);

            printf("%s,%u,", f->name, f->size);
            for (int k = 0; k < AIC_SHA256_SIZE; k++)
                printf("%02x", f->sha256[k]);
            printf(",%s,SDIO\n", chips[f->chip]);
        }
        return 0;
    }
    test_tables();
    if (argc > 1)
        read_files(argv[1]);
    else
        make_files();
    test_scenarios();
    test_faults();
    printf("sdio loader: %ld checks passed (%s)\n", checks,
           argc > 1 ? "real firmware, compared with the vendor's loader"
                    : "synthetic firmware");
    return 0;
}

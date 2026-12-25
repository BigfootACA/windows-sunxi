/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test of chip/. usage: test_chip [-l | -i | firmware-list]
 *
 * Without an argument the firmware files are synthetic: right names and sizes,
 * and the few fields that the loader looks at. The list, from test_chip.sh,
 * names real files with their hashes.
 */
#ifdef AIC_VENDOR_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "test_chip.h"
#include "../chip/aic_dcdw.h"
#include "../chip/aic_load.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
#define CHECK(condition)                                                 \
    do {                                                                 \
        checks++;                                                        \
        if (!(condition)) {                                              \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__,           \
                    #condition);                                         \
            exit(1);                                                     \
        }                                                                \
    } while (0)

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ---- Simulated chip ---------------------------------------------------- */

enum { RAM = 1 << 22, PAGE = 1 << 12, REGISTERS = 256, TRACE_MAX = 4096 };
typedef struct { uint32_t address, value; } word;
typedef struct { uint32_t kind, address, a, b; } change;

static uint8_t ram[RAM];
static uint8_t dirty[RAM / PAGE];
static word registers[REGISTERS]; /* everything above the RAM */
static int register_count;
static change trace[TRACE_MAX];
static int changes;
static int hashing; /* record what the blocks contain */
/* A register that takes a few reads to get ready. */
static struct { uint32_t address, value; int reads; } later;

static uint32_t peek(uint32_t address)
{
    if (address <= RAM - 4)
        return get32(ram + address);
    for (int i = 0; i < register_count; i++) {
        if (registers[i].address == address)
            return registers[i].value;
    }
    return 0;
}

static void poke(uint32_t address, uint32_t value)
{
    int i = 0;

    if (address <= RAM - 4) {
        dirty[address / PAGE] = 1;
        put32(ram + address, value);
        return;
    }
    while (i < register_count && registers[i].address != address)
        i++;
    CHECK(i < REGISTERS);
    if (i == register_count)
        register_count++;
    registers[i] = (word){ address, value };
}

static void sim_reset(void)
{
    for (int i = 0; i < RAM / PAGE; i++) {
        if (dirty[i])
            memset(ram + i * PAGE, 0, PAGE);
    }
    memset(dirty, 0, sizeof(dirty));
    register_count = 0;
    changes = 0;
    memset(&later, 0, sizeof(later));
}

static void record(uint32_t kind, uint32_t address, uint32_t a, uint32_t b)
{
    CHECK(changes < TRACE_MAX);
    CHECK(!(address & 3) || kind == SIM_START);
    trace[changes++] = (change){ kind, address, a, b };
}

uint32_t sim_read(uint32_t address)
{
    if (later.reads && address == later.address && !--later.reads)
        poke(address, later.value);
    return peek(address);
}

void sim_write(uint32_t address, uint32_t value)
{
    record(SIM_WRITE, address, value, 0);
    poke(address, value);
}

void sim_mask(uint32_t address, uint32_t mask, uint32_t value)
{
    record(SIM_MASK, address, mask, value);
    poke(address, (peek(address) & ~mask) | (value & mask));
}

void sim_block(uint32_t address, const uint8_t *bytes, uint32_t size)
{
    uint32_t hash = 2166136261u;

    CHECK(size && size <= PAGE);
    for (uint32_t i = 0; hashing && i < size; i++)
        hash = (hash ^ bytes[i]) * 16777619u;
    record(SIM_BLOCK, address, size, hash);
    if (address < RAM && size <= RAM - address) {
        dirty[address / PAGE] = dirty[(address + size - 1) / PAGE] = 1;
        memcpy(ram + address, bytes, size);
    }
}
void sim_start(uint32_t address, uint32_t type)
{
    record(SIM_START, address, type, 0);
}

/* ---- Firmware files ---------------------------------------------------- */

typedef struct {
    const char *name;
    uint8_t *bytes;
    uint32_t size;
    uint8_t sha256[AIC_SHA256_SIZE];
} file;
static file files[AIC_FIRMWARE_COUNT];

uint8_t *sim_file(const char *name, uint32_t *size)
{
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        if (strcmp(files[i].name, name) == 0) {
            /* Exact size, so that a read past the end is caught. */
            uint8_t *copy = malloc(files[i].size);

            CHECK(copy);
            memcpy(copy, files[i].bytes, files[i].size);
            *size = files[i].size;
            return copy;
        }
    }
    return NULL;
}

static uint8_t *section(uint8_t *at, uint32_t type, uint32_t count)
{
    memset(at, 0, 24 + count * 8);
    put32(at + 16, type);
    put32(at + 20, count);
    return at + 24;
}

/* A Bluetooth patch table that fills the file exactly. */
static void make_table(aic_firmware_id id, uint32_t ram, uint32_t adid,
                       uint32_t patch, const uint32_t *extension,
                       uint32_t extensions)
{
    uint8_t *end = files[id].bytes + files[id].size;
    uint8_t *at = files[id].bytes;
    uint32_t rest;

    memset(at, 0, 16);
    memcpy(at, "AICBT_PT_TAG", 12);
    at += 16;
    if (adid) {
        uint32_t count = extensions ? 5 + extensions : 4;

        at = section(at, 0, count);
        for (uint32_t i = 0; i < 4; i++, at += 8)
            put32(at, ram + i * 4);
        put32(at - 28, adid);
        put32(at - 20, patch);
        if (extensions) {
            put32(at + 4, extensions);
            at += 8;
            for (uint32_t i = 0; i < extensions; i++, at += 8) {
                put32(at, i);
                put32(at + 4, extension[i]);
            }
        }
    }
    at = section(at, 3, 9);
    for (uint32_t i = 0; i < 9; i++, at += 8)
        put32(at, ram + 0x100 + i * 4);
    at = section(at, 4, 1);
    put32(at, 0x40500000);
    at += 8;
    at = section(at, 1000, 0);
    at = section(at, 6, 2);
    memcpy(at, "version string", 15);
    at += 16;
    rest = (uint32_t)(end - at);
    CHECK(rest >= 32 && rest % 8 == 0);
    rest = (rest - 24) / 8;
    at = section(at, 1, rest);
    for (uint32_t i = 0; i < rest; i++, at += 8) {
        put32(at, ram + 0x200 + i * 4);
        put32(at + 4, i * 0x01010101);
    }
    CHECK(at == end);
}

static void make_pairs(aic_firmware_id id, uint32_t offset, uint32_t count)
{
    uint8_t *at = files[id].bytes + offset;

    memset(at, 0, files[id].size - offset);
    for (uint32_t i = 0; i < count; i++, at += 8) {
        put32(at, 0x00110000 + i * 4);
        put32(at + 4, 0x00180001 + i * 16);
    }
}

static void make_files(void)
{
    static const uint32_t d80[] = { 0x20b43c };
    static const uint32_t x2[] = { 0x4061d000, 0x00120000 };
    uint8_t *p;

    for (uint32_t i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        const aic_firmware *f = aic_firmware_get(i);

        files[i].name = f->name;
        files[i].size = f->size;
        files[i].bytes = malloc(f->size);
        CHECK(files[i].bytes);
        memcpy(files[i].sha256, f->sha256, AIC_SHA256_SIZE);
        for (uint32_t k = 0; k < f->size; k++)
            files[i].bytes[k] = (uint8_t)(k * 7 + i);
    }
    put32(files[AIC_FIRMWARE_8800_FMAC].bytes + 0x180, 0x171974);
    for (int i = AIC_FIRMWARE_D80_FMAC; i <= AIC_FIRMWARE_D80_H_FMAC; i++) {
        p = files[i].bytes;
        put32(p + 0x1c, 0x06090101);
        put32(p + 0x198, 0x177158);
        put32(p + 0x1a0, 0x177c00);
        put32(p + 0x1a4, 0x17d318);
    }
    p = files[AIC_FIRMWARE_D80X2_FMAC].bytes;
    put32(p + 0x1a8, 0x194acc);
    put32(p + 0x1b0, 0x196000);
    put32(p + 0x1b4, 0x19b714);
    make_table(AIC_FIRMWARE_8800_TABLE, 0x160000, 0, 0, NULL, 0);
    make_table(AIC_FIRMWARE_8800_U03_TABLE, 0x160000, 0, 0, NULL, 0);
    make_table(AIC_FIRMWARE_D80_TABLE, 0x1e8000, 0x201940, 0x1e0000, d80, 1);
    make_table(AIC_FIRMWARE_D80X2_U03_TABLE, 0x300000, 0x3018f8, 0x30b494,
               NULL, 0);
    make_table(AIC_FIRMWARE_D80X2_U05_TABLE, 0x300000, 0x3018f8, 0x30b490,
               x2, 2);
    for (int i = 0; i < 2; i++) {
        aic_firmware_id id = i ? AIC_FIRMWARE_DCDW_H_TABLE
                               : AIC_FIRMWARE_DCDW_TABLE;

        put32(files[id].bytes, 0x00187f00);
        make_pairs(id, 128, (files[id].size - 128) / 8);
    }
    make_pairs(AIC_FIRMWARE_D80N_TABLE, 0, 26);
}

/* Lines of "sha256 path", in the order of aic_firmware_id. */
static void read_files(const char *list)
{
    FILE *in = fopen(list, "r");
    char hash[65], path[1024];

    CHECK(in);
    for (uint32_t i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        const aic_firmware *f = aic_firmware_get(i);
        FILE *image;

        CHECK(fscanf(in, "%64s %1023s", hash, path) == 2);
        files[i].name = f->name;
        files[i].size = f->size;
        files[i].bytes = malloc(f->size + 1);
        CHECK(files[i].bytes && (image = fopen(path, "rb")));
        CHECK(fread(files[i].bytes, 1, f->size + 1, image) == f->size);
        fclose(image);
        for (int k = 0; k < AIC_SHA256_SIZE; k++) {
            unsigned byte;

            CHECK(sscanf(hash + k * 2, "%2x", &byte) == 1);
            files[i].sha256[k] = (uint8_t)byte;
        }
        CHECK(memcmp(files[i].sha256, f->sha256, AIC_SHA256_SIZE) == 0);
    }
    fclose(in);
}

/* ---- Platform callbacks ------------------------------------------------ */

typedef enum {
    FAULT_NONE, FAULT_BUS, FAULT_SHORT, FAULT_LONG, FAULT_ADDRESS,
    FAULT_VALUE, FAULT_STATUS, FAULT_SILENT, FAULT_FLOOD, FAULT_COUNT
} fault;

typedef enum {
    IMAGE_GOOD, IMAGE_MISSING, IMAGE_NULL, IMAGE_SIZE, IMAGE_HASH,
    IMAGE_COUNT
} image_fault;

typedef struct {
    const aic_device_id *usb;
    int commands;      /* messages so far */
    int fault_at;      /* message number, or -1 */
    fault fault;
    int hit;           /* the fault applied to that message */
    int altered;       /* a register read back differently: no failure */
    int bad_image;     /* image number, or -1 */
    image_fault image_fault;
    aic_firmware_id replaced; /* with replacement, unless it is NULL */
    const uint8_t *replacement;
    uint32_t replacement_size;
    int images, delays;
    int noise;         /* other messages before each answer */
    uint32_t fuzz;     /* damage one answer in so many; 0: none */
    uint32_t seed;
    int hit_fuzz;
    /* The answer that the loader has not taken yet. */
    int waiting, others;
    uint16_t confirm, received;
    uint8_t reply[AIC_LOAD_REPLY_MAX];
    int changes_at_last_image;
    uint8_t *allocated[AIC_LOAD_IMAGE_MAX];
} platform;

static int do_exchange(void *context, uint16_t request,
                       const uint8_t *payload, uint16_t length,
                       uint16_t confirm, uint8_t *reply, uint16_t capacity,
                       uint16_t *received)
{
    platform *p = context;
    uint32_t block = p->usb->stage == AIC_STAGE_BOOT ? 1024 : 512;
    uint32_t address = get32(payload), size = 8;
    fault f = p->commands++ == p->fault_at ? p->fault : FAULT_NONE;

    CHECK(capacity >= 8);
    CHECK(!p->hit); /* nothing may follow a failure */
    if (f == FAULT_BUS) {
        p->hit = 1;
        return -5;
    }
    switch (request) {
    case AIC_DBG_MEM_READ_REQ:
        CHECK(length == 4 && confirm == AIC_DBG_MEM_READ_CFM);
        put32(reply + 4, sim_read(address));
        break;
    case AIC_DBG_MEM_WRITE_REQ:
        CHECK(length == 8 && confirm == AIC_DBG_MEM_WRITE_CFM);
        sim_write(address, get32(payload + 4));
        put32(reply + 4, get32(payload + 4));
        break;
    case AIC_DBG_MEM_MASK_WRITE_REQ:
        CHECK(length == 12 && confirm == AIC_DBG_MEM_MASK_WRITE_CFM);
        sim_mask(address, get32(payload + 4), get32(payload + 8));
        put32(reply + 4, sim_read(address));
        break;
    case AIC_DBG_MEM_BLOCK_WRITE_REQ: {
        uint32_t count = get32(payload + 4);

        CHECK(length == 8 + block && confirm == AIC_DBG_MEM_BLOCK_WRITE_CFM);
        CHECK(count && count <= block);
        for (uint32_t i = count; i < block; i++)
            CHECK(payload[8 + i] == 0);
        sim_block(address, payload + 8, count);
        size = 4;
        break;
    }
    case AIC_DBG_START_APP_REQ:
        CHECK(length == 8);
        CHECK(confirm == (p->usb->stage == AIC_STAGE_BOOT
                              ? 0 : AIC_DBG_START_APP_CFM));
        sim_start(address, get32(payload + 4));
        size = confirm ? 4 : 0;
        break;
    default:
        CHECK(!"unknown request");
    }
    if (size == 8)
        put32(reply, address);
    else
        put32(reply, 0);
    *received = (uint16_t)size;
    if (f == FAULT_SHORT && size && request != AIC_DBG_START_APP_REQ) {
        *received = (uint16_t)(size - 1);
        p->hit = 1;
    } else if (f == FAULT_LONG && confirm) {
        *received = (uint16_t)(capacity + 1);
        p->hit = 1;
    } else if (f == FAULT_ADDRESS && size == 8) {
        put32(reply, address ^ 4);
        p->hit = 1;
    } else if (f == FAULT_VALUE && request == AIC_DBG_MEM_WRITE_REQ) {
        put32(reply + 4, get32(reply + 4) ^ 1);
        if (address < 0x40000000)
            p->hit = 1;
        else
            p->altered = 1;
    } else if (f == FAULT_STATUS && request == AIC_DBG_MEM_BLOCK_WRITE_REQ) {
        put32(reply, 1);
        p->hit = 1;
    }
    return 0;
}

/* The chip's answers wait in p->reply until the loader asks for them. */
static int do_send(void *context, uint16_t request, const uint8_t *payload,
                   uint16_t length)
{
    platform *p = context;
    int status;

    CHECK(!p->waiting); /* it must have taken the previous answer */
    p->confirm = request == AIC_DBG_START_APP_REQ &&
                 p->usb->stage == AIC_STAGE_BOOT ? 0 : request + 1u;
    status = do_exchange(p, request, payload, length, p->confirm, p->reply,
                         sizeof(p->reply), &p->received);
    p->waiting = p->confirm != 0;
    p->others = p->noise;
    return status;
}

static uint32_t random32(platform *p)
{
    p->seed = p->seed * 1664525u + 1013904223u;
    return p->seed >> 8 ^ p->seed << 11;
}

static int do_receive(void *context, uint16_t *id, uint8_t *payload,
                      uint16_t capacity, uint16_t *received)
{
    platform *p = context;

    CHECK(p->waiting && capacity == sizeof(p->reply));
    if (p->fault == FAULT_SILENT && p->commands - 1 == p->fault_at) {
        p->hit = 1;
        p->waiting = 0;
        return -7;
    }
    if (p->fault == FAULT_FLOOD && p->commands - 1 == p->fault_at) {
        p->hit = 1;
        p->others++;
    }
    if (p->others) {
        p->others--;
        *id = 0x7e;
        *received = 40; /* longer than the buffer */
        memset(payload, 0xee, capacity);
        return 0;
    }
    p->waiting = 0;
    *id = p->confirm;
    *received = p->received;
    memcpy(payload, p->reply, capacity);
    if (p->fuzz && random32(p) % p->fuzz == 0) {
        uint32_t kind = random32(p) % 6;

        p->hit_fuzz++;
        if (kind == 0) {
            *received = (uint16_t)random32(p);
        } else if (kind == 1) {
            *received = (uint16_t)(random32(p) % 17);
        } else if (kind == 2) {
            *id = (uint16_t)random32(p);
            p->waiting = 1;
        } else if (kind == 3) { /* the wrong value */
            put32(payload + 4, random32(p));
        } else if (kind == 4) {
            put32(payload + 4, get32(payload + 4) ^ 1u << random32(p) % 32);
        } else {
            for (int i = 0; i < capacity; i++)
                payload[i] = (uint8_t)random32(p);
        }
    }
    return 0;
}

static int do_image(void *context, const aic_firmware *firmware,
                    const uint8_t **bytes, uint32_t *size,
                    uint8_t sha256[AIC_SHA256_SIZE])
{
    platform *p = context;
    int index = p->images++;
    file *f = NULL;

    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        if (aic_firmware_get((uint32_t)i) == firmware)
            f = &files[i];
    }
    CHECK(f && index < AIC_LOAD_IMAGE_MAX);
    p->changes_at_last_image = changes;
    *size = f->size;
    memcpy(sha256, f->sha256, AIC_SHA256_SIZE);
    if (p->replacement && firmware == aic_firmware_get(p->replaced)) {
        p->allocated[index] = malloc(p->replacement_size);
        CHECK(p->allocated[index]);
        memcpy(p->allocated[index], p->replacement, p->replacement_size);
    } else {
        p->allocated[index] = sim_file(f->name, size);
    }
    *bytes = p->allocated[index];
    if (index == p->bad_image) {
        if (p->image_fault == IMAGE_MISSING)
            return -2;
        if (p->image_fault == IMAGE_NULL)
            *bytes = NULL;
        if (p->image_fault == IMAGE_SIZE)
            *size -= 1;
        if (p->image_fault == IMAGE_HASH)
            sha256[31] ^= 1;
    }
    return 0;
}

static void do_delay(void *context, uint32_t milliseconds)
{
    platform *p = context;

    CHECK(milliseconds && milliseconds <= 100);
    p->delays++;
}

static const aic_load_ops ops = {
    do_send, do_receive, do_delay, do_image
};

/* ---- Scenarios --------------------------------------------------------- */

typedef struct {
    const char *name;
    uint16_t vendor, product;
    aic_load_status expected;
    int images;
    uint32_t started, start_type; /* the last start; 0: none */
    word words[12];
} scenario;

#define ID(id) { 0x40500000, (uint32_t)(id) << 16 | 1u << 25 }
#define ID_MCU(id) { 0x40500000, (uint32_t)(id) << 16 }
/* Pointers that the ROM of the AIC8800DC publishes; 0x10178: calibration. */
#define DC_ROM { 0x10164, 0x130000 }, { 0x1016c, 0x131000 }, \
    { 0x10170, 0x132000 }, { 0x10174, 0x133000 }, { 0x10178, 0x134000 }

static const scenario scenarios[] = {
    { "8800 U02", 0xa69c, 0x8800, AIC_LOAD_OK, 4, 0x110000, 1, { ID(3) } },
    { "8800 U03", 0xa69c, 0x8800, AIC_LOAD_OK, 4, 0x110000, 1, { ID(7) } },
    { "8800 U04", 0xa69c, 0x8800, AIC_LOAD_OK, 4, 0x110000, 1,
      { ID(7), { 4, 0x200 } } },
    { "8800 unknown", 0xa69c, 0x8800, AIC_LOAD_UNSUPPORTED, 0, 0, 0,
      { ID(1) } },
    { "8801 U03", 0xa69c, 0x8801, AIC_LOAD_OK, 0, 0, 0, { ID(7) } },
    { "8801 U04", 0xa69c, 0x8801, AIC_LOAD_OK, 0, 0, 0,
      { ID(7), { 4, 0x200 } } },
    { "D80 U02", 0xa69c, 0x8d80, AIC_LOAD_OK, 5, 0x120000, 1, { ID(3) } },
    { "D80 U03", 0xa69c, 0x8d80, AIC_LOAD_OK, 5, 0x120000, 1, { ID(7) } },
    { "D40", 0xa69c, 0x8d40, AIC_LOAD_OK, 5, 0x120000, 1, { ID(3) } },
    { "D80 H", 0xa69c, 0x8d80, AIC_LOAD_OK, 5, 0x120000, 1, { ID(0xc3) } },
    { "D80 U01", 0xa69c, 0x8d80, AIC_LOAD_UNSUPPORTED, 0, 0, 0, { ID(1) } },
    { "D81", 0xa69c, 0x8d81, AIC_LOAD_OK, 0, 0, 0, { ID(3) } },
    { "D80X2 U03", 0x368b, 0x8d90, AIC_LOAD_OK, 4, 0x128000, 1,
      { ID(7), { 0x40500004, 1u << 17 } } },
    { "D80X2 U05", 0x368b, 0x8d90, AIC_LOAD_OK, 6, 0x128000, 1,
      { ID(0x1f), { 0x40500004, 1u << 17 } } },
    { "D40X2 U05 MCU", 0x368b, 0x8d92, AIC_LOAD_OK, 6, 0x128000, 1,
      { ID(0x1f), { 0x40506004, 0x00040001 } } },
    { "D80X2 MCU, on", 0x368b, 0x8d90, AIC_LOAD_OK, 4, 0x128000, 1,
      { ID(0xf), { 0x40506030, 4 } } },
    { "D80X2 U02", 0x368b, 0x8d90, AIC_LOAD_UNSUPPORTED, 0, 0, 0,
      { ID(3) } },
    { "DC U02", 0xa69c, 0x88dc, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID(3), { 0x20, 1 }, DC_ROM, { 0x40200024, 0x119 } } },
    { "DW H, host clock", 0xa69c, 0x88dd, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID(0xc3), { 0x20, 2 }, DC_ROM, { 0x40500148, 1 },
        { 0x40505010, 0x9c301010 } } },
    { "DW H, clock set", 0xa69c, 0x88dd, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID(0xc3), { 0x20, 2 }, DC_ROM, { 0x40500148, 1 },
        { 0x40505010, 0x7c301010 } } },
    { "DC calibrated", 0xa69c, 0x88de, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID(3), { 0x20, 1 }, DC_ROM, { 0x134004, 0x800fffff },
        { 0x13400c, 0xff } } },
    { "DC calibrated earlier", 0xa69c, 0x88dc, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID(3), { 0x20, 1 }, DC_ROM, { 0x1220f0, 0x10 } } },
    { "DC MCU 0x16", 0xa69c, 0x88dc, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID_MCU(3), { 0x20, 1 }, DC_ROM, { 0x40100020, 0x30 },
        { 0x40038030, 0x16 }, { 0x043fe004, 0x80 } } },
    { "DC MCU 0x18", 0xa69c, 0x88dc, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID_MCU(3), { 0x20, 1 }, DC_ROM, { 0x40038030, 0x18 },
        { 0x047fe004, 0x80 } } },
    { "DC MCU, not calibrated", 0xa69c, 0x88dc, AIC_LOAD_OK, 3, 0x150000, 5,
      { ID_MCU(3), { 0x20, 1 }, DC_ROM } },
    { "DC U01", 0xa69c, 0x88dc, AIC_LOAD_UNSUPPORTED, 0, 0, 0,
      { ID(3), { 0x20, 0 }, DC_ROM } },
    { "DC without pointers", 0xa69c, 0x88dc, AIC_LOAD_PROTOCOL, 3, 0, 0,
      { ID(3), { 0x20, 1 } } },
    { "DLN", 0x368b, 0x8871, AIC_LOAD_OK, 1, 0x150000, 5,
      { ID(3), { 0x8164, 0x118000 } } },
    { "DLN without pointer", 0x368b, 0x8870, AIC_LOAD_PROTOCOL, 1, 0, 0,
      { ID(3) } },
    { "D80N", 0x368b, 0x8d45, AIC_LOAD_OK, 4, 0x150000, 5, { ID(3) } },
    { "D40WN, initialised", 0x368b, 0x8d4a, AIC_LOAD_OK, 4, 0x150000, 5,
      { ID(3), { 0x40500184, 3u << 12 } } },
};

/* Bring the chip into the state of the scenario. */
static void setup(const scenario *s)
{
    sim_reset();
    for (size_t i = 0; i < 12 && s->words[i].address; i++)
        poke(s->words[i].address, s->words[i].value);
    if (strstr(s->name, "U05 MCU")) {
        later.address = 0x40506030;
        later.value = 4;
        later.reads = 5;
    }
}

static uint8_t wake; /* for aic_loader */
static aic_load_status run(const scenario *s, platform *p, aic_loader *l)
{
    aic_load_status status;

    p->usb = aic_device_find(AIC_BUS_USB, s->vendor, s->product);
    CHECK(p->usb);
    p->waiting = p->others = p->hit_fuzz = 0;
    p->commands = p->hit = p->altered = p->images = p->delays = 0;
    aic_load_init(l, &ops, p, p->usb);
    l->wake = wake;
    status = aic_load(l);
    for (int i = 0; i < p->images; i++)
        free(p->allocated[i]);
    return status;
}

static const platform normal = { .fault_at = -1, .bad_image = -1 };

/* In a process of its own: the vendor's loader modifies its own tables. */
static int compare_vendor(const scenario *s)
{
#ifdef AIC_VENDOR_SOURCE
    static change ours[TRACE_MAX];
    const aic_device_id *usb = aic_device_find(AIC_BUS_USB, s->vendor, s->product);
    int count = changes, status;
    pid_t child;

    memcpy(ours, trace, sizeof(ours));
    fflush(stdout);
    child = fork();
    CHECK(child >= 0);
    if (child) {
        CHECK(waitpid(child, &status, 0) == child && status == 0);
        checks += count;
        return 1;
    }
    setup(s);
    status = usb->stage == AIC_STAGE_BOOT ? vendor_boot(usb->chip)
                                          : vendor_rom(s->product);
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
    return 0;
#endif
}

static void test_scenarios(void)
{
    static aic_loader l;
    int compared = 0;

    hashing = 1;

    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        const scenario *s = &scenarios[i];
        platform p = normal;
        int x2, last;

        setup(s);
        if (run(s, &p, &l) != s->expected) {
            fprintf(stderr, "%s: request %x address %x\n", s->name,
                    l.last_request, l.last_address);
            CHECK(!"unexpected status");
        }
        CHECK(p.images == s->images && l.register_mismatches == 0);
        /* No file is looked for after the chip was changed. The D80X2 needs
         * two harmless writes before it can be read. */
        x2 = p.usb->chip == AIC_CHIP_D80X2 && p.usb->stage == AIC_STAGE_BOOT;
        CHECK(p.changes_at_last_image <= (x2 ? 2 : 0));
        if (s->expected == AIC_LOAD_UNSUPPORTED)
            CHECK(!l.committed && changes == (x2 ? 2 : 0));
        last = changes ? changes - 1 : 0;
        if (s->started)
            CHECK(l.committed && trace[last].kind == SIM_START &&
                  trace[last].address == s->started &&
                  trace[last].a == s->start_type);
        else
            CHECK(!changes || trace[last].kind != SIM_START);
        if (s->expected == AIC_LOAD_OK)
            compared += compare_vendor(s);
    }
    hashing = 0;
    if (compared)
        printf("%d sequences equal the vendor's\n", compared);
}

/* Break one message at a time: the loader must stop there and say so. */
static void test_faults(void)
{
    static const aic_load_status expected[FAULT_COUNT] = {
        AIC_LOAD_OK, AIC_LOAD_BUS, AIC_LOAD_PROTOCOL, AIC_LOAD_PROTOCOL,
        AIC_LOAD_ECHO, AIC_LOAD_ECHO, AIC_LOAD_REFUSED, AIC_LOAD_BUS,
        AIC_LOAD_PROTOCOL
    };
    static aic_loader l;
    int hits[FAULT_COUNT] = { 0 };

    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        const scenario *s = &scenarios[i];
        platform p = normal;
        int total;

        if (s->expected != AIC_LOAD_OK)
            continue;
        setup(s);
        run(s, &p, &l);
        total = p.commands;
        for (int at = 0; at < total;
             at += at < 40 || at > total - 40 ? 1 : 41) {
            for (int f = 1; f < FAULT_COUNT; f++) {
                aic_load_status status;

                p.fault_at = at;
                p.fault = (fault)f;
                setup(s);
                status = run(s, &p, &l);
                if (p.hit) {
                    CHECK(status == expected[f] && p.commands == at + 1);
                    CHECK(f != FAULT_BUS || l.callback_status == -5);
                    hits[f]++;
                } else {
                    CHECK(status == AIC_LOAD_OK && p.commands == total);
                    CHECK(l.register_mismatches == (uint32_t)p.altered);
                }
            }
        }
    }
    for (int f = 1; f < FAULT_COUNT; f++)
        CHECK(hits[f] > 0);
}

/* The setting for wake-on-WLAN: one entry more in the list, which has to be the
 * vendor's with CONFIG_WOWLAN, and only on the AIC8800D80. */
static void test_wake(int vendor)
{
    static aic_loader l;
    int compared = 0;

    hashing = 1;
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        const scenario *s = &scenarios[i];
        platform p = normal;
        int before, found = 0;

        if (s->expected != AIC_LOAD_OK)
            continue;
        setup(s);
        CHECK(run(s, &p, &l) == AIC_LOAD_OK);
        before = changes;
        wake = 1;
        setup(s);
        CHECK(run(s, &p, &l) == AIC_LOAD_OK);
        wake = 0;
        for (int k = 1; k < changes; k++)
            found += trace[k - 1].a == peek(0x120198) + 0x19c &&
                     trace[k].a == 0x01000000;
        CHECK(found == (s->started == 0x120000) && changes == before + 2 * found);
        if (vendor && found)
            compared += compare_vendor(s);
    }
    hashing = 0;
    if (vendor)
        printf("%d sequences for wake-on-WLAN equal the vendor's\n", compared);
}
static void test_images(void)
{
    static aic_loader l;

    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        const scenario *s = &scenarios[i];

        for (int k = 0; s->expected == AIC_LOAD_OK && k < s->images; k++) {
            for (int f = 1; f < IMAGE_COUNT; f++) {
                platform p = normal;
                aic_load_status status;

                p.bad_image = k;
                p.image_fault = (image_fault)f;
                setup(s);
                status = run(s, &p, &l);
                CHECK(status == (f == IMAGE_MISSING ? AIC_LOAD_BUS
                                                    : AIC_LOAD_FIRMWARE));
                CHECK(!l.committed && p.images == k + 1);
            }
        }
    }
}

static const scenario *by_name(const char *name)
{
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        if (strcmp(scenarios[i].name, name) == 0)
            return &scenarios[i];
    }
    CHECK(!"no such scenario");
    return NULL;
}

/*
 * Tables with damaged contents. In the driver the hash keeps them out; the
 * parser must still neither read past the end nor write outside the memory
 * that the chip's table may touch.
 */
static void test_tables(void)
{
    static const struct {
        const char *scenario;
        aic_firmware_id table;
    } cases[] = {
        { "8800 U02", AIC_FIRMWARE_8800_TABLE },
        { "D80 U02", AIC_FIRMWARE_D80_TABLE },
        { "D80X2 U05", AIC_FIRMWARE_D80X2_U05_TABLE },
        { "DC U02", AIC_FIRMWARE_DCDW_TABLE },
        { "D80N", AIC_FIRMWARE_D80N_TABLE },
    };
    static aic_loader l;
    uint32_t seed = 1;
    int refused = 0, accepted = 0;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const scenario *s = by_name(cases[i].scenario);
        const file *f = &files[cases[i].table];
        uint8_t *copy = malloc(f->size);

        CHECK(copy);
        for (int round = 0; round < 400; round++) {
            platform p = normal;
            aic_load_status status;

            memcpy(copy, f->bytes, f->size);
            for (int n = 0; n < 1 + round % 3; n++) {
                static const uint32_t values[] = {
                    0, 1, 2, 3, 5, 6, 0xff, 1000, 0x7fffffff, 0x80000000,
                    0xffffffff, 0x20000000, 0x1ffffffe, 0x1fffffff
                };
                uint32_t at;

                seed = seed * 1664525u + 1013904223u;
                at = (seed >> 8) % (round & 1 ? 200 : f->size) & ~3u;
                seed = seed * 1664525u + 1013904223u;
                put32(copy + at, round & 2 ? seed
                                           : values[(seed >> 8) % 14]);
            }
            p.replaced = cases[i].table;
            p.replacement = copy;
            p.replacement_size = f->size;
            setup(s);
            status = run(s, &p, &l);
            CHECK(status == AIC_LOAD_OK || status == AIC_LOAD_FIRMWARE);
            if (status == AIC_LOAD_FIRMWARE) {
                CHECK(!l.committed);
                refused++;
            } else {
                accepted++;
            }
            for (int k = 0; k < changes; k++)
                CHECK(trace[k].address < 0x50020000 ||
                      trace[k].address >> 16 == 0x7000);
        }
        free(copy);
    }
    CHECK(refused > 100 && accepted > 100); /* the test tests something */
}

/* The image in the chip's memory must be the verified one. */
static void test_read_back(void)
{
    static aic_loader l;
    const scenario *s = by_name("D80 U02");
    const file *f = &files[AIC_FIRMWARE_D80_FMAC];
    uint8_t *copy = malloc(f->size);
    platform p = normal;

    CHECK(copy);
    memcpy(copy, f->bytes, f->size);
    put32(copy + 0x1c, 0x06090100); /* too old */
    p.replaced = AIC_FIRMWARE_D80_FMAC;
    p.replacement = copy;
    p.replacement_size = f->size;
    setup(s);
    CHECK(run(s, &p, &l) == AIC_LOAD_FIRMWARE);
    free(copy);

    /* Something else changes the word before it is read. */
    p = normal;
    setup(s);
    later.address = 0x120198;
    later.value = 0x12345678;
    later.reads = 1;
    CHECK(run(s, &p, &l) == AIC_LOAD_ECHO && l.last_address == 0x120198);
}

static void test_waits(void)
{
    static aic_loader l;
    static const word begun = { 0x40500184, 1u << 12 };
    const scenario *s = by_name("D80N");
    platform p = normal;

    setup(s);
    poke(begun.address, begun.value);
    CHECK(run(s, &p, &l) == AIC_LOAD_TIMEOUT && p.delays == 200);

    setup(s);
    poke(begun.address, begun.value);
    later.address = begun.address;
    later.value = 3u << 12;
    later.reads = 20;
    CHECK(run(s, &p, &l) == AIC_LOAD_OK && p.delays == 19);

    s = by_name("D80X2 U03");
    setup(s);
    poke(0x40500004, 0); /* MCU variant that never powers on */
    CHECK(run(s, &p, &l) == AIC_LOAD_TIMEOUT && p.delays == 21);
}

/*
 * Answers damaged at random. The loader has to end, and to write only where
 * a chip has memory or registers, whatever the chip says. That it stays
 * within its own memory is the sanitizers' business.
 */
static void test_fuzz(void)
{
    static const uint32_t rates[] = { 2, 10, 60, 400 };
    static aic_loader l;
    int results[AIC_LOAD_TIMEOUT + 1] = { 0 };

    for (uint32_t round = 0; round < 6000; round++) {
        const scenario *s = &scenarios[round % (sizeof(scenarios) /
                                                sizeof(scenarios[0]))];
        platform p = normal;
        aic_load_status status;

        p.fuzz = rates[round / 64 % 4];
        p.seed = round + 1;
        setup(s);
        status = run(s, &p, &l);
        CHECK(status <= AIC_LOAD_TIMEOUT && p.commands < 4000);
        CHECK(p.images <= AIC_LOAD_IMAGE_MAX && p.delays <= 400);
        results[status]++;
        for (int i = 0; i < changes; i++)
            CHECK(trace[i].address < 0x50020000 ||
                  trace[i].address >> 16 == 0x7000);
        /* Without damage the result is the usual one. */
        CHECK(p.hit_fuzz || status == s->expected);
    }
    CHECK(results[AIC_LOAD_OK] && results[AIC_LOAD_PROTOCOL] &&
          results[AIC_LOAD_ECHO] && results[AIC_LOAD_REFUSED] &&
          results[AIC_LOAD_UNSUPPORTED]);
}

/* Up to AIC_LOAD_SKIP_MAX other messages may come before each answer. */
static void test_noise(void)
{
    static aic_loader l;
    const scenario *s = by_name("D80 U02");
    platform p = normal;

    p.noise = AIC_LOAD_SKIP_MAX;
    setup(s);
    CHECK(run(s, &p, &l) == AIC_LOAD_OK);
    p.noise++;
    setup(s);
    CHECK(run(s, &p, &l) == AIC_LOAD_PROTOCOL && p.commands == 1);
}

/* SDIO and PCIe devices have no sequences yet. */
static void test_other_bus(void)
{
    static aic_loader l;
    platform p = normal;
    aic_device_id device = *aic_device_find(AIC_BUS_USB, 0xa69c, 0x8d80);

    CHECK(aic_device_abi(&device) == AIC_ABI_USB);
    device.bus = AIC_BUS_SDIO;
    CHECK(aic_device_abi(&device) == AIC_ABI_SDIO);
    p.usb = &device;
    aic_load_init(&l, &ops, &p, &device);
    CHECK(aic_load(&l) == AIC_LOAD_UNSUPPORTED && !p.commands && !p.images);
    device.bus = AIC_BUS_PCIE;
    CHECK(aic_device_abi(&device) == AIC_ABI_PCIE);
    device.chip = AIC_CHIP_D80X2;
    CHECK(aic_device_abi(&device) == AIC_ABI_PCIE_X2);
    aic_load_init(&l, &ops, &p, NULL);
    CHECK(aic_load(&l) == AIC_LOAD_UNSUPPORTED);
}

/* ---- Tables ------------------------------------------------------------ */

static void test_chip_table(void)
{
    const aic_device_id *id;
    aic_rf_calibration calibration;
    size_t count = 0;

    for (size_t i = 0; (id = aic_device_get(i)) != NULL; i++) {
        CHECK(aic_device_find(AIC_BUS_USB, id->vendor, id->product) == id); /* no doubles */
        CHECK(aic_chip_get(id->chip));
        count++;
    }
    CHECK(count == 22);
    CHECK(!aic_device_find(AIC_BUS_USB, 0xa69c, 0x8d90) && !aic_device_find(AIC_BUS_USB, 0x368b, 0x8d80));
    CHECK(!aic_chip_get(AIC_CHIP_COUNT));
    CHECK(!aic_firmware_get(AIC_FIRMWARE_COUNT));
    for (uint32_t i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        const aic_firmware *f = aic_firmware_get(i);

        CHECK(strlen(f->name) < AIC_FIRMWARE_NAME_MAX && f->size);
        CHECK(aic_chip_get(f->chip) && f->abi < AIC_ABI_COUNT);
        for (uint32_t k = 0; k < i; k++)
            CHECK(f->abi != aic_firmware_get(k)->abi ||
                  strcmp(aic_firmware_get(k)->name, f->name) != 0);
    }
    CHECK(aic_chip_rf_calibration(AIC_CHIP_D80, &calibration));
    CHECK(calibration.calibrate_2g4 == 0x0f8f &&
          calibration.calibrate_5g == 0x0f0f &&
          calibration.alpha == 0x0c34c008 &&
          calibration.bt_parameter == 0x264203);
    CHECK(!aic_chip_rf_calibration(AIC_CHIP_COUNT, &calibration));
}

#ifdef AIC_VENDOR_SOURCE
static uint8_t rf_tables[8][AIC_CHIP_RF_TABLE_SIZE];
static unsigned rf_count;

void sim_rf_table(uint8_t offset, uint8_t select, const uint8_t *bytes,
                  uint32_t size)
{
    uint8_t *out = rf_tables[rf_count++];

    CHECK(rf_count <= 8 && size <= AIC_CHIP_RF_TABLE_SIZE - 4);
    out[0] = select;
    out[1] = offset;
    out[2] = 16;
    memcpy(out + 4, bytes, size);
}

static void compare_rf_tables(void)
{
    uint8_t ours[AIC_CHIP_RF_TABLE_SIZE];

    CHECK(vendor_rf(0) == 0 && vendor_rf(1) == 0 && rf_count == 8);
    for (unsigned i = 0; i < 8; i++) {
        CHECK(aic_chip_put_rf_table(ours, sizeof(ours), AIC_CHIP_DCDW,
                                    i / 4, i % 4) == sizeof(ours));
        CHECK(memcmp(ours, rf_tables[i], sizeof(ours)) == 0);
    }
    printf("8 radio tables equal the vendor's\n");
}
#endif

#ifdef AIC_VENDOR_SOURCE
/* Every device of the vendor's two drivers is ours, and the reverse. */
static void compare_ids(void)
{
    const aic_device_id *id;
    uint16_t vendor, product;
    int boot, single[2], count = 0, total = 0, seen[64] = { 0 };

    for (int i = 0; vendor_boot_id(i, &vendor, &product, &boot); i++) {
        id = aic_device_find(AIC_BUS_USB, vendor, product);
        CHECK(id && boot == (id->stage == AIC_STAGE_BOOT));
        CHECK(id->stage != AIC_STAGE_ROM);
        seen[id - aic_device_get(0)] = 1;
    }
    for (int i = 0; vendor_wifi_id(i, &vendor, &product, single); i++) {
        id = aic_device_find(AIC_BUS_USB, vendor, product);
        CHECK(id && id->stage != AIC_STAGE_BOOT);
        for (int k = 0; k < 2; k++)
            CHECK(single[k] ==
                  (aic_chip_usb_split(id->chip, k) == AIC_SPLIT_SINGLE));
        seen[id - aic_device_get(0)] = 1;
    }
    for (; aic_device_get((size_t)total); total++)
        count += seen[total];
    CHECK(count == total);
    printf("%d device ids equal the vendor's\n", count);
}
#endif

static void test_rf_tables(void)
{
    uint8_t out[AIC_CHIP_RF_TABLE_SIZE];
    static const uint8_t heads[4][3] = {
        { 1, 0, 16 }, { 1, 16, 16 }, { 0, 0, 16 }, { 0, 32, 16 }
    };

    for (unsigned i = 0; i < 4; i++) {
        CHECK(aic_chip_put_rf_table(out, sizeof(out), AIC_CHIP_DCDW, 1, i) ==
              sizeof(out));
        CHECK(memcmp(out, heads[i], 3) == 0 && out[3] == 0);
        CHECK(get32(out + 4) == (i < 2 ? aic_dcdw_tx_gain[1][i][0]
                                       : aic_dcdw_rx_gain[i - 2][0]));
        CHECK(get32(out + 256) == (i < 2 ? 0 : aic_dcdw_rx_gain[i - 2][63]));
    }
    CHECK(!aic_chip_put_rf_table(out, sizeof(out), AIC_CHIP_DCDW, 0, 4));
    CHECK(!aic_chip_put_rf_table(out, sizeof(out), AIC_CHIP_D80, 0, 0));
    CHECK(!aic_chip_put_rf_table(out, sizeof(out) - 1, AIC_CHIP_DCDW, 0, 0));
}

/* The rows of usb-firmware.csv, without those the driver does not load. */
static void print_table(void)
{
    static const char *const names[AIC_CHIP_COUNT] = {
        "8800", "DCDW", "DLN", "D80", "D80N", "D80X2"
    };

    for (uint32_t i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        const aic_firmware *f = aic_firmware_get(i);

        printf("%s,%u,", f->name, f->size);
        for (int k = 0; k < AIC_SHA256_SIZE; k++)
            printf("%02x", f->sha256[k]);
        printf(",%s,%s\n", names[f->chip],
               f->abi == AIC_ABI_USB ? "USB" : "?");
    }
}

/* The hardware ids that aic8800_usb_boot.inf has to name. */
static void print_boot_ids(void)
{
    const aic_device_id *id;

    for (size_t i = 0; (id = aic_device_get(i)) != NULL; i++) {
        if (id->bus == AIC_BUS_USB && id->stage == AIC_STAGE_BOOT)
            printf("USB\\VID_%04X&PID_%04X\n", id->vendor, id->product);
    }
}

int main(int argc, char **argv)
{
    int vendor_wake = 0;

    if (argc > 1 && strcmp(argv[1], "-i") == 0) {
        print_boot_ids();
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "-l") == 0) {
        print_table();
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "-w") == 0) {
        vendor_wake = 1; /* the vendor's part has CONFIG_WOWLAN */
        argc--;
        argv++;
    }
    if (argc > 1)
        read_files(argv[1]);
    else
        make_files();
    if (vendor_wake) {
        test_wake(1);
        return 0;
    }
    test_chip_table();
    test_rf_tables();
#ifdef AIC_VENDOR_SOURCE
    compare_rf_tables();
    compare_ids();
#endif
    test_scenarios();
    test_wake(0);
    test_images();
    test_tables();
    test_read_back();
    test_waits();
    test_fuzz();
    test_noise();
    test_other_bus();
    test_faults();
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++)
        free(files[i].bytes);
    printf("chip: %d checks passed (%s firmware)\n", checks,
           argc > 1 ? "real" : "synthetic");
    return 0;
}

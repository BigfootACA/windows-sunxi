/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Firmware loading, see aic_load.h.
 *
 * The sequences, addresses and values follow the vendor driver
 * (radxa-pkg/aic8800; Copyright (C) RivieraWaves, AICSemi) as it is built for
 * normal operation. Its test modes and the revisions for which it ships no
 * files are left out.
 */
#include "aic_load.h"
#include "aic_dcdw.h"
#include <string.h>

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define TRY(expression)                             \
    do {                                            \
        aic_load_status status_ = (expression);     \
        if (status_ != AIC_LOAD_OK)                 \
            return status_;                         \
    } while (0)

/* Second word of AIC_DBG_START_APP_REQ. */
enum {
    START_AUTO = 1, /* leave the ROM and run the firmware */
    START_CALL = 4, /* call a function, then confirm */
    START_ROM = 5   /* continue with the firmware in ROM */
};

/* The H variant sets the two top bits of the chip id. */
enum { ID_H = 0xc0 };
enum {
    REVISION_U02 = 0x03,
    REVISION_U03 = 0x07,
    REVISION_U04 = 0x0f,
    REVISION_U05 = 0x1f
};

typedef struct {
    uint32_t address, value;
} pair;

typedef struct {
    uint32_t address, mask, value;
} masked;

typedef struct {
    uint32_t first, end;
} range;

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

/* ---- Messages ---------------------------------------------------------- */

/* Send l->request and wait for confirm; 0: no answer comes. */
static aic_load_status exchange(aic_loader *l, uint16_t request,
                                uint16_t length, uint16_t confirm,
                                uint16_t expected)
{
    uint16_t id, received;

    l->last_request = request;
    l->last_address = get32(l->request);
    l->callback_status = l->ops->send(l->context, request, l->request, length);
    if (l->callback_status)
        return AIC_LOAD_BUS;
    if (!confirm)
        return AIC_LOAD_OK;
    for (unsigned skipped = 0; skipped <= AIC_LOAD_SKIP_MAX; skipped++) {
        id = received = 0;
        memset(l->reply, 0, sizeof(l->reply));
        l->callback_status = l->ops->receive(l->context, &id, l->reply,
                                             sizeof(l->reply), &received);
        if (l->callback_status)
            return AIC_LOAD_BUS;
        if (id != confirm)
            continue;
        return received > sizeof(l->reply) || received < expected
                   ? AIC_LOAD_PROTOCOL : AIC_LOAD_OK;
    }
    return AIC_LOAD_PROTOCOL;
}

static aic_load_status read_word(aic_loader *l, uint32_t address,
                                 uint32_t *value)
{
    put32(l->request, address);
    TRY(exchange(l, AIC_DBG_MEM_READ_REQ, 4, AIC_DBG_MEM_READ_CFM, 8));
    if (get32(l->reply) != address)
        return AIC_LOAD_ECHO;
    *value = get32(l->reply + 4);
    return AIC_LOAD_OK;
}

static aic_load_status write_word(aic_loader *l, uint32_t address,
                                  uint32_t value)
{
    put32(l->request, address);
    put32(l->request + 4, value);
    TRY(exchange(l, AIC_DBG_MEM_WRITE_REQ, 8, AIC_DBG_MEM_WRITE_CFM, 8));
    if (get32(l->reply) != address)
        return AIC_LOAD_ECHO;
    if (get32(l->reply + 4) != value) {
        /* Memory must hold what was written. A register may read back
         * differently, and the vendor driver never looks. */
        if (address < 0x40000000)
            return AIC_LOAD_ECHO;
        l->register_mismatches++;
    }
    return AIC_LOAD_OK;
}

static aic_load_status write_masked(aic_loader *l, const masked *entry)
{
    put32(l->request, entry->address);
    put32(l->request + 4, entry->mask);
    put32(l->request + 8, entry->value);
    TRY(exchange(l, AIC_DBG_MEM_MASK_WRITE_REQ, 12,
                 AIC_DBG_MEM_MASK_WRITE_CFM, 8));
    return get32(l->reply) == entry->address ? AIC_LOAD_OK : AIC_LOAD_ECHO;
}

static aic_load_status write_pairs(aic_loader *l, const pair *pairs,
                                   size_t count)
{
    for (size_t i = 0; i < count; i++)
        TRY(write_word(l, pairs[i].address, pairs[i].value));
    return AIC_LOAD_OK;
}

/* Boot ROMs take blocks of 1024 bytes, and so do SDIO and PCIe; the vendor
 * uses 512 for the others on USB. The message always has its full length, count
 * says how much is valid. */
static uint32_t block_size(const aic_loader *l)
{
    return l->device->stage == AIC_STAGE_BOOT ||
           l->device->bus != AIC_BUS_USB ? 1024 : 512;
}

static aic_load_status send_block(aic_loader *l, uint32_t address,
                                  uint32_t count)
{
    uint32_t block = block_size(l);

    put32(l->request, address);
    put32(l->request + 4, count);
    memset(l->request + 8 + count, 0, block - count);
    TRY(exchange(l, AIC_DBG_MEM_BLOCK_WRITE_REQ, (uint16_t)(8 + block),
                 AIC_DBG_MEM_BLOCK_WRITE_CFM, 4));
    return get32(l->reply) ? AIC_LOAD_REFUSED : AIC_LOAD_OK;
}

static aic_load_status upload(aic_loader *l, uint32_t address,
                              const uint8_t *bytes, uint32_t size)
{
    for (uint32_t offset = 0; offset < size;) {
        uint32_t count = size - offset;

        if (count > block_size(l))
            count = block_size(l);
        memcpy(l->request + 8, bytes + offset, count);
        TRY(send_block(l, address + offset, count));
        offset += count;
    }
    return AIC_LOAD_OK;
}

static aic_load_status upload_words(aic_loader *l, uint32_t address,
                                    const uint32_t *words, uint32_t total)
{
    for (uint32_t offset = 0; offset < total;) {
        uint32_t count = total - offset;

        if (count > block_size(l) / 4)
            count = block_size(l) / 4;
        for (uint32_t i = 0; i < count; i++)
            put32(l->request + 8 + i * 4, words[offset + i]);
        TRY(send_block(l, address + offset * 4, count * 4));
        offset += count;
    }
    return AIC_LOAD_OK;
}

static aic_load_status start(aic_loader *l, uint32_t address, uint32_t type)
{
    put32(l->request, address);
    put32(l->request + 4, type);
    /* A boot ROM is gone before it could answer. Whether the firmware runs
     * shows when the device comes back. */
    if (l->device->stage == AIC_STAGE_BOOT)
        return exchange(l, AIC_DBG_START_APP_REQ, 8, 0, 0);
    return exchange(l, AIC_DBG_START_APP_REQ, 8, AIC_DBG_START_APP_CFM, 0);
}

/* ---- Files ------------------------------------------------------------- */

/* All files are checked before the chip is changed. */
static aic_load_status fetch(aic_loader *l, const uint8_t *ids, size_t count)
{
    if (count > AIC_LOAD_IMAGE_MAX)
        return AIC_LOAD_UNSUPPORTED;
    memcpy(l->files, ids, count);
    l->file_count = (uint8_t)count;
    for (size_t i = 0; i < count; i++) {
        const aic_firmware *firmware = aic_firmware_get(ids[i]);
        const uint8_t *bytes = NULL;
        uint8_t sha256[AIC_SHA256_SIZE] = { 0 };
        uint32_t size = 0;

        if (!firmware || firmware->chip != l->device->chip ||
            firmware->abi != aic_device_abi(l->device))
            return AIC_LOAD_UNSUPPORTED;
        l->callback_status = l->ops->image(l->context, firmware, &bytes,
                                           &size, sha256);
        if (l->callback_status)
            return AIC_LOAD_BUS;
        if (!bytes || size != firmware->size ||
            memcmp(sha256, firmware->sha256, sizeof(sha256)) != 0)
            return AIC_LOAD_FIRMWARE;
        l->images[i].bytes = bytes;
        l->images[i].size = size;
    }
    return AIC_LOAD_OK;
}

static aic_load_status upload_image(aic_loader *l, uint32_t address,
                                    unsigned index)
{
    return upload(l, address, l->images[index].bytes, l->images[index].size);
}

/*
 * Read a word of an uploaded image back. It holds an address that the next
 * writes depend on, so it must still be what the verified file says.
 */
static aic_load_status read_image_word(aic_loader *l, uint32_t base,
                                       unsigned index, uint32_t offset,
                                       uint32_t *value)
{
    if (offset + 4 > l->images[index].size)
        return AIC_LOAD_FIRMWARE;
    TRY(read_word(l, base + offset, value));
    return *value == get32(l->images[index].bytes + offset) ? AIC_LOAD_OK
                                                            : AIC_LOAD_ECHO;
}

/* A pointer into RAM that the ROM publishes. */
static aic_load_status read_pointer(aic_loader *l, uint32_t address,
                                    uint32_t *pointer)
{
    TRY(read_word(l, address, pointer));
    return *pointer && !(*pointer & 3) && *pointer < 0x40000000
               ? AIC_LOAD_OK : AIC_LOAD_PROTOCOL;
}

static int allowed(const range *ranges, size_t count, uint32_t address,
                   uint32_t size)
{
    for (size_t i = 0; i < count; i++) {
        if (address >= ranges[i].first && address < ranges[i].end &&
            size <= ranges[i].end - address)
            return !(address & 3);
    }
    return 0;
}

/* ---- Bluetooth patch tables (fw_patch_table_*.bin) --------------------- */

/*
 * A 16-byte tag, then sections: name[16], type, count and count pairs of
 * address and value. The combined chips share memory and clocks between
 * Bluetooth and Wi-Fi, so the vendor loads this part for Wi-Fi as well.
 */
enum {
    SECTION_INFO = 0,     /* where the other files go */
    SECTION_BT_MODE = 3,  /* its values come from the driver */
    SECTION_POWER_ON = 4, /* needs time to settle */
    SECTION_VERSION = 6,  /* text */
    SECTION_EMPTY = 1000, /* and above: no pairs follow */
    INFO_PAIRS = 4
};

typedef struct {
    const range *ranges;
    size_t range_count;
    uint32_t bt_mode, bt_power;
    uint32_t extensions; /* expected number of extension files */
} table_rules;

typedef struct {
    uint32_t adid, patch;
    uint32_t extension[AIC_LOAD_EXTENSION_MAX];
} table_info;

typedef struct {
    const uint8_t *pairs;
    uint32_t type, count;
} section;

/* 1: *next is valid, 0: end of the table, -1: malformed. */
static int next_section(const uint8_t *bytes, uint32_t size, uint32_t *at,
                        section *next)
{
    if (*at == size)
        return 0;
    if (size - *at < 24)
        return -1;
    next->type = get32(bytes + *at + 16);
    next->count = get32(bytes + *at + 20);
    *at += 24;
    if (next->type >= SECTION_EMPTY)
        next->count = 0;
    if (next->count > (size - *at) / 8)
        return -1;
    next->pairs = bytes + *at;
    *at += next->count * 8;
    return 1;
}

/* Check the whole table before anything of it is used. */
static aic_load_status check_table(const aic_loader *l, unsigned index,
                                   const table_rules *rules, table_info *info)
{
    const uint8_t *bytes = l->images[index].bytes;
    uint32_t size = l->images[index].size, at = 16, extensions = 0;
    section s;
    int more;

    if (size < 16 || memcmp(bytes, "AICBT_PT_TAG", 12) != 0)
        return AIC_LOAD_FIRMWARE;
    while ((more = next_section(bytes, size, &at, &s)) > 0) {
        uint32_t writes = s.count;

        if (s.type == SECTION_VERSION)
            continue;
        if (s.type == SECTION_BT_MODE && s.count < 9)
            return AIC_LOAD_FIRMWARE;
        if (s.type == SECTION_INFO && s.count) {
            if (s.count < INFO_PAIRS)
                return AIC_LOAD_FIRMWARE;
            writes = INFO_PAIRS;
            info->adid = get32(s.pairs + 4);
            info->patch = get32(s.pairs + 12);
            if (s.count > INFO_PAIRS)
                extensions = get32(s.pairs + INFO_PAIRS * 8 + 4);
            if (extensions > AIC_LOAD_EXTENSION_MAX ||
                (extensions && s.count < INFO_PAIRS + 1 + extensions))
                return AIC_LOAD_FIRMWARE;
            for (uint32_t i = 0; i < extensions; i++) {
                const uint8_t *entry = s.pairs + (INFO_PAIRS + 1 + i) * 8;

                if (get32(entry) != i)
                    return AIC_LOAD_FIRMWARE;
                info->extension[i] = get32(entry + 4);
            }
        }
        for (uint32_t i = 0; i < writes; i++) {
            if (!allowed(rules->ranges, rules->range_count,
                         get32(s.pairs + i * 8), 4))
                return AIC_LOAD_FIRMWARE;
        }
    }
    return more == 0 && extensions == rules->extensions ? AIC_LOAD_OK
                                                        : AIC_LOAD_FIRMWARE;
}

static aic_load_status apply_table(aic_loader *l, unsigned index,
                                   const table_rules *rules)
{
    const uint32_t mode[9] = {
        1, 0xffffffff,  /* no board information */
        0,              /* normal operation */
        rules->bt_mode,
        l->device->bus == AIC_BUS_USB ? 1 : 2, /* HCI over USB, or UART */
        1500000, 1,     /* UART: speed, flow control */
        0,              /* no low-power mode */
        rules->bt_power
    };
    uint32_t at = 16;
    section s;

    while (next_section(l->images[index].bytes, l->images[index].size, &at,
                        &s) > 0) {
        uint32_t writes = s.count;

        if (s.type == SECTION_VERSION)
            continue;
        if (s.type == SECTION_INFO && writes > INFO_PAIRS)
            writes = INFO_PAIRS;
        for (uint32_t i = 0; i < writes; i++) {
            uint32_t value = get32(s.pairs + i * 8 + 4);

            if (s.type == SECTION_BT_MODE && i < COUNT(mode))
                value = mode[i];
            TRY(write_word(l, get32(s.pairs + i * 8), value));
        }
        if (s.type == SECTION_POWER_ON)
            l->ops->delay(l->context, 100);
    }
    return AIC_LOAD_OK;
}

/* ---- Settings for the loaded firmware ---------------------------------- */

/*
 * Newer firmware reads its settings from a list of address/value pairs, which
 * a descriptor points to. Offsets are relative to the configuration block.
 */
static aic_load_status write_settings(aic_loader *l, uint32_t descriptor,
                                      uint32_t list, uint32_t config,
                                      const pair *settings, uint32_t count)
{
    TRY(write_word(l, descriptor, 0x48435450));
    TRY(write_word(l, descriptor + 8, 0x50544348));
    TRY(write_word(l, descriptor + 4, list));
    TRY(write_word(l, descriptor + 12, count));
    for (uint32_t i = 0; i < count; i++) {
        TRY(write_word(l, list + i * 8, config + settings[i].address));
        TRY(write_word(l, list + i * 8 + 4, settings[i].value));
    }
    /* Four optional block copies, unused: size 0. */
    for (uint32_t i = 0; i < 4; i++)
        TRY(write_word(l, descriptor + 0x30 + i * 4, 0));
    return AIC_LOAD_OK;
}

/* ---- AIC8800 ----------------------------------------------------------- */

static const range ranges_8800[] = {
    { 0x00100000, 0x00200000 },
    { 0x40080000, 0x40082000 },
    { 0x40100000, 0x40101000 },
    { 0x40500000, 0x40510000 },
};

/* ROM patches for revision U03 with ROM revision 0x20. */
static const pair rom_8800_u04[] = {
    { 0x40040000, 0x0000042c }, { 0x40040004, 0x0000dd44 },
    { 0x40040008, 0x00000448 }, { 0x4004000c, 0x0000044c },
    { 0x0019b800, 0xb9f0f19b }, { 0x0019b804, 0x0019b81d },
    { 0x0019b808, 0xbf00fa79 }, { 0x0019b80c, 0xf007bf00 },
    { 0x0019b810, 0x4605b672 }, { 0x0019b814, 0x21e0f04f },
    { 0x0019b818, 0xbe0bf664 }, { 0x0019b81c, 0xf665b510 },
    { 0x0019b820, 0x4804fc9d }, { 0x0019b824, 0xfa9ef66c },
    { 0x0019b828, 0xfca8f665 }, { 0x0019b82c, 0x4010e8bd },
    { 0x0019b830, 0xbac6f66c }, { 0x0019b834, 0x0019a0c4 },
    { 0x40040084, 0x0019b800 }, { 0x40040080, 0x0000000f },
    { 0x40100058, 0x00000000 },
};

static aic_load_status identify_8800(aic_loader *l)
{
    uint32_t rom;

    TRY(read_word(l, 4, &rom));
    l->sub_id = (uint8_t)(rom >> 4);
    return l->chip_id == REVISION_U02 || l->chip_id == REVISION_U03
               ? AIC_LOAD_OK : AIC_LOAD_UNSUPPORTED;
}

static aic_load_status patch_rom_8800(aic_loader *l)
{
    if (l->chip_id == REVISION_U03 && l->sub_id == 0x20)
        return write_pairs(l, rom_8800_u04, COUNT(rom_8800_u04));
    return AIC_LOAD_OK;
}

static aic_load_status load_8800(aic_loader *l)
{
    static const uint8_t files[2][4] = {
        { AIC_FIRMWARE_8800_FMAC, AIC_FIRMWARE_8800_ADID,
          AIC_FIRMWARE_8800_PATCH, AIC_FIRMWARE_8800_TABLE },
        { AIC_FIRMWARE_8800_FMAC, AIC_FIRMWARE_8800_U03_ADID,
          AIC_FIRMWARE_8800_U03_PATCH, AIC_FIRMWARE_8800_U03_TABLE },
    };
    static const pair rom_u02[] = {
        { 0x40040000, 0x00001ac8 }, { 0x40040084, 0x00011580 },
        { 0x40040080, 0x00000001 }, { 0x40100058, 0x00000000 },
    };
    static const pair clocks[] = { /* the order matters */
        { 0x40500014, 0x00000101 }, { 0x40500018, 0x0000010d },
        { 0x40500004, 0x00000010 },
        { 0x50000000, 0x03220204 }, { 0x50019150, 0x00000002 },
        { 0x50017008, 0x00000000 }, /* stops the watchdog */
    };
    static const pair settings[] = {
        { 0x044, 0x00000002 }, { 0x048, 0x00000060 },
        { 0x04c, 0x00040050 }, { 0x050, 0x00000000 },
        { 0x054, 0x00190000 }, { 0x058, 0x00190140 },
        { 0x05c, 0x00000ee0 }, { 0x060, 0x00191020 },
        { 0x064, 0x0002efe0 }, { 0x068, 0x00000008 },
        { 0x06c, 0x00000040 }, { 0x070, 0x00000040 },
        { 0x074, 0x00000020 }, { 0x078, 0x00000000 },
        { 0x07c, 0x00000020 }, { 0x080, 0x001d0000 },
        { 0x084, 0x0000fc00 }, { 0x088, 0x001dfc00 },
        { 0x0a8, 0x8d080103 }, { 0x0d0, 0x00010103 },
        { 0x0d4, 0x0404087c }, { 0x0d8, 0x001c0000 },
        { 0x0dc, 0x00008000 }, { 0x0e0, 0x04020a08 },
        { 0x0e4, 0x00000001 }, { 0x0fc, 0x00000302 },
        { 0x100, 0x0000000f },
    };
    static const masked radio = { 0x40344058, 0x00800000, 0 };
    static const table_rules rules = {
        ranges_8800, COUNT(ranges_8800), 2, 0x6020, 0
    };
    enum { FMAC, ADID, PATCH, TABLE };
    const uint32_t base = 0x110000, list = 0x1e6000;
    table_info info = { 0x161928, 0x100000, { 0 } };
    uint32_t config;

    TRY(identify_8800(l));
    TRY(fetch(l, files[l->chip_id == REVISION_U03], COUNT(files[0])));
    TRY(check_table(l, TABLE, &rules, &info));
    if (!allowed(ranges_8800, 1, info.adid, l->images[ADID].size) ||
        !allowed(ranges_8800, 1, info.patch, l->images[PATCH].size))
        return AIC_LOAD_FIRMWARE;

    l->committed = 1;
    if (l->chip_id == REVISION_U02)
        TRY(write_pairs(l, rom_u02, COUNT(rom_u02)));
    TRY(patch_rom_8800(l));
    TRY(write_pairs(l, clocks, COUNT(clocks)));
    TRY(upload_image(l, base, FMAC));
    TRY(upload_image(l, info.adid, ADID));
    TRY(upload_image(l, info.patch, PATCH));
    TRY(apply_table(l, TABLE, &rules));

    TRY(read_image_word(l, base, FMAC, 0x180, &config));
    TRY(write_word(l, 0x1e5318, list));
    TRY(write_word(l, 0x1e531c, 2 * COUNT(settings)));
    for (uint32_t i = 0; i < COUNT(settings); i++) {
        TRY(write_word(l, list + i * 8, config + settings[i].address));
        TRY(write_word(l, list + i * 8 + 4, settings[i].value));
    }
    TRY(write_masked(l, &radio));
    return start(l, base, START_AUTO);
}

/* AIC8801: the running firmware of an AIC8800 wants its clocks set again. */
static aic_load_status prepare_8801(aic_loader *l)
{
    static const pair clocks[] = {
        { 0x40500014, 0x00000101 }, { 0x40500018, 0x0000010d },
        { 0x40500004, 0x00000010 },
    };
    static const masked gate = { 0x40506024, 0x000000ff, 0x000000df };

    TRY(identify_8800(l));
    TRY(patch_rom_8800(l));
    TRY(write_pairs(l, clocks, COUNT(clocks)));
    return write_masked(l, &gate);
}

/* ---- AIC8800D80 -------------------------------------------------------- */

static aic_load_status load_d80(aic_loader *l)
{
    static const range ranges[] = {
        { 0x001e0000, 0x00220000 },
        { 0x40500000, 0x40510000 },
        { 0x40680000, 0x406a0000 },
    };
    static const table_rules rules = { ranges, COUNT(ranges), 5, 0x6f2f, 1 };
    static const pair settings[2][4] = {
        { /* USB */
            { 0x0b4, 0xf3010000 },
            { 0x170, 0x0001000a }, /* receive aggregation */
            { 0x188, 0x00000001 }, /* power offsets override calibration */
            /* Only with l->wake. The vendor has it for wake-on-WLAN; in its
             * table for the AIC8801 the like is called "keep working" while
             * the USB is suspended. */
            { 0x19c, 0x01000000 },
        },
        { /* SDIO */
            { 0x0b4, 0xf3010000 },
            { 0x170, 0x0100000a }, /* A-MSDU on receive */
            { 0x188, 0x00000001 },
        },
    };
    enum { FMAC, ADID, PATCH, EXTENSION, TABLE, FILES };
    static const uint8_t files[2][FILES] = {
        { AIC_FIRMWARE_D80_FMAC, AIC_FIRMWARE_D80_ADID,
          AIC_FIRMWARE_D80_PATCH, AIC_FIRMWARE_D80_EXT0,
          AIC_FIRMWARE_D80_TABLE },
        { AIC_FIRMWARE_SDIO_D80_FMAC, AIC_FIRMWARE_SDIO_D80_ADID,
          AIC_FIRMWARE_SDIO_D80_PATCH, AIC_FIRMWARE_SDIO_D80_EXT0,
          AIC_FIRMWARE_SDIO_D80_TABLE },
    };
    const uint32_t base = 0x120000;
    table_info info = { 0, 0, { 0 } };
    uint32_t config, descriptor, version, list;
    uint8_t fmac = 0, set[FILES];
    int sdio = l->device->bus == AIC_BUS_SDIO;

    if (l->h_variant)
        fmac = sdio ? AIC_FIRMWARE_SDIO_D80_H_FMAC : AIC_FIRMWARE_D80_H_FMAC;
    else if (l->chip_id != REVISION_U02 && l->chip_id != REVISION_U03)
        return AIC_LOAD_UNSUPPORTED;
    for (unsigned i = 0; i < FILES; i++)
        set[i] = i == FMAC && fmac ? fmac : files[sdio][i];
    TRY(fetch(l, set, FILES));
    TRY(check_table(l, TABLE, &rules, &info));
    if (!allowed(ranges, 1, info.adid, l->images[ADID].size) ||
        !allowed(ranges, 1, info.patch, l->images[PATCH].size) ||
        !allowed(ranges, 1, info.extension[0], l->images[EXTENSION].size))
        return AIC_LOAD_FIRMWARE;

    l->committed = 1;
    TRY(upload_image(l, info.adid, ADID));
    TRY(upload_image(l, info.patch, PATCH));
    TRY(upload_image(l, info.extension[0], EXTENSION));
    TRY(apply_table(l, TABLE, &rules));
    TRY(upload_image(l, base, FMAC));

    TRY(read_image_word(l, base, FMAC, 0x1c, &version));
    /* Older firmware does not publish the address of the list. */
    if (version <= 0x06090100)
        return AIC_LOAD_FIRMWARE;
    TRY(read_image_word(l, base, FMAC, 0x198, &config));
    TRY(read_image_word(l, base, FMAC, 0x1a0, &descriptor));
    TRY(read_image_word(l, base, FMAC, 0x1a4, &list));
    TRY(write_settings(l, descriptor, list, config, settings[sdio],
                       l->wake && !sdio ? 4 : 3));
    return start(l, base, START_AUTO);
}

/* ---- AIC8800D80X2 ------------------------------------------------------ */

/* The MCU variant has to switch the Bluetooth part on itself. */
static aic_load_status power_on_bt_d80x2(aic_loader *l)
{
    const uint32_t ready = 1u << 2;
    uint32_t status, control;

    TRY(read_word(l, 0x40506030, &status));
    if (status & ready)
        return AIC_LOAD_OK;
    TRY(read_word(l, 0x40506004, &control));
    TRY(write_word(l, 0x40506004, (control | 1u << 17) & ~(1u << 18)));
    for (unsigned i = 0; i < 21; i++) {
        l->ops->delay(l->context, 1);
        TRY(read_word(l, 0x40506030, &status));
        if (status & ready)
            return AIC_LOAD_OK;
    }
    return AIC_LOAD_TIMEOUT;
}

/* What the Bluetooth tables may write; the first two hold the files too. */
static const range ranges_d80x2[] = {
    { 0x00300000, 0x00320000 },
    { 0x40610000, 0x40620000 },
    { 0x40500000, 0x40510000 },
    { 0x40680000, 0x406a0000 },
};

static aic_load_status load_d80x2(aic_loader *l)
{
    static const uint8_t files[3][6] = {
        { AIC_FIRMWARE_D80X2_FMAC, AIC_FIRMWARE_D80X2_U03_ADID,
          AIC_FIRMWARE_D80X2_U03_PATCH, AIC_FIRMWARE_D80X2_U03_TABLE },
        { AIC_FIRMWARE_D80X2_FMAC, AIC_FIRMWARE_D80X2_U05_ADID,
          AIC_FIRMWARE_D80X2_U05_PATCH, AIC_FIRMWARE_D80X2_U05_TABLE,
          AIC_FIRMWARE_D80X2_U05_EXT0, AIC_FIRMWARE_D80X2_U05_EXT1 },
        { AIC_FIRMWARE_SDIO_D80X2_FMAC, AIC_FIRMWARE_SDIO_D80X2_ADID,
          AIC_FIRMWARE_SDIO_D80X2_PATCH, AIC_FIRMWARE_SDIO_D80X2_TABLE,
          AIC_FIRMWARE_SDIO_D80X2_EXT0 },
    };
    /* The second extension lies below the main firmware. */
    static const range extension_ranges[] = {
        { 0x40610000, 0x40620000 },
        { 0x00120000, 0x00128000 },
    };
    static const table_rules rules[3] = {
        { ranges_d80x2, COUNT(ranges_d80x2), 5, 0x6f2f, 0 },
        { ranges_d80x2, COUNT(ranges_d80x2), 5, 0x6f2f, 2 },
        { ranges_d80x2, COUNT(ranges_d80x2), 5, 0x6f2f, 1 },
    };
    static const pair clocks[] = {
        { 0x40500010, 0x00000006 }, { 0x40500024, 0x0000001f },
    };
    static const pair settings[] = {
        { 0x21c, 0x04000000 }, /* A-MSDU at high speed */
        { 0x220, 0x04010101 }, /* and at SuperSpeed */
        { 0x224, 0x50000a01 }, /* aggregation, likewise */
        { 0x228, 0x50000a00 },
        { 0x1f0, 0x00000801 }, /* power offsets override the calibration;
                                  LO leakage calibration per channel */
    };
    enum { FMAC, ADID, PATCH, TABLE, EXTENSION };
    const uint32_t base = 0x128000;
    table_info info = { 0, 0, { 0 } };
    uint32_t value, config, descriptor, list;
    int sdio = l->device->bus == AIC_BUS_SDIO;
    int set = sdio ? 2 : l->chip_id >= REVISION_U05;

    /* The vendor has no SDIO files for the revisions before U04. */
    if (sdio ? (l->chip_id & ~ID_H) < REVISION_U04 : l->chip_id < REVISION_U03)
        return AIC_LOAD_UNSUPPORTED;
    TRY(read_word(l, 0x40500004, &value));
    l->mcu_variant = !(value >> 17 & 1);
    TRY(fetch(l, files[set], EXTENSION + rules[set].extensions));
    TRY(check_table(l, TABLE, &rules[set], &info));
    if (!allowed(ranges_d80x2, 1, info.adid, l->images[ADID].size) ||
        !allowed(ranges_d80x2, 1, info.patch, l->images[PATCH].size))
        return AIC_LOAD_FIRMWARE;
    for (uint32_t i = 0; i < rules[set].extensions; i++) {
        if (!allowed(extension_ranges, COUNT(extension_ranges),
                     info.extension[i], l->images[EXTENSION + i].size))
            return AIC_LOAD_FIRMWARE;
    }

    l->committed = 1;
    if (!sdio) {
        TRY(write_pairs(l, clocks, COUNT(clocks)));
        if (l->mcu_variant)
            TRY(power_on_bt_d80x2(l));
    }
    TRY(upload_image(l, info.adid, ADID));
    TRY(upload_image(l, info.patch, PATCH));
    if (rules[set].extensions) {
        /* Opens the memory of the first extension. */
        TRY(write_word(l, 0x40580000, 0x00040220));
        for (uint32_t i = 0; i < rules[set].extensions; i++)
            TRY(upload_image(l, info.extension[i], EXTENSION + i));
    }
    TRY(apply_table(l, TABLE, &rules[set]));
    l->ops->delay(l->context, 100);
    TRY(upload_image(l, base, FMAC));

    TRY(read_image_word(l, base, FMAC, 0x1a8, &config));
    TRY(read_image_word(l, base, FMAC, 0x1b0, &descriptor));
    TRY(read_image_word(l, base, FMAC, 0x1b4, &list));
    TRY(write_settings(l, descriptor, list, config, settings,
                       COUNT(settings)));
    return start(l, base, START_AUTO);
}

/* ---- Chips with the firmware in ROM ------------------------------------ */

enum { ROM_FIRMWARE = 0x00150000 };

/* What the patch tables of these chips may write. */
static const range ranges_rom[] = {
    { 0x00100000, 0x001a0000 },
    { 0x40030000, 0x40031000 },
    { 0x40100000, 0x40101000 },
};

static aic_load_status start_rom(aic_loader *l)
{
    return start(l, ROM_FIRMWARE, START_ROM);
}

/* Number of address/value pairs from offset on, or -1. The list ends with the
 * file or with an address of 0 or 0xffffffff. */
static int check_pairs(const aic_loader *l, unsigned index, uint32_t offset)
{
    const uint8_t *bytes = l->images[index].bytes;
    uint32_t size = l->images[index].size;
    int count = 0;

    if (size < offset || (size - offset) % 8)
        return -1;
    for (; offset < size; offset += 8, count++) {
        uint32_t address = get32(bytes + offset);

        if (!address || address == 0xffffffff)
            break;
        if (!allowed(ranges_rom, COUNT(ranges_rom), address, 4))
            return -1;
    }
    return count ? count : -1;
}

static aic_load_status apply_pairs(aic_loader *l, unsigned index,
                                   uint32_t offset, int count)
{
    const uint8_t *bytes = l->images[index].bytes + offset;

    for (int i = 0; i < count; i++)
        TRY(write_word(l, get32(bytes + i * 8), get32(bytes + i * 8 + 4)));
    return AIC_LOAD_OK;
}

/* ---- AIC8800DC and AIC8800DW ------------------------------------------- */

/* Digital predistortion: does the chip already hold valid coefficients? */
static aic_load_status is_calibrated_dcdw(aic_loader *l, int *valid)
{
    uint32_t value, address, mask[4];

    *valid = 0;
    if (l->device->bus == AIC_BUS_USB) {
        TRY(read_word(l, 0x001220f0, &value));
        *valid = value >> 4 & 1;
        if (*valid)
            return AIC_LOAD_OK;
    }
    if (l->device->bus == AIC_BUS_USB && l->mcu_variant) {
        /* Stored in the chip's flash; its size decides where. */
        TRY(read_word(l, 0x40038030, &value));
        address = (value & 0xff) == 0x16 ? 0x043fe004
                : (value & 0xff) == 0x18 ? 0x047fe004
                                         : 0x041fe004;
        TRY(read_word(l, address, &value));
        *valid = value >> 7 & 1;
        return AIC_LOAD_OK;
    }
    TRY(read_pointer(l, 0x00010178, &address));
    for (uint32_t i = 0; i < 4; i++)
        TRY(read_word(l, address + i * 4, &mask[i]));
    *valid = !mask[0] && (mask[1] & 0xfff00000) == 0x80000000 && !mask[2] &&
             !(mask[3] & 0xffffff00);
    return AIC_LOAD_OK;
}

static aic_load_status configure_dcdw(aic_loader *l)
{
    /* ROM patch for the SDIO part. */
    static const pair rom_sdio[] = {
        { 0x40030000, 0x00036da4 }, { 0x0011e800, 0xe7fe4070 },
        { 0x40030084, 0x0011e800 }, { 0x40030080, 0x00000001 },
        { 0x4010001c, 0x00000000 },
    };
    /* Internal regulators in DC-DC mode. */
    static const masked power[] = {
        { 0x7000216c, 0x0000000c, 0x00000004 },
        { 0x700021bc, 0x0000000c, 0x00000004 },
        { 0x70002118, 0x000000f0, 0x000000a0 },
        { 0x70002104, 0x0000007f, 0x00000042 },
        { 0x7000210c, 0x0000007f, 0x00000042 },
        { 0x70002170, 0x0000000f, 0x00000001 },
        { 0x70002190, 0x0000003f, 0x00000018 },
        { 0x700021cc, 0x000000f0, 0x00000000 },
        { 0x700010a0, 0x00000800, 0x00000800 },
        { 0x70001034, 0x1c100000, 0x08000000 },
        { 0x70001038, 0x00000100, 0x00000100 },
        { 0x70001084, 0x00006000, 0x00000000 },
        { 0x70001094, 0x0000000c, 0x00000000 },
        { 0x700021d0, 0x00000060, 0x00000060 },
        { 0x70001000, 0x00500001, 0x00100001 },
        { 0x70001028, 0x0000003c, 0x00000004 },
    };
    static const masked power_h[] = {
        { 0x7000216c, 0x0000003c, 0x00000028 },
        { 0x70002138, 0x000000ff, 0x000000ff },
        { 0x7000213c, 0x000000ff, 0x000000ff },
        { 0x70002144, 0x000000ff, 0x000000ff },
        { 0x700021bc, 0x0000000c, 0x00000004 },
        { 0x70002118, 0x000000f0, 0x000000a0 },
        { 0x70002104, 0x0000007f, 0x00000042 },
        { 0x7000210c, 0x0000007f, 0x00000042 },
        { 0x70002170, 0x0000000f, 0x00000001 },
        { 0x70002190, 0x0000003f, 0x00000018 },
        { 0x700021cc, 0x000000f0, 0x00000000 },
        { 0x700010a0, 0x00000800, 0x00000800 },
        { 0x70001038, 0x00000100, 0x00000100 },
        { 0x70001084, 0x00006000, 0x00000000 },
        { 0x70001094, 0x0000000c, 0x00000000 },
        { 0x700021d0, 0x00000060, 0x00000060 },
        { 0x70001000, 0x00500001, 0x00100001 },
        { 0x70001028, 0x0000003c, 0x00000004 },
    };
    const masked *entries = l->h_variant ? power_h : power;
    size_t count = l->h_variant ? COUNT(power_h) : COUNT(power);
    uint32_t value;

    if (l->device->bus == AIC_BUS_USB) {
        TRY(read_word(l, 0x40200024, &value));
        if ((value & 0xffff) == 0x119) {
            TRY(write_word(l, 0x40200028, 0x0021047e));
            TRY(write_word(l, 0x40200024, 0x0000011d));
        }
        if (l->mcu_variant) {
            /* It runs from flash and needs its cache. */
            TRY(read_word(l, 0x40100020, &value));
            TRY(write_word(l, 0x40100020, value | 1));
        }
    }
    TRY(read_word(l, 0x40500148, &value));
    if (value & 1) { /* the host supplies the clock */
        TRY(read_word(l, 0x40505010, &value));
        if (value >> 29 != 3)
            TRY(write_word(l, 0x40505010,
                           (value | 3u << 29) & ~(1u << 31)));
    }
    TRY(write_word(l, 0x40500010, 4));
    TRY(write_word(l, 0x40500010, 6));
    if (l->device->bus == AIC_BUS_SDIO && !l->mcu_variant)
        TRY(write_pairs(l, rom_sdio, COUNT(rom_sdio)));
    for (size_t i = 0; i < count; i++) {
        masked entry = entries[i];

        if (entry.address == 0x70001000 && !l->mcu_variant) {
            entry.mask |= 1u << 8 | 1u << 15;
            entry.value |= 1u << 8 | 1u << 15;
        }
        TRY(write_masked(l, &entry));
    }
    return AIC_LOAD_OK;
}

static aic_load_status load_dcdw(aic_loader *l)
{
    static const uint8_t files[2][3] = {
        { AIC_FIRMWARE_DCDW_PATCH, AIC_FIRMWARE_DCDW_TABLE,
          AIC_FIRMWARE_DCDW_CALIB },
        { AIC_FIRMWARE_DCDW_H_PATCH, AIC_FIRMWARE_DCDW_H_TABLE,
          AIC_FIRMWARE_DCDW_H_CALIB },
    };
    static const masked watchdog = { 0x4010300c, 1, 1 };
    enum { PATCH, TABLE, CALIB };
    enum { DESCRIPTION = 128 }; /* bytes before the pairs in the table */
    const uint32_t calibration = 0x00130000;
    uint32_t value, config, ldpc, agc, tx_map, description;
    int count, valid;

    TRY(read_word(l, 0x20, &value));
    l->sub_id = (uint8_t)value;
    l->mcu_variant = !(l->identity >> 25 & 1);
    /* The files go by the ROM revision, the tables by the variant. */
    if (l->sub_id != 1 && l->sub_id != 2)
        return AIC_LOAD_UNSUPPORTED;
    TRY(fetch(l, files[l->sub_id - 1], COUNT(files[0])));
    count = check_pairs(l, TABLE, DESCRIPTION);
    description = get32(l->images[TABLE].bytes);
    if (count < 0 || !allowed(ranges_rom, 1, description, DESCRIPTION))
        return AIC_LOAD_FIRMWARE;

    l->committed = 1;
    TRY(configure_dcdw(l));
    TRY(upload_image(l, 0x00180000, PATCH));
    TRY(read_pointer(l, 0x00010164, &config));
    TRY(read_pointer(l, 0x0001016c, &ldpc));
    TRY(read_pointer(l, 0x00010170, &agc));
    TRY(read_pointer(l, 0x00010174, &tx_map));
    TRY(write_word(l, config + 0x90, 0x0013fc00));
    TRY(write_word(l, config + 0xb0, 0xad180100));
    TRY(upload_words(l, ldpc, aic_dcdw_ldpc, AIC_DCDW_LDPC_WORDS));
    TRY(upload_words(l, agc, aic_dcdw_agc, AIC_DCDW_AGC_WORDS));
    TRY(upload_words(l, tx_map, aic_dcdw_tx_map[l->h_variant],
                     AIC_DCDW_TX_MAP_WORDS));
    TRY(upload(l, description, l->images[TABLE].bytes, DESCRIPTION));
    TRY(apply_pairs(l, TABLE, DESCRIPTION, count));

    TRY(is_calibrated_dcdw(l, &valid));
    if (!valid) {
        TRY(upload_image(l, calibration, CALIB));
        TRY(start(l, calibration + 9, START_CALL));
    }
    if (l->sub_id == 1)
        TRY(write_masked(l, &watchdog));
    return start_rom(l);
}

/* ---- AIC8800DLN and AIC8800DWN ----------------------------------------- */

static aic_load_status load_dln(aic_loader *l)
{
    static const uint8_t files[] = { AIC_FIRMWARE_DLN_INITVAR };
    uint32_t value, variables;

    TRY(read_word(l, 0x20, &value));
    l->sub_id = (uint8_t)value;
    l->mcu_variant = !(l->identity >> 25 & 1);
    TRY(fetch(l, files, COUNT(files)));
    TRY(read_pointer(l, 0x00008164, &variables));
    l->committed = 1;
    TRY(upload_image(l, variables, 0));
    return start_rom(l);
}

/* ---- AIC8800D80N ------------------------------------------------------- */

enum { D80N_PATCH = 0x00188000 };

static aic_load_status initialise_d80n(aic_loader *l, unsigned image)
{
    const uint32_t cinit = 0x00133000;
    uint32_t value;

    /* Bit 12: initialisation has started, bit 13: it is done. The Bluetooth
     * side may have been first. The vendor waits for it without a limit. */
    TRY(read_word(l, 0x40500184, &value));
    if (value & 1u << 12) {
        for (unsigned i = 0; !(value & 1u << 13); i++) {
            if (i == 200)
                return AIC_LOAD_TIMEOUT;
            l->ops->delay(l->context, 10);
            TRY(read_word(l, 0x40500184, &value));
        }
        return AIC_LOAD_OK;
    }
    TRY(upload_image(l, cinit, image));
    return start(l, cinit + 9, START_CALL);
}

static aic_load_status calibrate_d80n(aic_loader *l, unsigned image)
{
    const uint32_t calib = 0x00138000;
    uint32_t value;

    /* Bits 0 and 1: calibration has started, is done. */
    TRY(read_word(l, D80N_PATCH + 8, &value));
    if (value & 3)
        return AIC_LOAD_OK;
    TRY(upload_image(l, calib, image));
    return start(l, calib + 9, START_CALL);
}

static aic_load_status load_d80n(aic_loader *l)
{
    static const uint8_t files[] = {
        AIC_FIRMWARE_D80N_PATCH, AIC_FIRMWARE_D80N_TABLE,
        AIC_FIRMWARE_D80N_CINIT, AIC_FIRMWARE_D80N_CALIB
    };
    enum { PATCH, TABLE, CINIT, CALIB };
    uint32_t value;
    int count;

    TRY(read_word(l, 0x20, &value));
    l->sub_id = (uint8_t)value;
    l->mcu_variant = !(l->identity >> 25 & 1);
    TRY(fetch(l, files, COUNT(files)));
    count = check_pairs(l, TABLE, 0);
    if (count < 0)
        return AIC_LOAD_FIRMWARE;

    l->committed = 1;
    TRY(upload_image(l, D80N_PATCH, PATCH));
    TRY(apply_pairs(l, TABLE, 0, count));
    TRY(initialise_d80n(l, CINIT));
    TRY(calibrate_d80n(l, CALIB));
    return start_rom(l);
}

/* ---- SDIO -------------------------------------------------------------- */

/*
 * The AIC8800D80 and D80X2 load as on USB, with files and settings of their
 * own. The other chips need a sequence of their own: on SDIO nothing leaves
 * the bus, Bluetooth is loaded for the chips that have it, and the firmware
 * in ROM starts at RAM_FIRMWARE.
 */
enum { RAM_FIRMWARE = 0x00120000 };

/* What the Bluetooth tables of these chips may write. */
static const range ranges_bt_sdio[] = {
    { 0x00100000, 0x001b0000 },
    { 0x40030000, 0x40038000 },
    { 0x40100000, 0x40101000 },
    { 0x40500000, 0x40510000 },
};

/* The Bluetooth files are images BT_ADID to BT_EXTENSION; the last one is
 * there if rules->extensions is 1. */
enum { BT_ADID, BT_PATCH, BT_TABLE, BT_EXTENSION };

static aic_load_status check_bluetooth(const aic_loader *l,
                                       const table_rules *rules,
                                       table_info *info)
{
    static const range extension[] = {
        { 0x00100000, 0x001b0000 },
        { 0x40610000, 0x40620000 },
    };

    TRY(check_table(l, BT_TABLE, rules, info));
    if (!allowed(ranges_bt_sdio, 1, info->adid, l->images[BT_ADID].size) ||
        !allowed(ranges_bt_sdio, 1, info->patch, l->images[BT_PATCH].size) ||
        (rules->extensions &&
         !allowed(extension, COUNT(extension), info->extension[0],
                  l->images[BT_EXTENSION].size)))
        return AIC_LOAD_FIRMWARE;
    return AIC_LOAD_OK;
}

/* open: writes that make the memory of the extension accessible. */
static aic_load_status load_bluetooth(aic_loader *l, const table_rules *rules,
                                      const table_info *info,
                                      const pair *open, size_t count)
{
    TRY(upload_image(l, info->adid, BT_ADID));
    TRY(upload_image(l, info->patch, BT_PATCH));
    if (rules->extensions) {
        TRY(write_pairs(l, open, count));
        TRY(upload_image(l, info->extension[0], BT_EXTENSION));
    }
    return apply_table(l, BT_TABLE, rules);
}

static aic_load_status start_rom_sdio(aic_loader *l)
{
    uint32_t value;

    /* The vendor reads this word first; what it says does not matter. */
    TRY(read_word(l, RAM_FIRMWARE, &value));
    return start(l, RAM_FIRMWARE, START_ROM);
}

static aic_load_status load_8801_sdio(aic_loader *l)
{
    static const uint8_t files[2][5] = {
        { AIC_FIRMWARE_SDIO_8800_ADID, AIC_FIRMWARE_SDIO_8800_PATCH,
          AIC_FIRMWARE_SDIO_8800_TABLE, AIC_FIRMWARE_SDIO_8800_FMAC,
          AIC_FIRMWARE_SDIO_8800_FMAC_PATCH },
        { AIC_FIRMWARE_SDIO_8800_U03_ADID, AIC_FIRMWARE_SDIO_8800_U03_PATCH,
          AIC_FIRMWARE_SDIO_8800_U03_TABLE, AIC_FIRMWARE_SDIO_8800_FMAC,
          AIC_FIRMWARE_SDIO_8800_FMAC_PATCH },
    };
    static const pair clocks[] = { /* the order matters */
        { 0x40500014, 0x00000101 }, { 0x40500018, 0x00000109 },
        { 0x40500004, 0x00000010 },
        { 0x40040000, 0x00001ac8 }, { 0x40040084, 0x00011580 },
        { 0x40040080, 0x00000001 }, { 0x40100058, 0x00000000 },
        { 0x50000000, 0x03220204 }, { 0x50019150, 0x00000002 },
        { 0x50017008, 0x00000000 }, /* stops the watchdog */
    };
    static const masked gate = { 0x40506024, 0x000000ff, 0x000000df };
    static const masked radio = { 0x40344058, 0x00800000, 0 };
    static const table_rules rules = {
        ranges_8800, COUNT(ranges_8800), 0, 0x6020, 0
    };
    enum { FMAC = BT_TABLE + 1, FMAC_PATCH };
    const uint32_t list = 0x1e6000;
    table_info info = { 0x161928, 0x100000, { 0 } };

    if (l->chip_id != REVISION_U02 && l->chip_id != REVISION_U03)
        return AIC_LOAD_UNSUPPORTED;
    TRY(fetch(l, files[l->chip_id == REVISION_U03], COUNT(files[0])));
    TRY(check_bluetooth(l, &rules, &info));

    l->committed = 1;
    TRY(write_pairs(l, clocks, COUNT(clocks)));
    TRY(load_bluetooth(l, &rules, &info, NULL, 0));
    TRY(upload_image(l, RAM_FIRMWARE, FMAC));
    TRY(upload_image(l, 0x00190000, FMAC_PATCH));
    /* A list of settings, as in load_8800(), but an empty one. */
    TRY(write_word(l, 0x1e5318, list));
    TRY(write_word(l, 0x1e531c, 0));
    TRY(write_masked(l, &gate));
    TRY(write_masked(l, &radio));
    return start(l, RAM_FIRMWARE, START_AUTO);
}

static aic_load_status load_dcdw_sdio(aic_loader *l)
{
    static const uint8_t bluetooth[2][4] = {
        { AIC_FIRMWARE_SDIO_DCDW_ADID, AIC_FIRMWARE_SDIO_DCDW_BT_PATCH,
          AIC_FIRMWARE_SDIO_DCDW_BT_TABLE, AIC_FIRMWARE_SDIO_DCDW_BT_EXT0 },
        { AIC_FIRMWARE_SDIO_DCDW_H_ADID, AIC_FIRMWARE_SDIO_DCDW_H_BT_PATCH,
          AIC_FIRMWARE_SDIO_DCDW_H_BT_TABLE },
    };
    static const uint8_t wifi[2][3] = {
        { AIC_FIRMWARE_SDIO_DCDW_PATCH, AIC_FIRMWARE_SDIO_DCDW_TABLE,
          AIC_FIRMWARE_SDIO_DCDW_CALIB },
        { AIC_FIRMWARE_SDIO_DCDW_H_PATCH, AIC_FIRMWARE_SDIO_DCDW_H_TABLE,
          AIC_FIRMWARE_SDIO_DCDW_H_CALIB },
    };
    static const table_rules rules[2] = {
        { ranges_bt_sdio, COUNT(ranges_bt_sdio), 1, 0x6f2f, 1 },
        { ranges_bt_sdio, COUNT(ranges_bt_sdio), 1, 0x6f2f, 0 },
    };
    static const pair open[] = {
        { 0x40506004, 0x04318000 }, { 0x40506004, 0x04338000 },
    };
    enum { DESCRIPTION = 128 }; /* bytes before the pairs in the table */
    const uint32_t calibration = 0x00130000;
    /* Only the AIC8800DC has Bluetooth; the DW has the same device number. */
    const int has_bt = l->identity >> 26 & 1;
    const uint8_t revision = l->chip_id & (uint8_t)~ID_H;
    uint32_t value, config, ldpc, agc, tx_map, description;
    unsigned files = 0, patch, table, calib;
    uint8_t set[7];
    table_info info = { 0, 0, { 0 } };
    int count, valid;

    if (revision != REVISION_U02 && revision != REVISION_U03)
        return AIC_LOAD_UNSUPPORTED;
    TRY(read_word(l, 0x20, &value));
    l->sub_id = (uint8_t)value;
    l->mcu_variant = !(l->identity >> 25 & 1);
    if (l->sub_id != 1 && l->sub_id != 2)
        return AIC_LOAD_UNSUPPORTED;
    /* The Wi-Fi files go by the ROM revision, everything else by the variant. */
    for (unsigned i = 0; has_bt && i < 3 + rules[l->h_variant].extensions; i++)
        set[files++] = bluetooth[l->h_variant][i];
    patch = files;
    table = patch + 1;
    calib = patch + 2;
    for (unsigned i = 0; i < COUNT(wifi[0]); i++)
        set[files++] = wifi[l->sub_id - 1][i];
    TRY(fetch(l, set, files));
    if (has_bt)
        TRY(check_bluetooth(l, &rules[l->h_variant], &info));
    count = check_pairs(l, table, DESCRIPTION);
    description = get32(l->images[table].bytes);
    if (count < 0 || !allowed(ranges_rom, 1, description, DESCRIPTION))
        return AIC_LOAD_FIRMWARE;

    l->committed = 1;
    if (has_bt)
        TRY(load_bluetooth(l, &rules[l->h_variant], &info, open, COUNT(open)));
    TRY(configure_dcdw(l));
    TRY(upload_image(l, 0x00180000, patch));
    TRY(is_calibrated_dcdw(l, &valid));
    if (!valid) {
        TRY(upload_image(l, calibration, calib));
        TRY(start(l, calibration + 9, START_CALL));
    }
    TRY(read_pointer(l, 0x00010164, &config));
    TRY(read_pointer(l, 0x0001016c, &ldpc));
    TRY(read_pointer(l, 0x00010170, &agc));
    TRY(read_pointer(l, 0x00010174, &tx_map));
    TRY(write_word(l, config + 0x124, 0x01001e01));
    TRY(upload_words(l, ldpc, aic_dcdw_ldpc, AIC_DCDW_LDPC_WORDS));
    TRY(upload_words(l, agc, aic_dcdw_agc, AIC_DCDW_AGC_WORDS));
    TRY(upload_words(l, tx_map, aic_dcdw_tx_map[l->h_variant],
                     AIC_DCDW_TX_MAP_WORDS));
    TRY(upload(l, description, l->images[table].bytes, DESCRIPTION));
    TRY(apply_pairs(l, table, DESCRIPTION, count));
    return start_rom_sdio(l);
}

static aic_load_status load_d80n_sdio(aic_loader *l)
{
    static const uint8_t bluetooth[] = {
        AIC_FIRMWARE_SDIO_D80N_ADID, AIC_FIRMWARE_SDIO_D80N_BT_PATCH,
        AIC_FIRMWARE_SDIO_D80N_BT_TABLE, AIC_FIRMWARE_SDIO_D80N_BT_EXT0
    };
    static const uint8_t wifi[] = {
        AIC_FIRMWARE_SDIO_D80N_PATCH, AIC_FIRMWARE_SDIO_D80N_TABLE,
        AIC_FIRMWARE_SDIO_D80N_CINIT, AIC_FIRMWARE_SDIO_D80N_CALIB
    };
    static const table_rules rules = {
        ranges_bt_sdio, COUNT(ranges_bt_sdio), 5, 0x6f2f, 1
    };
    static const pair open[] = {
        { 0x40506004, 0x04338000 }, { 0x40509000, 0x00040000 },
    };
    /* The D80WN and the D40WN have Wi-Fi only. */
    const int has_bt = l->device->product != 0x9083 &&
                       l->device->product != 0x9086;
    uint32_t value, config;
    unsigned files = 0, patch;
    uint8_t set[8];
    table_info info = { 0, 0, { 0 } };
    int count;

    if ((l->chip_id & ~ID_H) < REVISION_U02)
        return AIC_LOAD_UNSUPPORTED;
    TRY(read_word(l, 0x20, &value));
    l->sub_id = (uint8_t)value;
    l->mcu_variant = !(l->identity >> 25 & 1);
    for (unsigned i = 0; has_bt && i < COUNT(bluetooth); i++)
        set[files++] = bluetooth[i];
    patch = files;
    for (unsigned i = 0; i < COUNT(wifi); i++)
        set[files++] = wifi[i];
    TRY(fetch(l, set, files));
    if (has_bt)
        TRY(check_bluetooth(l, &rules, &info));
    count = check_pairs(l, patch + 1, 0);
    if (count < 0)
        return AIC_LOAD_FIRMWARE;

    l->committed = 1;
    TRY(initialise_d80n(l, patch + 2));
    if (has_bt)
        TRY(load_bluetooth(l, &rules, &info, open, COUNT(open)));
    TRY(upload_image(l, D80N_PATCH, patch));
    TRY(apply_pairs(l, patch + 1, 0, count));
    TRY(read_pointer(l, 0x00010170, &config));
    /* The vendor's comment on this setting: enable the wake-up GPIO. */
    TRY(write_word(l, config + 0x170, 0x50000001));
    TRY(calibrate_d80n(l, patch + 3));
    return start_rom_sdio(l);
}

/* ---- PCIe -------------------------------------------------------------- */

/*
 * PCIe has no boot ROM that takes messages: the bus backend carries out the
 * requests itself, with memory accesses or the DMA engine of the chip. The
 * sequences come from the vendor's drivers for the D80 and the D80X2.
 */

static aic_load_status load_d80_pcie(aic_loader *l)
{
    static const uint8_t files[] = { AIC_FIRMWARE_PCIE_D80_FMAC };
    static const pair settings[] = {
        { 0x188, 0x00000001 }, /* power offsets override the calibration */
    };
    static const pair settings_0001[] = { /* subsystem vendor 0001 */
        { 0x09c, 0x00138000 }, { 0x194, 0x00000000 },
        { 0x198, 0xb0abc201 },
    };
    const uint32_t base = 0x120000;
    const int other = l->subsystem_vendor == 0x0001;
    uint32_t config, descriptor, version, list;

    TRY(fetch(l, files, COUNT(files)));
    l->committed = 1;
    TRY(upload_image(l, base, 0));
    TRY(read_image_word(l, base, 0, 0x1c, &version));
    /* Older firmware does not publish the address of the list. */
    if (version <= 0x06090100)
        return AIC_LOAD_FIRMWARE;
    TRY(read_image_word(l, base, 0, 0x198, &config));
    TRY(read_image_word(l, base, 0, 0x1a0, &descriptor));
    TRY(read_image_word(l, base, 0, 0x1a4, &list));
    TRY(write_settings(l, descriptor, list, config,
                       other ? settings_0001 : settings,
                       other ? COUNT(settings_0001) : COUNT(settings)));
    return start(l, base, START_AUTO);
}

static aic_load_status load_d80x2_pcie(aic_loader *l)
{
    static const uint8_t files[] = {
        AIC_FIRMWARE_PCIE_D80X2_ADID, AIC_FIRMWARE_PCIE_D80X2_PATCH,
        AIC_FIRMWARE_PCIE_D80X2_TABLE, AIC_FIRMWARE_PCIE_D80X2_EXT0,
        AIC_FIRMWARE_PCIE_D80X2_FMAC
    };
    static const table_rules rules = {
        ranges_d80x2, COUNT(ranges_d80x2), 5, 0x6f2f, 1
    };
    static const pair settings[] = {
        { 0x1f0, 0x00000801 }, /* as on the other buses */
        { 0x22c, 0x00000000 },
        { 0x238, 0x0100000f }, /* power saving as an access point */
    };
    enum { FMAC = BT_EXTENSION + 1 };
    const uint32_t base = 0x128000, bt_state = 0x40500150, bt_done = 1u << 16;
    table_info info = { 0, 0, { 0 } };
    uint32_t value, config, descriptor, list;

    TRY(read_word(l, 0x40500004, &value));
    l->mcu_variant = !(value >> 17 & 1);
    TRY(fetch(l, files, COUNT(files)));
    TRY(check_table(l, BT_TABLE, &rules, &info));
    if (!allowed(ranges_d80x2, 1, info.adid, l->images[BT_ADID].size) ||
        !allowed(ranges_d80x2, 1, info.patch, l->images[BT_PATCH].size) ||
        !allowed(ranges_d80x2 + 1, 1, info.extension[0],
                 l->images[BT_EXTENSION].size))
        return AIC_LOAD_FIRMWARE;

    /* Bluetooth keeps running when only the Wi-Fi part starts anew. */
    TRY(read_word(l, bt_state, &value));
    l->committed = 1;
    if (!(value & bt_done)) {
        static const pair open[] = { { 0x40580000, 0x00040220 } };

        TRY(load_bluetooth(l, &rules, &info, open, COUNT(open)));
        /* The vendor goes on after 100 ms, whatever the state is then. */
        for (unsigned i = 0; i < 100; i++) {
            TRY(read_word(l, bt_state, &value));
            if (value & bt_done)
                break;
            l->ops->delay(l->context, 1);
        }
    }
    TRY(upload_image(l, base, FMAC));
    TRY(read_image_word(l, base, FMAC, 0x1a8, &config));
    TRY(read_image_word(l, base, FMAC, 0x1b0, &descriptor));
    TRY(read_image_word(l, base, FMAC, 0x1b4, &list));
    TRY(write_settings(l, descriptor, list, config, settings,
                       COUNT(settings)));
    return start(l, base, START_AUTO);
}

/* ---- Entry points ------------------------------------------------------ */

void aic_load_init(aic_loader *loader, const aic_load_ops *ops,
                   void *context, const aic_device_id *device)
{
    memset(loader, 0, sizeof(*loader));
    loader->ops = ops;
    loader->context = context;
    loader->device = device;
}

aic_load_status aic_load(aic_loader *l)
{
    int sdio, pcie;

    if (!l->device || !aic_chip_get(l->device->chip))
        return AIC_LOAD_UNSUPPORTED;
    sdio = l->device->bus == AIC_BUS_SDIO;
    pcie = l->device->bus == AIC_BUS_PCIE;
    if (!sdio && !pcie && l->device->bus != AIC_BUS_USB)
        return AIC_LOAD_UNSUPPORTED;
    if ((sdio || pcie) && l->device->stage != AIC_STAGE_ROM)
        return AIC_LOAD_UNSUPPORTED;
    /* Everything but the AIC8801 is ready as soon as its firmware runs. */
    if (l->device->stage == AIC_STAGE_RUNNING &&
        l->device->chip != AIC_CHIP_8800)
        return AIC_LOAD_OK;
    if (l->device->chip == AIC_CHIP_D80X2 && !sdio && !pcie) {
        /* Fixes receive errors at high speed, so it goes before the first
         * read. Repeating it is harmless. */
        static const masked usb2 = { 0x40800000, 0x03000042, 0x02000040 };

        TRY(write_masked(l, &usb2));
        TRY(write_word(l, 0x40800014, 0x820));
    }
    TRY(read_word(l, AIC_IDENTITY_ADDRESS, &l->identity));
    l->chip_id = (uint8_t)(l->identity >> 16);
    l->h_variant = (l->chip_id & ID_H) == ID_H;
    if (pcie)
        return l->device->chip == AIC_CHIP_D80 ? load_d80_pcie(l)
             : l->device->chip == AIC_CHIP_D80X2 ? load_d80x2_pcie(l)
             : AIC_LOAD_UNSUPPORTED;
    switch (l->device->chip) {
    case AIC_CHIP_8800:
        if (sdio)
            return load_8801_sdio(l);
        return l->device->stage == AIC_STAGE_BOOT ? load_8800(l)
                                               : prepare_8801(l);
    case AIC_CHIP_D80:
        return load_d80(l);
    case AIC_CHIP_D80X2:
        return load_d80x2(l);
    case AIC_CHIP_DCDW:
        return sdio ? load_dcdw_sdio(l) : load_dcdw(l);
    case AIC_CHIP_DLN:
        return sdio ? AIC_LOAD_UNSUPPORTED : load_dln(l);
    case AIC_CHIP_D80N:
        return sdio ? load_d80n_sdio(l) : load_d80n(l);
    default:
        return AIC_LOAD_UNSUPPORTED;
    }
}

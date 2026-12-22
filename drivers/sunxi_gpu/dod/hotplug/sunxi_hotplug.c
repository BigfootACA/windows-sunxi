/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_hotplug.h"
#include <string.h>

typedef char sunxi_edid_capacity_must_match[SUNXI_EDID_BYTES == 128u * SINK_MAX_BLOCKS ? 1 : -1];

enum {
    IH_DDC_STATUS = 0x0105,
    DDC_SLAVE = 0x7e00, DDC_OFFSET = 0x7e01,
    DDC_COMMAND = 0x7e04, DDC_DIV = 0x7e07,
    DDC_SEGMENT_ADDRESS = 0x7e08, DDC_RESET = 0x7e09,
    DDC_SEGMENT = 0x7e0a, DDC_SS_TIMING = 0x7e0b, DDC_DATA = 0x7e20,
    DDC_ERROR = 1, DDC_DONE = 2, DDC_STATUS_BITS = DDC_ERROR | DDC_DONE,
    DDC_READ_8 = 4, DDC_READ_8_SEGMENT = 8,
    EDID_ADDRESS = 0x50, EDDC_ADDRESS = 0x30,
    DEBOUNCE_MS = 100, CHUNK_MS = 32, BLOCK_MS = 400, OBSERVATION_MS = 3500
};

enum transfer {
    TRANSFER_OK, TRANSFER_RETRY, TRANSFER_ABORT
};

struct observation {
    uint64_t start;
    uint64_t token;
    uint8_t timing[4];
};

static void publish_state(SUNXI_HOTPLUG_ENGINE *engine, const SUNXI_HOTPLUG_IO *io)
{
    engine->snapshot.generation = engine->link.generation;
    engine->snapshot.connected = engine->link.connected;
    io->publish(io->context, &engine->snapshot);
}

static void clear_descriptor(SUNXI_HOTPLUG_ENGINE *engine)
{
    engine->snapshot.pending = false;
    engine->snapshot.length = 0;
    engine->snapshot.modes = 0;
    memset(engine->snapshot.edid, 0, sizeof(engine->snapshot.edid));
}

static bool sample(SUNXI_HOTPLUG_ENGINE *engine, const SUNXI_HOTPLUG_IO *io)
{
    if (engine->unavailable || engine->link.disabled || io->cancelled(io->context))
        return false;

    struct sink_link *link = &engine->link;
    uint8_t phy = io->read8(io->context, SUNXI_HDMI_PHY_STATUS);
    uint8_t mute = io->read8(io->context, SUNXI_HDMI_IH_MUTE);

    if (phy == UINT8_MAX || mute == UINT8_MAX || (mute & 3u) != 3u) {
        engine->unavailable = true;
        link->disabled = true;
        link->connected = false;
        clear_descriptor(engine);
        publish_state(engine, io);
        return false;
    }

    uint64_t generation = link->generation;
    bool connected = link->connected;
    sink_sample(link, (phy & SUNXI_HDMI_PHY_HPD) != 0, io->now_ms(io->context), DEBOUNCE_MS);
    if (link->generation >= engine->generation_limit) {
        link->disabled = true;
        link->connected = false;
    }
    if (generation != link->generation || connected != link->connected || link->disabled) {
        engine->completed = false;
        clear_descriptor(engine);
        engine->snapshot.pending = link->connected;
        publish_state(engine, io);
    }
    return !link->disabled;
}

static bool before(const SUNXI_HOTPLUG_IO *io, uint64_t start, unsigned budget)
{
    uint64_t now = io->now_ms(io->context);
    return now >= start && now - start < budget;
}

static void clear_status(const SUNXI_HOTPLUG_IO *io)
{
    io->write8(io->context, IH_DDC_STATUS, DDC_STATUS_BITS);
}

static bool read_timing(const SUNXI_HOTPLUG_IO *io, struct observation *read)
{
    if (io->read8(io->context, DDC_DIV) != 0)
        return false;
    for (unsigned i = 0; i < sizeof(read->timing); ++i)
        read->timing[i] = io->read8(io->context, DDC_SS_TIMING + i);

    return (read->timing[0] || read->timing[1]) &&
           (read->timing[2] || read->timing[3]);
}

/* Cancel a command while the caller still retains this clocked MMIO. Only the
   internal DDC master is reset. Reapply and verify the inherited SCL state. */
static bool reset_ddc(const SUNXI_HOTPLUG_IO *io, const struct observation *read)
{
    io->write8(io->context, DDC_RESET, 0);
    io->write8(io->context, DDC_DIV, 0);
    for (unsigned i = 0; i < sizeof(read->timing); ++i)
        io->write8(io->context, DDC_SS_TIMING + i, read->timing[i]);
    clear_status(io);

    struct observation actual;
    return read_timing(io, &actual) &&
           memcmp(actual.timing, read->timing, sizeof(actual.timing)) == 0;
}

static bool current(SUNXI_HOTPLUG_ENGINE *engine, const SUNXI_HOTPLUG_IO *io,
                    const struct observation *read)
{
    return sample(engine, io) && sink_read_token(&engine->link) == read->token;
}

static enum transfer read_chunk(SUNXI_HOTPLUG_ENGINE *engine,
                                const SUNXI_HOTPLUG_IO *io,
                                const struct observation *read,
                                uint64_t block_start, unsigned block,
                                unsigned offset, uint8_t *data)
{
    if (!current(engine, io, read))
        return TRANSFER_ABORT;
    if (!before(io, read->start, OBSERVATION_MS) || !before(io, block_start, BLOCK_MS))
        return TRANSFER_RETRY;

    clear_status(io);
    io->write8(io->context, DDC_SLAVE, EDID_ADDRESS);
    io->write8(io->context, DDC_OFFSET, (uint8_t)((block & 1u) * 128u + offset));
    if (block >= 2) {
        io->write8(io->context, DDC_SEGMENT_ADDRESS, EDDC_ADDRESS);
        io->write8(io->context, DDC_SEGMENT, (uint8_t)(block / 2u));
    }
    uint64_t chunk_start = io->now_ms(io->context);
    io->write8(io->context, DDC_COMMAND, block < 2 ? DDC_READ_8 : DDC_READ_8_SEGMENT);

    enum transfer result = TRANSFER_RETRY;
    for (unsigned polls = 0; polls <= CHUNK_MS; ++polls) {
        if (!current(engine, io, read)) {
            result = TRANSFER_ABORT;
            break;
        }
        if (!before(io, chunk_start, CHUNK_MS) || !before(io, block_start, BLOCK_MS) ||
            !before(io, read->start, OBSERVATION_MS))
            break;

        uint8_t status = io->read8(io->context, IH_DDC_STATUS);
        if (status == UINT8_MAX) {
            engine->unavailable = true;
            engine->link.connected = false;
            clear_descriptor(engine);
            publish_state(engine, io);
            return TRANSFER_ABORT;
        }
        status &= DDC_STATUS_BITS;
        if (status) {
            io->write8(io->context, IH_DDC_STATUS, status);
            if (status == DDC_DONE) {
                for (unsigned i = 0; i < 8; ++i)
                    data[i] = io->read8(io->context, DDC_DATA + i);
                return TRANSFER_OK;
            }
            break;
        }
        io->wait_ms(io->context, 1);
    }

    if (!engine->unavailable && !reset_ddc(io, read)) {
        engine->unavailable = true;
        engine->link.connected = false;
        clear_descriptor(engine);
        publish_state(engine, io);
        return TRANSFER_ABORT;
    }
    return result;
}

static bool read_block(SUNXI_HOTPLUG_ENGINE *engine, const SUNXI_HOTPLUG_IO *io,
                       const struct observation *read, unsigned block)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        uint64_t start = io->now_ms(io->context);
        enum transfer result = TRANSFER_OK;
        for (unsigned offset = 0; offset < 128 && result == TRANSFER_OK; offset += 8)
            result = read_chunk(engine, io, read, start, block, offset,
                                engine->pending + block * 128u + offset);
        if (result == TRANSFER_OK)
            return true;
        if (result == TRANSFER_ABORT || !before(io, read->start, OBSERVATION_MS))
            break;
    }
    return false;
}

static bool valid_base_for_extension_count(const uint8_t *data)
{
    static const uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    unsigned checksum = 0;
    for (unsigned i = 0; i < 128; ++i)
        checksum += data[i];
    return memcmp(data, header, sizeof(header)) == 0 && (checksum & 255u) == 0 &&
           data[18] == 1 && (data[19] == 3 || data[19] == 4) && (data[20] & 0x80u) &&
           data[126] < SINK_MAX_BLOCKS;
}

void SunxiHotplugEngineInit(SUNXI_HOTPLUG_ENGINE *engine, uint64_t generation_base,
                           uint64_t generation_limit)
{
    memset(engine, 0, sizeof(*engine));
    engine->link.generation = generation_base;
    engine->snapshot.generation = generation_base;
    engine->generation_limit = generation_limit;
    engine->unavailable = generation_base >= generation_limit;
}

static bool read_edid(SUNXI_HOTPLUG_ENGINE *engine, const SUNXI_HOTPLUG_IO *io,
                      struct observation *read)
{
    if (!read_timing(io, read) ||
        !read_block(engine, io, read, 0) || !valid_base_for_extension_count(engine->pending))
        return false;

    unsigned blocks = 1u + engine->pending[126];
    for (unsigned block = 1; block < blocks; ++block)
        if (!read_block(engine, io, read, block))
            return false;
    return true;
}

static bool all_checksums_valid(const uint8_t *data, size_t size)
{
    if (!size || (size % 128u) != 0u)
        return false;
    for (size_t off = 0; off < size; off += 128u) {
        unsigned sum = 0;
        for (unsigned i = 0; i < 128u; ++i)
            sum += data[off + i];
        if ((sum & 255u) != 0u)
            return false;
    }
    return true;
}

void SunxiHotplugEnginePoll(SUNXI_HOTPLUG_ENGINE *engine, const SUNXI_HOTPLUG_IO *io)
{
    if (!sample(engine, io) || engine->completed)
        return;

    struct observation read;
    read.start = io->now_ms(io->context);
    read.token = sink_read_token(&engine->link);
    if (!read.token)
        return;

    engine->completed = true;
    bool have_edid = read_edid(engine, io, &read);
    if (!current(engine, io, &read))
        return;

    engine->snapshot.pending = false;
    size_t size = (1u + engine->pending[126]) * 128u;
    if (have_edid && before(io, read.start, OBSERVATION_MS) && all_checksums_valid(engine->pending, size)) {
        if (sink_publish(&engine->link, read.token, engine->pending, size)) {
            engine->snapshot.modes = engine->link.modes;
        } else {
            engine->snapshot.modes = 0;
        }
        memcpy(engine->snapshot.edid, engine->pending, size);
        engine->snapshot.length = size;
    }
    publish_state(engine, io);
}

enum SUNXI_EDID_RESULT SunxiHotplugTakeEdid(const SUNXI_HOTPLUG_SNAPSHOT *snapshot,
    unsigned long long *generation, size_t offset, size_t length, void *buffer)
{
    if (!buffer || !length)
        return SunxiEdidInvalid;
    if (!snapshot->connected || !snapshot->generation ||
        (offset != 0 && *generation != snapshot->generation))
        return SunxiEdidAbsent;
    if (snapshot->pending)
        return SunxiEdidPending;
    if (!snapshot->length || snapshot->length > sizeof(snapshot->edid))
        return SunxiEdidAbsent;
    if (offset >= snapshot->length || length > snapshot->length - offset)
        return SunxiEdidEnd;

    memcpy(buffer, snapshot->edid + offset, length);
    *generation = snapshot->generation;
    return SunxiEdidOk;
}

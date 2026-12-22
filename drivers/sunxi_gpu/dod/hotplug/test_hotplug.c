/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_hotplug.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    STATUS = 0x105, MUTE = 0x1ff, HPD = 0x3004,
    SLAVE = 0x7e00, OFFSET = 0x7e01, COMMAND = 0x7e04,
    DIVIDER = 0x7e07, SEGA = 0x7e08, RESET = 0x7e09,
    SEG = 0x7e0a, TIMING = 0x7e0b, DATA = 0x7e20
};

struct fake {
    uint64_t now;
    uint8_t regs[SUNXI_HDMI_DDC_MIN_MMIO];
    uint8_t edid[SUNXI_EDID_BYTES];
    SUNXI_HOTPLUG_SNAPSHOT seen;
    unsigned commands, segmented, resets, publications, data_offset;
    unsigned error_at, timeout_at, abort_after_command;
    bool pending, stopped, detach, frozen;
};

static void expect(bool result, const char *failure)
{
    if (!result) {
        fprintf(stderr, "FAIL: %s\n", failure);
        exit(EXIT_FAILURE);
    }
}

static uint8_t rd(void *context, unsigned reg)
{
    struct fake *f = context;
    switch (reg) {
    case HPD: case MUTE: case STATUS: case DIVIDER:
        return f->regs[reg];
    default:
        if (reg >= TIMING && reg < TIMING + 4)
            return f->regs[reg];
        expect(reg >= DATA && reg < DATA + 8, "unexpected MMIO read");
        expect(!f->pending && f->data_offset + reg - DATA < sizeof(f->edid),
               "premature or out-of-range data read");
        return f->edid[f->data_offset + reg - DATA];
    }
}

static void wr(void *context, unsigned reg, uint8_t val)
{
    struct fake *f = context;
    switch (reg) {
    case STATUS:
        expect(val != 0 && (val & ~3u) == 0, "only DDC DONE/ERROR W1C");
        f->regs[reg] &= (uint8_t)~val;
        return;
    case RESET:
        expect(val == 0, "only assert the local DDC reset");
        f->resets++;
        f->pending = false;
        memset(f->regs + TIMING, 0, 4);
        break;
    case COMMAND:
        expect(!f->pending, "new command before previous transfer was drained");
        expect(f->regs[SLAVE] == 0x50 && (val == 4 || val == 8), "only EDID read commands");
        f->commands++;
        if (val == 8) {
            expect(f->regs[SEGA] == 0x30 && f->regs[SEG] > 0, "E-DDC segment addressed");
            f->segmented++;
        }
        f->data_offset = f->regs[OFFSET] + (val == 8 ? 256u * f->regs[SEG] : 0);
        f->pending = true;
        break;
    case SLAVE: case OFFSET: case SEGA: case SEG: case DIVIDER:
    case TIMING: case TIMING + 1: case TIMING + 2: case TIMING + 3:
        break;
    default:
        expect(false, "unexpected MMIO write");
    }
    f->regs[reg] = val;
}

static uint64_t now(void *context)
{
    return ((struct fake *)context)->now;
}

static bool stopped(void *context)
{
    return ((struct fake *)context)->stopped;
}

static void wait(void *context, unsigned ms)
{
    struct fake *f = context;
    if (!f->frozen)
        f->now += ms;
    if (!f->pending)
        return;
    if (f->commands == f->abort_after_command) {
        if (f->detach)
            f->regs[HPD] = 0;
        else
            f->stopped = true;
        return;
    }
    if (f->commands != f->timeout_at) {
        f->regs[STATUS] = f->commands == f->error_at ? 3 : 2;
        f->pending = false;
    }
}

static void pub(void *context, const SUNXI_HOTPLUG_SNAPSHOT *snapshot)
{
    struct fake *f = context;
    f->seen = *snapshot;
    f->publications++;
}

static void checksum(uint8_t *block)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < 127; ++i)
        sum += block[i];
    block[127] = (uint8_t)(0u - sum);
}

static void setup(struct fake *f, SUNXI_HOTPLUG_ENGINE *engine, unsigned extensions)
{
    memset(f, 0, sizeof(*f));
    SunxiHotplugEngineInit(engine, 50, 100);
    memset(f->edid + 1, 255, 6);
    f->edid[18] = 1;
    f->edid[19] = 4;
    f->edid[20] = 128;
    f->edid[126] = (uint8_t)extensions;
    checksum(f->edid);
    for (unsigned i = 1; i < 8; ++i) {
        uint8_t *b = f->edid + i * 128u;
        b[0] = 2;
        b[1] = 3;
        b[2] = 6;
        b[4] = 0x41;
        b[5] = i == 1 ? 4 : 16;
        checksum(b);
    }
    f->regs[MUTE] = 3;
    f->regs[HPD] = 2;
    f->regs[TIMING + 1] = 10;
    f->regs[TIMING + 3] = 11;
}

static void attach(SUNXI_HOTPLUG_ENGINE *engine, struct fake *f,
                   const SUNXI_HOTPLUG_IO *io)
{
    SunxiHotplugEnginePoll(engine, io);
    expect(f->commands == 0, "DDC must wait for debounce");
    f->now += 99;
    SunxiHotplugEnginePoll(engine, io);
    expect(f->commands == 0, "DDC must wait through the debounce boundary");
    f->now++;
    SunxiHotplugEnginePoll(engine, io);
}

int main(void)
{
    struct fake f;
    SUNXI_HOTPLUG_ENGINE engine;
    const SUNXI_HOTPLUG_IO io = {&f, rd, wr, now, stopped, wait, pub};

    setup(&f, &engine, 3);
    f.regs[STATUS] = 3; /* Pre-existing latch may neither complete nor poison a read. */
    attach(&engine, &f, &io);
    expect(f.commands == 64 && f.segmented == 32 && f.resets == 0, "blocks 0–3 routing");
    expect(f.seen.connected && f.seen.length == 512 && f.seen.modes == 3 &&
           !memcmp(f.seen.edid, f.edid, 512), "exact verified raw EDID publication");
    unsigned long long descriptor_generation = 0;
    uint8_t descriptor[133];
    memset(descriptor, 0x7a, sizeof(descriptor));
    expect(SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 0, 128, descriptor) == SunxiEdidOk &&
           !memcmp(descriptor, f.edid, 128) && descriptor[128] == 0x7a,
           "base block and caller buffer boundary");
    expect(SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 126, 131, descriptor) == SunxiEdidOk &&
           !memcmp(descriptor, f.edid + 126, 131) && descriptor[131] == 0x7a,
           "unaligned offset and extension-spanning fragment");
    expect(SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 511, 2, descriptor) == SunxiEdidEnd &&
           SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, SIZE_MAX, 1, descriptor) == SunxiEdidEnd &&
           SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 0, SIZE_MAX, descriptor) == SunxiEdidEnd &&
           SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 0, 0, descriptor) == SunxiEdidInvalid,
           "empty, overflowing and out-of-range requests");
    uint64_t old = f.seen.generation;
    SunxiHotplugEnginePoll(&engine, &io);
    expect(f.commands == 64, "one acquisition per attachment");
    f.regs[HPD] = 0;
    SunxiHotplugEnginePoll(&engine, &io);
    expect(!f.seen.connected && f.seen.generation != old && !f.seen.length &&
           !f.seen.modes && !f.seen.edid[1], "drop revokes bytes and generation");
    expect(SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 128, 128, descriptor) == SunxiEdidAbsent,
           "descriptor unavailable immediately after observed detach");
    f.regs[HPD] = 2;
    SunxiHotplugEnginePoll(&engine, &io);
    f.now += 100;
    SunxiHotplugEnginePoll(&engine, &io);
    expect(SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 128, 128, descriptor) == SunxiEdidAbsent &&
           SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 0, 128, descriptor) == SunxiEdidOk &&
           SunxiHotplugTakeEdid(&f.seen, &descriptor_generation, 128, 128, descriptor) == SunxiEdidOk,
           "old fragment cannot be joined across a detach/reattach epoch");
    SunxiHotplugEngineInit(&engine, 100, 150);
    expect(SunxiHotplugTakeEdid(&engine.snapshot, &descriptor_generation, 0, 128, descriptor) == SunxiEdidAbsent,
           "a new D0 epoch starts with no published descriptor");

    setup(&f, &engine, 7);
    attach(&engine, &f, &io);
    expect(f.commands == 128 && f.segmented == 96 && f.regs[SEG] == 3 &&
           f.seen.length == SUNXI_EDID_BYTES,
           "maximum EDID reaches both blocks of final segment");

    setup(&f, &engine, 0);
    f.error_at = 4;
    attach(&engine, &f, &io);
    expect(f.resets == 1 && f.commands == 20 && f.seen.length == 128,
           "DONE+ERROR retries whole block after local reset");

    setup(&f, &engine, 0);
    f.timeout_at = 1;
    attach(&engine, &f, &io);
    expect(f.resets == 1 && f.commands == 17 && f.seen.length == 128 && f.now <= 149,
           "inflight timeout drains local DDC before retry");

    setup(&f, &engine, 0);
    f.timeout_at = 1;
    f.frozen = true;
    attach(&engine, &f, &io);
    expect(f.commands <= 17 && f.resets == 1, "fallback poll limit with a frozen clock");

    setup(&f, &engine, 2);
    f.abort_after_command = 18;
    f.detach = true;
    attach(&engine, &f, &io);
    expect(f.commands == 18 && !f.seen.connected && f.seen.length == 0 && f.resets == 1,
           "detach mid-extension cancels and invalidates");
    f.regs[HPD] = 2;
    f.abort_after_command = 0;
    SunxiHotplugEnginePoll(&engine, &io);
    f.now += 100;
    SunxiHotplugEnginePoll(&engine, &io);
    expect(f.seen.connected && f.seen.length == 384 && f.seen.generation == 53,
           "new generation acquires after debounce");

    setup(&f, &engine, 0);
    f.abort_after_command = 2;
    attach(&engine, &f, &io);
    expect(f.commands == 2 && f.stopped && f.seen.length == 0 && f.resets == 1 && !f.pending,
           "stop drains pending transaction and cannot publish partial EDID");

    setup(&f, &engine, 1);
    f.edid[255]++;
    attach(&engine, &f, &io);
    expect(f.seen.connected && f.commands == 32 && !f.seen.length && !f.seen.pending,
           "bad extension checksum suppresses every byte");

    setup(&f, &engine, 8);
    attach(&engine, &f, &io);
    expect(f.commands == 16 && f.seen.connected && !f.seen.length,
           "extension count is checked before any extension commands");

    setup(&f, &engine, 0);
    f.regs[MUTE] = 0;
    SunxiHotplugEnginePoll(&engine, &io);
    expect(!f.commands && !f.seen.connected && engine.unavailable,
           "refuse unmasked interrupt ownership");

    setup(&f, &engine, 0);
    f.regs[DIVIDER] = 8;
    attach(&engine, &f, &io);
    expect(!f.commands && f.seen.connected && !f.seen.length,
           "unverified DDC speed supplies physical HPD only");

    setup(&f, &engine, 0);
    engine.generation_limit = 51;
    SunxiHotplugEnginePoll(&engine, &io);
    expect(!f.commands && engine.link.disabled && !f.seen.length,
           "generation exhaustion silences the engine");

    SUNXI_HOTPLUG_SNAPSHOT pending = {0};
    pending.connected = true;
    pending.pending = true;
    pending.generation = 200;
    expect(SunxiHotplugTakeEdid(&pending, &descriptor_generation, 0, 128, descriptor) == SunxiEdidPending,
           "descriptor is pending while the attached generation is being acquired");
    pending.pending = false;
    expect(SunxiHotplugTakeEdid(&pending, &descriptor_generation, 0, 128, descriptor) == SunxiEdidAbsent,
           "failed or timed-out acquisition publishes stable absence");

    puts("PASS: bounded HDMI DDC, detach/stop, descriptor fragments and D0 generations");
    return EXIT_SUCCESS;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../mode_lab/sink.h"

#include "sunxi_hotplug_snapshot.h"

enum {
    SUNXI_HDMI_PHY_STATUS = 0x3004,
    SUNXI_HDMI_PHY_HPD = 0x02,
    SUNXI_HDMI_IH_MUTE = 0x01ff
};

typedef struct {
    void *context;
    uint8_t (*read8)(void *, unsigned);
    void (*write8)(void *, unsigned, uint8_t);
    uint64_t (*now_ms)(void *);
    bool (*cancelled)(void *);
    void (*wait_ms)(void *, unsigned);
    void (*publish)(void *, const SUNXI_HOTPLUG_SNAPSHOT *);
} SUNXI_HOTPLUG_IO;

typedef struct {
    struct sink_link link;
    bool completed;
    bool unavailable;
    uint64_t generation_limit;
    uint8_t pending[SUNXI_EDID_BYTES];
    SUNXI_HOTPLUG_SNAPSHOT snapshot;
} SUNXI_HOTPLUG_ENGINE;

/* A single PASSIVE_LEVEL owner serializes the engine. All buffers are owned by
   the engine. Publish copies a snapshot synchronously and cannot reenter it. */
void SunxiHotplugEngineInit(SUNXI_HOTPLUG_ENGINE *, uint64_t generation_base,
                           uint64_t generation_limit);
void SunxiHotplugEnginePoll(SUNXI_HOTPLUG_ENGINE *, const SUNXI_HOTPLUG_IO *);

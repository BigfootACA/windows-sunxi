#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdbool.h>
#include <stddef.h>

#define SUNXI_EDID_BYTES (128u * 8u)
#define SUNXI_HDMI_DDC_MIN_MMIO 0x7e28u

typedef struct {
    unsigned long long generation;
    bool connected;
    bool pending;
    size_t length;
    unsigned modes;
    unsigned char edid[SUNXI_EDID_BYTES];
} SUNXI_HOTPLUG_SNAPSHOT;

enum SUNXI_EDID_RESULT {
    SunxiEdidOk, SunxiEdidInvalid, SunxiEdidAbsent, SunxiEdidPending, SunxiEdidEnd
};

/* A successful offset-zero request begins a descriptor sequence. */
enum SUNXI_EDID_RESULT SunxiHotplugTakeEdid(const SUNXI_HOTPLUG_SNAPSHOT *snapshot,
    unsigned long long *generation, size_t offset, size_t length, void *buffer);

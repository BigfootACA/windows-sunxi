/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The networks heard by a scan, collected for one indication to the system.
 * No allocation and no OS calls; the host tests use it as it is.
 */
#pragma once
#include "../core/aic_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_BSS_ENTRIES = 16, /* per indication */
    AIC_BSS_BODIES = 24576,
    AIC_BSS_HEADER = 24, /* the 802.11 header, not part of a body */
    AIC_BSS_FIXED = 12   /* timestamp, beacon interval, capabilities */
};

typedef struct {
    uint8_t bssid[AIC_ETH_ALEN];
    uint8_t band; /* AIC_BAND_* */
    uint8_t channel;
    int8_t rssi; /* dBm, of the latest frame */
    /* Offset and length in bodies; length 0: not received. A body starts at
     * the timestamp. */
    uint16_t beacon, beacon_length;
    uint16_t response, response_length;
} aic_bss;

typedef struct {
    size_t count, used;
    aic_bss entries[AIC_BSS_ENTRIES];
    uint8_t bodies[AIC_BSS_BODIES];
} aic_bss_list;

void aic_bss_reset(aic_bss_list *list);
/*
 * 1: stored. 0: no room; report the list, reset it and add again. -1: neither
 * a beacon nor a probe response, malformed, or on a channel that is not in the
 * table. A frame is heard on neighbouring channels as well, so the channel it
 * names counts before the one it was received on.
 */
int aic_bss_add(aic_bss_list *list, const aic_scan_result *result,
                const aic_channel *channels, size_t channel_count);
/* The system's scale: 0 at -100 dBm, 100 from -50 dBm. */
uint32_t aic_link_quality(int rssi);

#ifdef __cplusplus
}
#endif

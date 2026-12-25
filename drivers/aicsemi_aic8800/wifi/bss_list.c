/* SPDX-License-Identifier: GPL-2.0-only */
#include "bss_list.h"
#include "../core/aic_sta.h"
#include <string.h>

enum {
    SUBTYPE_BEACON = 0x80,
    SUBTYPE_PROBE_RESPONSE = 0x50,
    ELEMENT_DS = 3,
    ELEMENT_HT_OPERATION = 61
};

void aic_bss_reset(aic_bss_list *list)
{
    list->count = 0;
    list->used = 0;
}

/* The channel the access point names, or 0. */
static uint8_t named_channel(const uint8_t *body, size_t length)
{
    size_t at = AIC_BSS_FIXED;
    uint8_t channel = 0;

    while (at + 2 <= length && at + 2 + body[at + 1] <= length) {
        if (body[at] == ELEMENT_DS && body[at + 1] == 1)
            return body[at + 2];
        if (body[at] == ELEMENT_HT_OPERATION && body[at + 1] >= 1)
            channel = body[at + 2];
        at += 2 + (size_t)body[at + 1];
    }
    return channel;
}

static int known_channel(const aic_channel *channels, size_t count,
                         uint8_t band, uint8_t number)
{
    size_t i;

    for (i = 0; i < count; i++)
        if (channels[i].band == band &&
            !(channels[i].flags & AIC_CHANNEL_DISABLED) &&
            aic_channel_number(channels[i].frequency) == number)
            return 1;
    return 0;
}

int aic_bss_add(aic_bss_list *list, const aic_scan_result *result,
                const aic_channel *channels, size_t channel_count)
{
    const uint8_t *frame = result->frame, *body;
    size_t length, i;
    uint8_t channel, subtype;
    uint16_t *offset, *stored;
    aic_bss *bss = NULL;
    int fresh = 0;

    if (!frame || result->frame_length < AIC_BSS_HEADER + AIC_BSS_FIXED)
        return -1;
    subtype = frame[0] & 0xfc;
    if (subtype != SUBTYPE_BEACON && subtype != SUBTYPE_PROBE_RESPONSE)
        return -1;
    body = frame + AIC_BSS_HEADER;
    length = result->frame_length - AIC_BSS_HEADER;
    if (length > AIC_BSS_BODIES)
        return -1;
    channel = named_channel(body, length);
    if (!known_channel(channels, channel_count, result->band, channel))
        channel = aic_channel_number(result->frequency);
    if (!known_channel(channels, channel_count, result->band, channel))
        return -1;

    for (i = 0; i < list->count && !bss; i++)
        if (!memcmp(list->entries[i].bssid, frame + 16, AIC_ETH_ALEN) &&
            list->entries[i].band == result->band)
            bss = &list->entries[i];
    if (!bss) {
        if (list->count == AIC_BSS_ENTRIES)
            return 0;
        bss = &list->entries[list->count];
        memset(bss, 0, sizeof(*bss));
        memcpy(bss->bssid, frame + 16, AIC_ETH_ALEN);
        bss->band = result->band;
        fresh = 1;
    }
    offset = subtype == SUBTYPE_BEACON ? &bss->beacon : &bss->response;
    stored = subtype == SUBTYPE_BEACON ? &bss->beacon_length
                                       : &bss->response_length;
    if (length > *stored) {
        if (length > AIC_BSS_BODIES - list->used)
            return 0;
        *offset = (uint16_t)list->used;
        list->used += length;
    }
    memcpy(list->bodies + *offset, body, length);
    *stored = (uint16_t)length;
    bss->channel = channel;
    bss->rssi = result->rssi;
    if (fresh)
        list->count++;
    return 1;
}

uint32_t aic_link_quality(int rssi)
{
    int quality = 2 * (rssi + 100);

    return quality < 0 ? 0u : quality > 100 ? 100u : (uint32_t)quality;
}

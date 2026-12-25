/* SPDX-License-Identifier: GPL-2.0-only */
#include "../core/aic_sta.h"
#include "../wifi/bss_list.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static aic_channel channels[AIC_SCAN_CHANNEL_MAX];
static size_t channel_count;
static aic_bss_list list;
static uint8_t frame[2048];

/* A frame of 36 fixed bytes, the SSID "net", padding, and one element. */
static aic_scan_result make(uint8_t subtype, uint8_t last, uint16_t frequency,
                            uint8_t element, uint8_t channel, size_t padding)
{
    aic_scan_result r;
    size_t n = 36;

    memset(frame, 0, sizeof(frame));
    frame[0] = subtype;
    memset(frame + 16, 2, 5);
    frame[21] = last;
    frame[24] = 0xaa; /* the timestamp: first byte of the body */
    memcpy(frame + n, "\0\3net", 5);
    n += 5;
    while (padding) {
        size_t part = padding > 255 ? 255 : padding;

        frame[n] = 221;
        frame[n + 1] = (uint8_t)part;
        n += 2 + part;
        padding -= part;
    }
    if (element) {
        frame[n] = element;
        frame[n + 1] = element == 61 ? 22 : 1;
        frame[n + 2] = channel;
        n += 2 + frame[n + 1];
    }
    memset(&r, 0, sizeof(r));
    r.frequency = frequency;
    r.band = frequency < 3000 ? AIC_BAND_2G4 : AIC_BAND_5G;
    r.rssi = -60;
    r.frame = frame;
    r.frame_length = n;
    return r;
}

static int add(aic_scan_result r)
{
    return aic_bss_add(&list, &r, channels, channel_count);
}

int main(void)
{
    aic_scan_result r;
    size_t used;
    int i;

    channel_count = aic_channels_world(channels, AIC_SCAN_CHANNEL_MAX);
    assert(channel_count > 14);
    aic_bss_reset(&list);

    /* Heard on channel 5, sent on 6. */
    assert(add(make(0x80, 1, 2432, 3, 6, 0)) == 1);
    assert(list.count == 1 && list.entries[0].channel == 6);
    assert(list.entries[0].band == AIC_BAND_2G4 && list.entries[0].rssi == -60);
    assert(list.entries[0].beacon_length == 12 + 5 + 3);
    assert(list.bodies[list.entries[0].beacon] == 0xaa);
    assert(!list.entries[0].response_length);

    /* The same network again: one entry, both frames; a repetition that is
     * not longer needs no room. */
    assert(add(make(0x50, 1, 2437, 3, 6, 20)) == 1);
    assert(list.count == 1 && list.entries[0].response_length == 42);
    used = list.used;
    r = make(0x80, 1, 2437, 3, 6, 0);
    r.rssi = -40;
    assert(add(r) == 1);
    assert(list.used == used && list.entries[0].rssi == -40);
    assert(add(make(0x80, 1, 2437, 3, 6, 30)) == 1);
    assert(list.count == 1 && list.used == used + 52);
    assert(list.entries[0].beacon_length == 52);

    /* 5 GHz: the HT operation element names the primary channel. */
    assert(add(make(0x80, 2, 5200, 61, 36, 0)) == 1);
    assert(list.count == 2 && list.entries[1].channel == 36);
    /* No element, and one that names nonsense: the receive channel. */
    assert(add(make(0x80, 3, 5180, 0, 0, 0)) == 1);
    assert(list.entries[2].channel == 36);
    assert(add(make(0x80, 4, 2412, 3, 77, 0)) == 1);
    assert(list.entries[3].channel == 1);

    /* Not for the list. */
    assert(add(make(0x40, 5, 2412, 3, 1, 0)) == -1); /* probe request */
    assert(add(make(0x80, 5, 2484, 3, 14, 0)) == -1); /* disabled */
    assert(add(make(0x80, 5, 5000, 0, 0, 0)) == -1);
    r = make(0x80, 5, 2412, 3, 1, 0);
    r.frame_length = 35;
    assert(add(r) == -1);
    r.frame = NULL;
    assert(add(r) == -1);
    /* An element that runs over the end is not read. */
    r = make(0x80, 5, 2412, 3, 6, 0);
    r.frame_length--;
    assert(add(r) == 1 && list.entries[4].channel == 1);
    assert(list.count == 5);

    /* Full by number; nothing is lost when the caller starts over. */
    for (i = 6; list.count < AIC_BSS_ENTRIES; i++)
        assert(add(make(0x80, (uint8_t)i, 2412, 3, 1, 0)) == 1);
    r = make(0x80, 200, 2412, 3, 1, 0);
    assert(add(r) == 0 && list.count == AIC_BSS_ENTRIES);
    aic_bss_reset(&list);
    assert(add(r) == 1 && list.count == 1);

    /* Full by size; a refused network leaves no entry behind. */
    aic_bss_reset(&list);
    for (i = 0; i < AIC_BSS_ENTRIES; i++)
        if (add(make(0x80, (uint8_t)i, 2412, 3, 1, 1900)) != 1)
            break;
    assert(i == 12 && list.count == 12 && list.used <= AIC_BSS_BODIES);

    assert(aic_link_quality(-110) == 0 && aic_link_quality(-100) == 0);
    assert(aic_link_quality(-70) == 60 && aic_link_quality(-50) == 100);
    assert(aic_link_quality(-20) == 100);
    puts("aic_bss: ok");
    return 0;
}

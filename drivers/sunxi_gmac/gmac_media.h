/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#define GMAC_MTU 1500u
#define GMAC_DRIVER_MAJOR 1u
#define GMAC_DRIVER_MINOR 0u

typedef enum {
    GmacDirected,
    GmacMulticast,
    GmacBroadcast,
    GmacAddressKindCount
} GMAC_ADDRESS_KIND;

typedef struct {
    GMAC_U64 Packets[GmacAddressKindCount];
    GMAC_U64 Octets[GmacAddressKindCount];
    GMAC_U64 Errors;
    GMAC_U64 Discards;
} GMAC_MEDIA_COUNTERS;

static inline GMAC_ADDRESS_KIND GmacAddressKind(const GMAC_U8 *address)
{
    if (!(address[0] & 1u)) return GmacDirected;
    for (unsigned i = 0; i < 6; ++i) {
        if (address[i] != 255u) return GmacMulticast;
    }
    return GmacBroadcast;
}

static inline void GmacCountFrame(GMAC_MEDIA_COUNTERS *counters, GMAC_ADDRESS_KIND kind,
    GMAC_U32 octets)
{
    ++counters->Packets[kind];
    counters->Octets[kind] += octets;
}

static inline GMAC_U64 GmacMediaSum(const GMAC_U64 values[GmacAddressKindCount])
{
    return values[GmacDirected] + values[GmacMulticast] + values[GmacBroadcast];
}

static inline unsigned GmacCounterBytes(unsigned capacity)
{
    if (capacity >= 8u) return 8u;
    return capacity >= 4u ? 4u : 0u;
}

static inline GMAC_BOOL GmacSameLink(const GMAC_LINK *a, const GMAC_LINK *b)
{
    return a->Mbps == b->Mbps && (!a->Mbps || a->FullDuplex == b->FullDuplex);
}

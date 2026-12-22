/* SPDX-License-Identifier: GPL-2.0-or-later */
// Host-only reader for the V83 identity-map coefficient records emitted
// by the tile path. This is not a decoder for arbitrary compiler NBGs.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../sunxi_npu_mcdm_uapi.h"

typedef struct V83_DECODED {
    int8_t Weight[SUNXI_WIDE_WEIGHTS];
    int32_t CenteredBias;
    uint32_t Taps;
} V83_DECODED;

typedef struct V83_BITS {
    const uint8_t *data;
    uint32_t end, next;
} V83_BITS;

static inline uint32_t V83Word(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}

// Field widths never exceed seven. A field crossing a byte boundary
// consumes exactly two bytes, including for a non-byte-aligned last field.
static inline bool V83Take(V83_BITS *s, unsigned width, unsigned *result)
{
    if (width > 7 || width > s->end - s->next) return false;
    if (!width) { *result = 0; return true; }
    const unsigned start = s->next >> 3, shift = s->next & 7u;
    unsigned value = s->data[start];
    if (shift+width > 8) value |= (unsigned)s->data[start+1] << 8;
    s->next += width;
    *result = (value >> shift) & ((1u<<width)-1u);
    return true;
}

// Symbols with prefix 2 have an extension in the following pair.
// Magnitude tails arrive two pairs after their prefixes.
static inline bool V83Symbol(V83_BITS *s, unsigned tag, int *result)
{
    const unsigned prefix = tag & 7u;
    if (prefix == 0 || prefix == 1 || prefix == 4 || prefix == 5) {
        *result = prefix < 4 ? (int)prefix : 3-(int)prefix;
        return true;
    }
    unsigned tail, sign, magnitude;
    if (tag == 10 || tag == 26) {
        if (!V83Take(s,4,&tail)) return false;
        magnitude = 16u + tail;
        sign = tag >> 4;
    } else {
        unsigned width;
        switch (tag) {
        case 7: width = 2; break;
        case 3: width = 3; break;
        case 6: width = 4; break;
        case 18: width = 6; break;
        case 2: width = 7; break;
        default: return false;
        }
        if (!V83Take(s,width,&tail)) return false;
        sign = tail & 1u;
        magnitude = (1u << (width-1u)) + (tail >> 1);
    }
    *result = sign ? -1-(int)magnitude : (int)magnitude;
    return true;
}

static inline bool V83Decode(const void *buffer, size_t size, unsigned depth, V83_DECODED *out)
{
    if (!buffer || !out || !depth || depth > SUNXI_WIDE_CHANNELS || size < 192) return false;
    const uint8_t *raw = (const uint8_t *)buffer;
    const uint32_t length = V83Word(raw+28);
    const uint32_t taps = 9u*depth;
    if (!length || length > (taps + 7u)*12u) return false;
    const uint32_t payload = ((length+511u)/512u)*64u;
    if (size < 128u + payload) return false;
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned expected = i==0 ? 16u : i==5 ? 0x76543210u : i==7 ? length : 0u;
        if (V83Word(raw+4*i) != expected) return false;
    }
    const uint8_t *bias = raw+64+payload;
    for (unsigned i = 4; i < 64; ++i) if (bias[i]) return false;
    V83_BITS bits = {raw+64, length, 0};
    const unsigned pairs = 1u + (taps+1u)/2u;
    unsigned previous[2] = {0,0}, delayed[2] = {0,0};
    for (unsigned row = 0; row < pairs+2; ++row) {
        unsigned prefix[2];
        for (unsigned lane = 0; lane < 2; ++lane) {
            if (!V83Take(&bits,3,&prefix[lane])) return false;
            if (row >= pairs && prefix[lane] != ((taps & 1u) ? 4u : 0u)) return false;
        }
        for (unsigned lane = 0; lane < 2; ++lane) {
            if (previous[lane] == 2) {
                unsigned extension;
                if (!V83Take(&bits,2,&extension)) return false;
                previous[lane] |= extension << 3;
            }
        }
        for (unsigned lane = 0; lane < 2; ++lane) {
            if (row >= 2) {
                int value;
                if (!V83Symbol(&bits,delayed[lane],&value)) return false;
                const unsigned index = (row-2u)*2u + lane;
                if (index < 2 || index >= taps+2u) {
                    if (value != (index == 0 ? 1 : 0)) return false;
                } else out->Weight[index-2] = (int8_t)value;
            }
            delayed[lane] = previous[lane];
            previous[lane] = prefix[lane];
        }
    }
    if (bits.next != length) return false;
    if ((length & 7u) && (bits.data[length/8u] >> (length & 7u))) return false;
    for (unsigned i = (length+7u)/8u; i < payload; ++i) if (bits.data[i]) return false;
    const uint32_t encoded = V83Word(bias);
    memcpy(&out->CenteredBias,&encoded,4);
    out->Taps = taps;
    return true;
}

// Verification is independent of decoding. Execution consumes only
// decoded values and the descriptor, including the bias after rebasing.
static inline bool V83Matches(const V83_DECODED *decoded, const SUNXI_QCONV_WIDE *op)
{
    if (!op || !decoded || decoded->Taps != 9u*SUNXI_QCONV_CHANNELS(op) ||
        decoded->Taps > SUNXI_WIDE_WEIGHTS) return false;
    int64_t original = decoded->CenteredBias;
    for (unsigned i = 0; i < decoded->Taps; ++i) {
        if (decoded->Weight[i] != (int)op->Filter[i]-128) return false;
        original -= decoded->Weight[i] * (128-(int)op->InputZero);
    }
    return (uint32_t)original == op->BiasBits;
}

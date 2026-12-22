/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "decode_v83.h"
#include "../vip_v83.h"

static uint32_t arena[VIP_ARENA_BYTES/4];
static uint8_t *const encoded = (uint8_t *)arena + VIP_COEF_OFFSET;
static SUNXI_QCONV_WIDE op;
static VIP_COEFF_CACHE cache;
static V83_DECODED decoded;
static unsigned trials;
static uint64_t prefixHash = UINT64_C(14695981039346656037);

static size_t Verify(void)
{
    assert(Vip83PrepareCached(arena,&op,9,0xa5,&cache));
    const unsigned depth = SUNXI_QCONV_CHANNELS(&op);
    const unsigned bits = V83Word(encoded+28);
    const size_t active = 128u + ((bits+511u)/512u)*64u;
    assert(active <= 4096 && V83Decode(encoded,active,depth,&decoded));
    assert(V83Matches(&decoded,&op));
    for (size_t j = 0; j < active; ++j) {
        prefixHash ^= encoded[j];
        prefixHash *= UINT64_C(1099511628211);
    }
    ++trials;
    return active;
}

static void Pairs(void)
{
    op.Width = op.Height = 3;
    op.InputZero = 113;
    op.FilterZero = 128;
    op.ScaleBits = 0x3f800000;
    op.BiasBits = (uint32_t)-37;
    for (unsigned i = 0; i < 256; ++i) {
        for (unsigned j = 0; j < 256; ++j) {
            const uint8_t first = (uint8_t)i, second = (uint8_t)j;
            const uint8_t weights[] = {first,second,0,255,second,first,128,127,second};
            memcpy(op.Filter,weights,sizeof(weights));
            Verify();
            assert(decoded.Weight[0] == (int)i-128 && decoded.Weight[1] == (int)j-128);
        }
    }
}

static void Geometry(void)
{
    unsigned boundary = 0;
    for (unsigned depth = 1; depth <= SUNXI_WIDE_CHANNELS; ++depth) {
        op.ExtraChannels = (uint8_t)(depth-1);
        for (unsigned mode = 0; mode < 8; ++mode) {
            const unsigned margin = 9u*depth*255u*128u;
            op.BiasBits = mode & 1u ? 0x7fffffffu-margin : 0x80000000u+margin;
            op.InputZero = mode & 2u ? 255u : 0u;
            for (unsigned i = 0; i < 9*depth; ++i) {
                static const uint8_t edge[] = {0,255,127,128,1,254,64,192,111,112,143,144,95,96,159,160};
                op.Filter[i] = mode < 4 ? edge[mode] : mode == 4 ? edge[i%16] :
                    (uint8_t)(i*31u + mode*73u + (i>>2));
            }
            size_t bytes = Verify();
            boundary |= 1u << (V83Word(encoded+28)%32u);
            const uint32_t before = cache.Count;
            ++op.Input[0];
            op.ScaleBits ^= 1u;
            assert(Verify() == bytes && cache.Count == before);
            uint8_t *captured = malloc(bytes);
            assert(captured);
            memcpy(captured,encoded,bytes);
            assert(!V83Decode(captured,bytes-1,depth,&decoded));
            assert(V83Decode(captured,bytes,depth,&decoded));
            assert(V83Matches(&decoded,&op));
            free(captured);
        }
    }
    assert(boundary == UINT32_MAX);
}

static void Rebase(void)
{
    uint8_t saved[4096];
    for (unsigned depth = 1; depth <= 160; ++depth) {
        op.ExtraChannels = (uint8_t)(depth-1);
        op.InputZero = 128;
        op.BiasBits = 0;
        memset(op.Filter,depth%3 == 0 ? 0 : depth%3 == 1 ? 255 : 128,sizeof(op.Filter));
        cache.Count = 0;
        assert(Vip83PrepareCached(arena,&op,0,0xa5,&cache));
        const unsigned slot = 64u*(1u + (V83Word(encoded+28)+511u)/512u);
        assert(slot+64 <= sizeof(saved));
        memcpy(saved,encoded,sizeof(saved));
        const unsigned margin = 9u * depth * 255u * 128u;
        for (unsigned zero = 0; zero <= 255; ++zero) {
            op.InputZero = (uint8_t)zero;
            op.BiasBits = zero & 1u ? 0x80000000u + margin : 0x7fffffffu - margin;
            assert(Vip83PrepareCached(arena,&op,0,0x5a,&cache));
            assert(!memcmp(encoded,saved,slot));
            assert(!memcmp(encoded + slot+4,saved + slot+4,sizeof(saved)-slot-4));
            assert(V83Decode(encoded,4096,depth,&decoded) && V83Matches(&decoded,&op));
        }
    }
    puts("PASS 40960 cached bias changes, every input zero, signed limits, no adjacent byte changes");
}

static void Damage(void)
{
    // A bit flip can be another perfectly valid code. The comparison
    // against source weights and rebased bias must still detect it.
    const size_t bytes = Verify();
    for (size_t b = 0; b < bytes*8; ++b) {
        const uint8_t mask = (uint8_t)(1u << (b%8));
        encoded[b/8] ^= mask;
        assert(!V83Decode(encoded,bytes,SUNXI_WIDE_CHANNELS,&decoded) || !V83Matches(&decoded,&op));
        encoded[b/8] ^= mask;
    }
    assert(!V83Decode(encoded,bytes,0,&decoded));
    assert(!V83Decode(encoded,bytes,SUNXI_WIDE_CHANNELS+1,&decoded));
    for (unsigned n = 0; n < bytes; ++n)
        assert(!V83Decode(encoded,n,SUNXI_WIDE_CHANNELS,&decoded));
    printf("PASS coefficient record, %u single-bit corruptions, %u truncated sizes\n",
           (unsigned)bytes*8u, (unsigned)bytes);
}
int main(void)
{
    Pairs();
    Geometry();
    Damage();
    Rebase();
    // Frozen from the same deterministic corpus built against the r7s
    // board-tested encoder. Include header, trailing bits and bias block.
    assert(prefixHash == UINT64_C(0x068dc67b5260834e));
    printf("PASS %u V83 coefficient round trips, all byte pairs and depths, FNV1a=%016llx\n",
           trials,(unsigned long long)prefixHash);
}

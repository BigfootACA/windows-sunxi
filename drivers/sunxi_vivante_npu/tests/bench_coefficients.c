/* SPDX-License-Identifier: GPL-2.0-or-later */
// Linux CPU test only. Link this once against each version of vip_v83.c.
#include "vip_v83.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t arena[VIP_ARENA_BYTES/4];
static VIP_COEFF_CACHE cache;
static SUNXI_QCONV_WIDE op;
static uint32_t seed = 1234567;
static uint32_t RandomWord(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static void Prepare(unsigned depth, unsigned pattern)
{
    op.Width = op.Height = 3;
    op.FilterZero = 128;
    op.ExtraChannels = (uint8_t)(depth - 1u);
    op.InputZero = (uint8_t)RandomWord();
    op.BiasBits = RandomWord() & 0xffffu;
    op.ScaleBits = 0x3c000000u;
    for (unsigned i = 0; i < depth*9u; ++i) {
        unsigned value = RandomWord();
        if (pattern == 1) value = 121u + value%15u;
        if (pattern == 2 && i%9 != 4) value = 128;
        op.Filter[i] = (uint8_t)value;
    }
}

static int Emit(void)
{
    for (unsigned depth = 1; depth <= 160; ++depth) {
        for (unsigned i = 0; i < 64; ++i) {
            Prepare(depth,i%3u);
            uint32_t *page = arena + VIP_COEF_OFFSET/4;
            memset(page,0x5b,4096);
            cache.Count = 0;
            for (unsigned pass = 0; pass < 4; ++pass) {
                if (pass == 2) ++op.BiasBits;
                if (pass == 3) ++op.InputZero;
                if (!Vip83PrepareCached(arena,&op,pass,pass ? 0x5a : 0xa5,&cache)) return 1;
                if (fwrite(page,1,4096,stdout) != 4096) return 2;
            }
        }
    }
    return 0;
}

static int Measure(unsigned depth, unsigned pattern, unsigned iterations, int mode)
{
    Prepare(depth,pattern);
    if (!Vip83PrepareCached(arena,&op,0,0,&cache)) return 1;
    const clock_t start = clock();
    for (unsigned i = 0; i < iterations; ++i) {
        if (mode == 0) op.Filter[(i*37u) % (depth*9u)] ^= 1u;
        if (mode == 2) ++op.BiasBits;
        if (mode == 3) ++op.InputZero;
        if (!Vip83PrepareCached(arena,&op,1,0xa5,&cache)) return 2;
    }
    const clock_t end = clock();
    if (start == (clock_t)-1 || end <= start) return 3;
    printf("%.3f\n", 1.e9*(double)(end-start) / ((double)CLOCKS_PER_SEC * iterations));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1],"dump")) return Emit();
    if (argc != 5) return 1;
    const unsigned depth = (unsigned)atoi(argv[1]);
    const unsigned iterations = (unsigned)atoi(argv[3]);
    if (!depth || depth > 160 || !iterations || iterations > 1000000u) return 1;
    return Measure(depth,(unsigned)atoi(argv[2]),iterations,atoi(argv[4]));
}

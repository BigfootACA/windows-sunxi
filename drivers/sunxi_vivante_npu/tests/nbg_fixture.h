/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Synthetic VPMN files for host parser and transport tests ONLY. These do
// not represent runnable neural networks. Never install them on a device.
#include "../vip_nbg.h"
#include <assert.h>
#include <string.h>
#include <stdint.h>

#define TEST_NBG_BYTES 16384u
static void Put32(uint8_t *p, uint32_t x)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(x >> (8*i));
}

static inline uint8_t *Table(uint8_t *p, uint32_t table)
{
    return p + VipNbgU32(p + 376 + table*8);
}

static uint8_t *Append(uint8_t *p, uint32_t *end, uint32_t table, uint32_t bytes)
{
    Put32(p + 376 + table*8, *end);
    Put32(p + 380 + table*8, bytes);
    uint8_t *dst = p + *end;
    *end += bytes;
    assert(*end <= TEST_NBG_BYTES);
    return dst;
}

static void Port(uint8_t *t, unsigned index, unsigned output)
{
    const uint32_t formats[] = {2, 1, 3, 4, 5, 7, 8, 9, 10, 11, 12, 16, 0};
    const uint32_t format = formats[index % 13];
    Put32(t, 2);
    Put32(t + 4, 5 + 121*index + output);
    Put32(t + 8, 1);
    Put32(t + 28, format);
    Put32(t + 36, format == 2 ? 2 : 0);
    Put32(t + 44, 0x3e800000);
    Put32(t + 48, 127);
    memset(t + 52, 'A' + (int)index, 64);
}

static void Patch(uint8_t *p, unsigned offset, unsigned source, unsigned index, unsigned add)
{
    Put32(p, 1);
    Put32(p+4, offset);
    Put32(p+8, source);
    Put32(p+12, index);
    Put32(p+16, add);
    Put32(p+20, offset == 76 || offset == 84);
}

static uint32_t MakeFixture(uint8_t *p, uint32_t version, uint32_t inputs, uint32_t outputs)
{
    assert(inputs && inputs <= outputs && outputs <= VIP_NBG_MAX_PORTS);
    memset(p, 0, TEST_NBG_BYTES);
    uint32_t end = version == 0x10020 ? 648u : 592u;
    Put32(p, VIP_NBG_MAGIC);
    Put32(p+4, version);
    Put32(p+8, 0x1000003b);
    Put32(p+76, 1);
    Put32(p+80, outputs+1);
    Put32(p+84, inputs);
    Put32(p+88, outputs);
    Put32(p+92, 4);
    p[100] = 1;
    Put32(p+352, 64);
    uint8_t *in = Append(p, &end, 0, 116u*inputs);
    uint8_t *out = Append(p, &end, 1, 116u*outputs);
    for (unsigned i = 0; i < inputs; ++i) Port(in+116*i, i, 0);
    for (unsigned i = 0; i < outputs; ++i) Port(out+116*i, i, 1);
    Append(p, &end, 2, 76);
    uint8_t *ops = Append(p, &end, 3, 32*(outputs+1));
    uint8_t *desc = Append(p, &end, 6, 192*outputs);
    uint8_t *fix = Append(p, &end, 9, 40*(1+5*outputs));
    uint8_t *states = Append(p, &end, 20, 24*outputs+8);
    uint8_t *index = Append(p, &end, 26, 8*(outputs+1));
    Put32(ops, 0xffff);
    Put32(ops+20, 1);
    for (unsigned i = 0; i < outputs; ++i) {
        const unsigned src = (i+1) % inputs, dst = outputs-i-1;
        const bool last = i+1 == outputs;
        uint8_t *op = ops + (i+1)*32;
        Put32(op, 2);
        Put32(op+4, i);
        Put32(op+12, i+1);
        Put32(op+16, 1+i*5);
        Put32(op+20, 5);
        Put32(desc+192*i, 0x80000000u);
        Put32(desc+192*i+4, 1u << 19 | 1u << 6);
        Put32(desc+192*i+20, 1);
        uint8_t *entry = fix + (1+i*5)*40;
        Put32(entry+4, 20);
        Put32(entry+20, 1);
        uint32_t x, y, format;
        assert(VipNbgTensorBytes(in+116*src, &x, &format));
        assert(VipNbgTensorBytes(out+116*dst, &y, &format));
        Patch(entry+40, 24, 1, src, 0);
        Patch(entry+80, 28, 2, dst, 0);
        Patch(entry+120, 84, 1, src, (x+255u) & ~255u);
        Patch(entry+160, 76, 2, dst, (y+255u) & ~255u);
        uint8_t *s = states+24*i;
        Put32(s, 0x08010e4cu);
        Put32(s+4, 0x0493e040u);
        Put32(s+8, 0x08010e5au);
        Put32(s+12, 0x00451440u);
        Put32(s+16, 0x08010428u);
        Put32(s+20, last ? 0u : 1u);
        if (last) Put32(s+24, 0x08010429u);
        Put32(index+8*(i+1), 24*i);
        Put32(index+8*(i+1)+4, last ? 32u : 24u);
    }
    return end;
}

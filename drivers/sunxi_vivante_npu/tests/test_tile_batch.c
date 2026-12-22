/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../vip_v83.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t arena[VIP_ARENA_BYTES / 4];
static VIP_COEFF_CACHE cache;
static SUNXI_NPU_ESCAPE_BATCH batch;

static void Setup(unsigned w, unsigned h, unsigned depth, unsigned count)
{
    memset(&batch, 0, sizeof(batch));
    SUNXI_QCONV_WIDE *op = &batch.First.Conv;
    op->Width = w;
    op->Height = h;
    op->ExtraChannels = (uint8_t)(depth - 1);
    op->InputZero = 123;
    op->OutputZero = 117;
    op->FilterZero = 128;
    op->ScaleBits = 0x3f800000u;
    memset(op->Filter, 129, sizeof(op->Filter));
    batch.Count = count;
    memset(op->Input, 0x20, sizeof(op->Input));
    for (unsigned i = 1; i < count && i < SUNXI_BATCH_MAX; ++i)
        memset(batch.Extra[i - 1].Input, (int)(0x20 + i), SUNXI_QCONV_MAX_INPUT);
}

static void Reject(unsigned bytes, unsigned event)
{
    static uint32_t snapshot[VIP_ARENA_BYTES / 4];
    VIP_COEFF_CACHE saved = cache;
    memcpy(snapshot, arena, sizeof(snapshot));
    assert(!Vip83PrepareBatch(arena, &batch, bytes, event, 0xa5, &cache));
    assert(!memcmp(snapshot, arena, sizeof(snapshot)));
    assert(!memcmp(&saved, &cache, sizeof(cache)));
}

static void Check(unsigned w, unsigned h, unsigned depth, unsigned count)
{
    Setup(w, h, depth, count);
    unsigned bytes = SunxiBatchPacketBytes(count);
    unsigned logical = (w - 2) * (h - 2);
    unsigned input = w * h * depth;
    unsigned height = depth == 1 && h <= 6 ? 8u : h;
    unsigned physical = (w - 2) * (height - 2);
    unsigned stride = count > 4 ? 512 : 1024;
    assert(SunxiBatchLimit(&batch.First.Conv) == (physical > 512 ? 4u : 8u));
    if (count * stride > 4096 || physical > stride) {
        Reject(bytes, 2);
        return;
    }
    assert(bytes == offsetof(SUNXI_NPU_ESCAPE_BATCH, Extra) + (count - 1) * sizeof(batch.Extra[0]));
    // Emulate the exact captured byte count. Redzones catch indexing
    // into unsubmitted slots of the maximum-sized packet.
    SUNXI_NPU_ESCAPE_BATCH *p = malloc(bytes);
    assert(p);
    memcpy(p, &batch, bytes);
    uint8_t *base = (uint8_t *)arena;
    uint32_t *cmd = arena + VIP_CMD_OFFSET / 4;
    for (unsigned pass = 0; pass < 2; ++pass) {
        uint8_t pattern = pass ? 0x5a : 0xa5;
        unsigned event = pass ? 0 : 29;
        uint32_t sz = Vip83PrepareBatch(arena, p, bytes, event, pattern, &cache);
        assert(sz == count * 24 + 40 && sz <= 4096);
        for (unsigned i = 0; i < count; ++i) {
            const unsigned off = VIP_DESC_OFFSET + i * 192;
            const uint32_t *desc = arena + off / 4;
            assert(cmd[i*6+4] == VIP_FE_OP_LOAD_STATE(0x10a0,1));
            assert(cmd[i*6+5] == (VIP_VA(off) | (i+1 < count ? 1u : 0u)));
            assert(desc[5] == VIP_VA(VIP_COEF_OFFSET) >> 6);
            const unsigned src = desc[6] - VIP_CMD_VA + VIP_CMD_OFFSET;
            const unsigned dst = desc[7] - VIP_CMD_VA + VIP_CMD_OFFSET;
            assert(src == VIP_INPUT_OFFSET + i * SUNXI_QCONV_MAX_INPUT + (i >= 2 ? 4096u : 0u));
            assert(src + SUNXI_QCONV_MAX_INPUT <= VIP_ARENA_BYTES);
            assert(dst == VIP_OUT_OFFSET + i * stride && dst + physical <= VIP_EXTRA_OFFSET);
            assert((desc[1] >> 19) == height && desc[16] >> 16 == w * height);
            for (unsigned j = 0; j < SUNXI_QCONV_MAX_INPUT; ++j)
                assert(base[src+j] == (j < input ? (uint8_t)(0x20+i) : 123));
            for (unsigned j = 0; j < stride; ++j) assert(base[dst+j] == pattern);
            for (unsigned j = 0; j < logical; ++j)
                base[dst+j] = (uint8_t)(i*17 + j);
        }
        assert(cmd[count*6] == VIP_FE_OP_LOAD_STATE(0x10a4, 1));
        assert(cmd[sz/4-3] == (0x40 | event) && cmd[sz/4-2] == VIP_FE_OP_END);
        assert(Vip83ReadBatch(arena, p, bytes, pass != 0));
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t *out = i ? p->Extra[i-1].Output : p->First.Output;
            for (unsigned j = 0; j < logical; ++j) assert(out[j] == (uint8_t)(i*17 + j));
        }
    }
    const unsigned last = VIP_OUT_OFFSET + (count-1)*stride + logical-1;
    base[last] ^= 1;
    assert(!Vip83ReadBatch(arena, p, bytes, true));
    base[last] ^= 1;
    assert(Vip83ReadBatch(arena, p, bytes, true));
    assert(!Vip83ReadBatch(arena, p, bytes-1, false));
    free(p);
    Reject(bytes, 30);
    Reject(bytes+1, 0);
    Reject(bytes-1, 0);
}

int main(void)
{
    assert(Vip83BuildTables(arena, 0x42000000u));
    const uint32_t *stlb = arena + VIP_STLB_OFFSET/4;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned flags = i == 4 ? 7u : 3u;
        assert(stlb[i] == (0x42008000u + i*4096u + flags));
    }
    assert(stlb[8] == 2);
    assert(!SunxiBatchPacketBytes(0) && !SunxiBatchPacketBytes(1));
    assert(!SunxiBatchPacketBytes(9) && !SunxiBatchPacketBytes(UINT32_MAX));
    for (unsigned count = 2; count <= 8; ++count) {
        Check(3,3,160,count);
        Check(32,32,2,count);
        Check(32,6,1,count);
        Check(32,19,1,count);
        Check(29,21,1,count);
        Check(16,16,8,count);
        Check(9,6,36,count);
    }
    Setup(3,3,1,2);
    for (unsigned i = 0; i < SunxiBatchPacketBytes(2); ++i)
        assert(!Vip83ReadBatch(arena, &batch, i, false));
    const unsigned bytes = SunxiBatchPacketBytes(2);
    batch.Count = UINT32_MAX;
    Reject(bytes, 0);
    Setup(UINT32_MAX,32,1,2); Reject(bytes, 0);
    Setup(32,32,3,2); Reject(bytes, 0);
    Setup(3,3,161,2); Reject(bytes, 0);
    Setup(8,8,3,2); batch.First.Conv.ScaleBits = 0x7fc00000; Reject(bytes, 0);
    Setup(8,8,3,2); batch.First.Conv.FilterZero = 0; Reject(bytes, 0);
    Setup(8,8,3,2); batch.First.Conv.BiasBits = 0x7fffffff; Reject(bytes, 0);
    puts("PASS 2..8 tiles, mapping isolation, geometry, two passes, final-byte corruption and malformed packets");
    return 0;
}

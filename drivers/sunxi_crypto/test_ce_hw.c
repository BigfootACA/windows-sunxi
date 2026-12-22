/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ce_hw.h"

typedef struct {
    uint32_t regs[0x40];
} MOCK_CE;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_CE *m = (MOCK_CE *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x40u);
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_CE *m = (MOCK_CE *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x40u);
    m->regs[off / 4u] = val;
}

int main(void)
{
    SUNXI_CE_TASK_DESC desc;
    /* AES-256-CBC with 40-bit addresses */
    assert(SunxiCeBuildAesDesc(&desc, 0u, false, true, 32u,
                               0x120001000ULL, 0x120002000ULL,
                               0x120003000ULL, 0x120004000ULL, 64u));
    assert(desc.KeyAddrHi == 0x01u && desc.KeyAddrLo == 0x20001000u);
    assert(desc.DataLen == 16u); /* 64 bytes = 16 words */
    assert((desc.SymmCtl & 0x3u) == SUNXI_CE_KEYSIZE_256);
    assert(((desc.SymmCtl >> 8) & 0xFu) == SUNXI_CE_MODE_CBC);

    /* AES-128-CTR + CTR out */
    assert(SunxiCeBuildAesModeDesc(&desc, 1u, SUNXI_CE_MODE_CTR, false, 16u,
                                   0x50001000ULL, 0x50002000ULL, 0x50002100ULL,
                                   0x50003000ULL, 0x50004000ULL, 48u));
    assert(((desc.SymmCtl >> 8) & 0xFu) == SUNXI_CE_MODE_CTR);
    assert((desc.SymmCtl & SUNXI_CE_CTR_WIDTH_128) == SUNXI_CE_CTR_WIDTH_128);
    assert(desc.CtrAddrLo == 0x50002100u);

    /* AES-256-XTS (64-byte double key) */
    assert(SunxiCeBuildAesModeDesc(&desc, 0u, SUNXI_CE_MODE_XTS, true, 64u,
                                   0x50001000ULL, 0x50002000ULL, 0ULL,
                                   0x50003000ULL, 0x50004000ULL, 512u));
    assert(((desc.SymmCtl >> 8) & 0xFu) == SUNXI_CE_MODE_XTS);
    assert((desc.SymmCtl & 0x3u) == SUNXI_CE_KEYSIZE_256);
    assert(!SunxiCeBuildAesModeDesc(&desc, 0u, SUNXI_CE_MODE_XTS, false, 24u,
                                    0x50001000ULL, 0x50002000ULL, 0ULL,
                                    0x50003000ULL, 0x50004000ULL, 16u));

    /* SHA-1, SHA-256, SHA-384, SHA-512, HMAC-SHA256 */
    assert(SunxiCeHashDigestBytes(SUNXI_CE_METHOD_SHA1) == 20u);
    assert(SunxiCeHashDigestBytes(SUNXI_CE_METHOD_SHA384) == 48u);
    assert(SunxiCeHashDigestBytes(SUNXI_CE_METHOD_SHA512) == 64u);
    assert(SunxiCeBuildHashDesc(&desc, 0u, SUNXI_CE_METHOD_SHA512, 0x50001000ULL, 256u, 0x50002000ULL));
    assert((desc.Dst[0].LenAndAddrHi & 0xFFFFFFu) == 64u);

    assert(SunxiCeBuildHmacSha256Desc(&desc, 0u, 0x50000100ULL, 32u, 0x50001000ULL, 128u, 0x50002000ULL));
    assert((desc.CommonCtl & 0xFFu) == SUNXI_CE_METHOD_HMAC_SHA256);
    assert(desc.KeyAddrLo == 0x50000100u);

    /* Multi-SG packing + chaining */
    SUNXI_CE_SG_ENTRY sgs[2] = { { 0x50001000ULL, 64u }, { 0x150002000ULL, 128u } };
    assert(SunxiCePackSgList(desc.Src, sgs, 2u));
    assert((desc.Src[1].LenAndAddrHi >> 24) == 0x01u);
    assert((desc.Src[1].LenAndAddrHi & 0xFFFFFFu) == 128u);
    assert(SunxiCeChainDesc(&desc, 0x150009000ULL));
    assert((desc.CommonCtl & (1u << 31)) == 0u);
    assert(desc.NextDescHi == 0x01u && desc.NextDescLo == 0x50009000u);

    /* TRNG + MMIO submit/ack */
    assert(SunxiCeBuildTrngDesc(&desc, 0u, 0x50005000ULL, 64u));
    MOCK_CE m;
    memset(&m, 0, sizeof(m));
    SUNXI_CE_HW_IO io = { &m, MockRead, MockWrite };
    SunxiCeHwSubmit(&io, 0u, 0x150008000ULL, SUNXI_CE_TLR_HASH_TYPE);
    assert(m.regs[SUNXI_CE_REG_TSK0 / 4u] == 0x50008000u);
    assert(m.regs[SUNXI_CE_REG_TSK1 / 4u] == 0x01u);
    assert(SunxiCeHwAckFlow(&io, 0u) == 0u);
    SunxiCeHwQuiesce(&io);
    assert(m.regs[SUNXI_CE_REG_ICR / 4u] == 0u);

    printf("test_ce_hw PASS\n");
    return 0;
}

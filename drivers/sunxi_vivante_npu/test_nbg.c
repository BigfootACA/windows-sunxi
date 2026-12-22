/* SPDX-License-Identifier: GPL-2.0-or-later */
// Pass a VPMN file as argv[1]. No model data is linked into this test.
#include "vip_nbg.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    uint8_t *bytes = malloc(VIP_NBG_MAX_BLOB), *arena = calloc(1, VIP_NBG_GRAPH_BYTES);
    assert(bytes && arena);
    size_t len = fread(bytes, 1, VIP_NBG_MAX_BLOB, f);
    assert(feof(f));
    fclose(f);
    VIP_NBG_INFO info;
    assert(VipNbgReadInfo(bytes, len, &info));
    printf("%s version=%x target=%x input=%u output=%u operations=%u\n",
           argv[1], info.Version, info.Target, info.InputBytes, info.OutputBytes, info.Operations);
    assert(!VipNbgPrepare(bytes, len, 0, arena, &info));
    if (info.Target == 0x1000003b) {
        assert(VipNbgPrepare(bytes, len, info.Target, NULL, &info));
        assert(VipNbgPrepare(bytes, len, info.Target, arena, &info));
        const uint32_t count = info.CommandBytes;
        const uint32_t capacity = info.ImmutableBytes;
        assert(capacity >= VIP_NBG_COEFF && capacity <= VIP_NBG_INPUT);
        uint8_t *image = calloc(1,capacity);
        assert(image && VipNbgPrepare(bytes,len,info.Target,image,&info));
        assert(info.ImmutableBytes == capacity && !memcmp(image,arena,capacity));
        printf("PASS immutable NBG prefix %u bytes, same as full arena\n", capacity);
        free(image);
        assert(count > 0 && count < VIP_NBG_DESC && !(count & 7));
        printf("PASS relocated %u bytes of generated commands\n", count);
        for (unsigned i = 0; i < 592; ++i) assert(!VipNbgPrepare(bytes, i, info.Target, arena, &info));
        const uint32_t first = VipNbgU32(bytes + 376 + 9 * 8);
        bytes[first + 40 + 4] ^= 1;
        assert(!VipNbgPrepare(bytes, len, info.Target, arena, &info));
        bytes[first + 40 + 4] ^= 1;
        memset(bytes + first + 80 + 16, 0xff, 4);
        assert(!VipNbgPrepare(bytes, len, info.Target, arena, &info));
    }
    memset(bytes + 376 + 8, 0xff, 4);
    assert(!VipNbgReadInfo(bytes, len, &info));
    free(arena);
    free(bytes);
    return 0;
}

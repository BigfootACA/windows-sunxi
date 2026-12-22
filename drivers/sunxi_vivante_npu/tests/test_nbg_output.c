/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../vip_v83.h"
#include "../vip_nbg.h"

static uint8_t graph[VIP_NBG_GRAPH_BYTES];
static uint32_t dma[VIP_ARENA_BYTES / 4];
static uint8_t result[VIP_NBG_IO_MAX + 2];

static void NoOutput(uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes + 2u; ++i) assert(result[i] == 0xd1);
}

static void Check(uint32_t count)
{
    VIP_NBG_WRITEBACK staged = {0};
    uint8_t *output = graph + VIP_NBG_OUTPUT;
    memset(result, 0xd1, sizeof(result));
    for (uint32_t i = 0; i < count; ++i) output[i] = (uint8_t)(37u * i + 19u);
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    assert(VipNbgCaptureOutput(&staged, graph, count));
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count-1));
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    assert(VipNbgCaptureOutput(&staged, graph, count));
    assert(!VipNbgPublishOutput(&staged, graph + 1, result + 1, count));
    // Capture of a malformed request also invalidates the old snapshot.
    assert(VipNbgCaptureOutput(&staged, graph, count));
    assert(!VipNbgCaptureOutput(&staged, graph, VIP_NBG_IO_MAX + 1u));
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    NoOutput(count);

    assert(VipNbgCaptureOutput(&staged, graph, count));
    output[count - 1] ^= 1;
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    output[count - 1] ^= 1;
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    NoOutput(count);

    // A missing last store on both passes must be visible to the comparison.
    output[count - 1] = 0xa5;
    assert(VipNbgCaptureOutput(&staged, graph, count));
    output[count - 1] = 0x5a;
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    NoOutput(count);

    assert(VipNbgCaptureOutput(&staged, graph, count));
    assert(VipNbgPublishOutput(&staged, graph, result + 1, count));
    assert(!VipNbgPublishOutput(&staged, graph, result + 1, count));
    assert(result[0] == 0xd1 && result[count+1] == 0xd1);
    assert(!memcmp(result + 1, output, count));
    assert(graph[VIP_NBG_POOL] == 0x3c);
}

int main(void)
{
    assert(Vip83MapGraph(dma, 0x20000000u));
    const uint32_t base = (VIP_NBG_GRAPH_VA - VIP_CMD_VA) >> 12;
    const uint32_t *pt = dma + VIP_STLB_OFFSET/4 + base;
    for (unsigned off = VIP_NBG_OUTPUT; off < VIP_NBG_SNAPSHOT; off += 4096u)
        assert((pt[off >> 12] & 7u) == 7u);
    for (unsigned off = VIP_NBG_SNAPSHOT; off < VIP_NBG_POOL; off += 4096u)
        assert(pt[off >> 12] == 2u);
    assert((pt[VIP_NBG_POOL >> 12] & 7u) == 7u);
    graph[VIP_NBG_POOL] = 0x3c;
    const uint32_t lengths[] = {1,2,20,31,4095,4096,4097,VIP_NBG_IO_MAX-1u,VIP_NBG_IO_MAX};
    for (unsigned i = 0; i < sizeof(lengths)/sizeof(lengths[0]); ++i) Check(lengths[i]);
    puts("PASS NBG CPU-only snapshot, 9 lengths up to 256 KiB, corrupt tail, stale and short results");
}

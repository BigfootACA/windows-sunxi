/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ir_decode.h"
#include "ir_tx.h"

typedef struct {
    uint64_t next, repeat, bytes;
    int32_t data[2];
} CHUNK;

static void TestCarrier(void)
{
    IR_TX_PACKET p;
    const IR_SEGMENT pulse[] = {{true, 562}, {false, 562}};
    const uint32_t duties[] = {200, 250, 291, 292, 333, 416, 417, 500};
    for (unsigned k = 0; k < sizeof duties / sizeof duties[0]; ++k) {
        const uint32_t duty = duties[k];
        const uint32_t factor = duty <= 291 ? 4 : duty <= 416 ? 3 : 2;
        for (uint32_t hz = 20000; hz <= 60000; ++hz) {
            IR_TX_RESULT result = IrTxEncode(hz, duty, pulse, 2, &p);
            if (24000000u >= 513u * hz * factor) {
                assert(result == IrTxUnsupported && p.Length == 0);
                continue;
            }
            assert(result == IrTxOk && p.Mcr <= 255 && p.Cr == 10);
            assert(p.Glr == (0x81u | ((factor - 2u) << 5)));
            const uint32_t m = p.Mcr + 1u;
            const uint64_t want = (uint64_t)hz * factor;
            const uint64_t x = want * m;
            const uint64_t error = x > 12000000 ? x - 12000000 : 12000000 - x;
            /* Compare with both adjacent legal register settings. */
            for (uint32_t alt = m > 1 ? m - 1 : 1; alt <= 256 && alt <= m + 1; ++alt) {
                const uint64_t y = want * alt;
                const uint64_t other = y > 12000000 ? y - 12000000 : 12000000 - y;
                assert(error * alt <= other * m);
            }
        }
    }
    assert(IrTxEncode(59406,250,pulse,2,&p) == IrTxOk && p.Mcr == 50);
    assert(IrTxEncode(38000,333,pulse,2,&p) == IrTxOk && p.Mcr == 104);
}

static void TestEdges(void)
{
    IR_TX_PACKET p;
    IR_SEGMENT pulse[] = {{true, 1}, {false, 562}};
    assert(IrTxEncode(38000,333,pulse,2,&p) == IrTxUnsupported && !p.Length);
    pulse[0].duration_us = 1355; /* 127 ticks + a low idle tail */
    assert(IrTxEncode(38000,333,pulse,1,&p) == IrTxOk && p.Length == 2);
    assert(p.Fifo[0] == 255 && p.Fifo[1] == 1 && p.DurationUs == 1366);
    pulse[0].duration_us = 1365; /* 128 ticks span two FIFO bytes */
    assert(IrTxEncode(38000,333,pulse,1,&p) == IrTxOk && p.Length == 3);
    assert(p.Fifo[0] == 255 && p.Fifo[1] == 129 && p.Fifo[2] == 1);
    assert(IrTxEncode(38000,333,pulse,2,&p) == IrTxOk);
    assert(!(p.Fifo[p.Length-1] & 128u));
    assert(IrTxIdle(128,2,4) && !IrTxIdle(128,8,4) && !IrTxIdle(128,0,3));
}

int main(void)
{
    TestCarrier();
    TestEdges();
    IR_SEGMENT runs[IR_TX_MAX_RUNS];
    IR_TX_PACKET packet;
    uint32_t n;
    for (unsigned address = 0; address < 256; ++address) {
        for (unsigned command = 0; command < 256; ++command) {
            n = SunxiIrEncodeNec((uint8_t)address,(uint8_t)command,runs,IR_TX_MAX_RUNS);
            assert(n == 67);
            assert(IrTxEncode(38000,333,runs,n,&packet) == IrTxOk);
            assert(packet.Glr == 0xa1 && packet.Cr == 10 && packet.Mcr == 104);
            assert(packet.Length == 93 && packet.Fifo[92] == 1);
            unsigned pos=0, ticks=0, elapsed=0;
            for (unsigned i=0; i<n; ++i) {
                elapsed += runs[i].duration_us;
                do {
                    assert(pos < packet.Length && (packet.Fifo[pos] & 127u));
                    ticks += packet.Fifo[pos++] & 127u;
                } while (pos < packet.Length && (packet.Fifo[pos] >> 7) == runs[i].mark);
                assert(ticks == (elapsed*3u + 16u)/32u);
            }
            assert(pos == packet.Length-1);
        }
    }
    assert(IrTxEncode(20000,500,runs,67,&packet) == IrTxUnsupported);
    assert(IrTxEncode(38000,250,runs,67,&packet) == IrTxOk && packet.Glr == 0xc1);
    assert(IrTxEncode(38000,500,runs,67,&packet) == IrTxOk && packet.Glr == 0x81);
    CHUNK c[] = {{8,2,8,{562,-562}},{0,1,8,{562,-1687}}};
    const unsigned char *data=(const unsigned char *)c;
    assert(IrTxDecodeChunks(data,sizeof(c),runs,&n)==IrTxOk && n==6);
    assert(runs[5].duration_us==1687 && !runs[5].mark && runs[2].mark);
    for (size_t i=0;i<sizeof(c);i++)
        assert(IrTxDecodeChunks(data,i,runs,&n)!=IrTxOk && !n);
    c[0].next=4;
    assert(IrTxDecodeChunks(data,sizeof(c),runs,&n)==IrTxInvalid);
    c[0].next=UINT64_MAX;
    assert(IrTxDecodeChunks(data,sizeof(c),runs,&n)==IrTxInvalid);
    c[0].next=0;
    c[0].repeat=UINT64_MAX;
    assert(IrTxDecodeChunks(data,sizeof(CHUNK),runs,&n)==IrTxTooLong);
    c[0].repeat=64;
    assert(IrTxDecodeChunks(data,sizeof(CHUNK),runs,&n)==IrTxOk && n==128);
    assert(IrTxEncode(38000,333,runs,n,&packet)==IrTxOk && packet.Length==128);
    runs[0].duration_us=9000;
    assert(IrTxEncode(38000,333,runs,n,&packet)==IrTxTooLong && !packet.Length);
    c[0].data[0]=INT32_MIN;
    assert(IrTxDecodeChunks(data,sizeof(CHUNK),runs,&n)==IrTxInvalid);
    c[0].data[0]=0;
    assert(IrTxDecodeChunks(data,sizeof(CHUNK),runs,&n)==IrTxInvalid);
    assert(!IrTxIdle(127,0,8) && !IrTxIdle(128,8,8) && !IrTxIdle(128,1,0));
    assert(IrTxIdle(128,2,4));
    puts("PASS IR TX: carrier sweep, 65536 NEC frames, quantized edges, CIR chunks, FIFO bounds and idle");
    return 0;
}

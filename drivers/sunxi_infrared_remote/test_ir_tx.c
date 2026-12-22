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

int main(void)
{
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
    puts("PASS 65536 NEC frames, quantized edges, CIR chunks, FIFO bounds and idle");
    return 0;
}

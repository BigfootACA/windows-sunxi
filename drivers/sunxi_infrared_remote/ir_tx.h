/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ir_request.h"

#define IR_TX_CLOCK 12000000u
#define IR_TX_DEPTH 128u
#define IR_TX_MAX_DIRECT 4096u
#define IR_TX_MAX_RUNS 128u
#define IR_TX_IDLE 4u

typedef struct {
    uint32_t Glr, Mcr, Cr;
    uint32_t DurationUs;
    uint32_t Length;
    unsigned char Fifo[IR_TX_DEPTH];
} IR_TX_PACKET;

typedef enum {
    IrTxOk, IrTxInvalid, IrTxTooLong, IrTxUnsupported
} IR_TX_RESULT;

/* Native ARM64 IR_TRANSMIT_CHUNK. Each header consists of 3 ULONG_PTRs. */
IR_TX_RESULT IrTxDecodeChunks(const unsigned char *snapshot, size_t bytes,
                              IR_SEGMENT *runs, uint32_t *count);
IR_TX_RESULT IrTxEncode(uint32_t hz, uint32_t duty, const IR_SEGMENT *runs,
                        uint32_t count, IR_TX_PACKET *packet);
bool IrTxIdle(uint32_t freeBytes, uint32_t status, uint32_t idle);

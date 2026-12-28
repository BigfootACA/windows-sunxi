/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ir_tx.h"

static uint32_t Read32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t Read64(const unsigned char *p)
{
    return Read32(p) | ((uint64_t)Read32(p + 4) << 32);
}

IR_TX_RESULT IrTxDecodeChunks(const unsigned char *p, size_t bytes,
                              IR_SEGMENT *runs, uint32_t *count)
{
    if (!count) return IrTxInvalid;
    *count = 0;
    if (!p || !runs || bytes > IR_TX_MAX_DIRECT) return IrTxInvalid;
    uint32_t n = 0;
    for (;;) {
        if (bytes < 24) return IrTxInvalid;
        uint64_t next = Read64(p);
        uint64_t repeat = Read64(p + 8);
        uint64_t len = Read64(p + 16);
        bytes -= 24;
        p += 24;
        if (!len || len > bytes || (len & 3) || !repeat) return IrTxInvalid;
        if (next) {
            if (next < len || next > bytes || (next & 7)) return IrTxInvalid;
        } else if (bytes != len && bytes != ((len + 7) & ~7ull)) {
            return IrTxInvalid;
        }
        if (repeat > (IR_TX_MAX_RUNS - n) / (len / 4)) return IrTxTooLong;
        for (uint32_t r = 0; r < repeat; ++r) {
            for (uint32_t i = 0; i < len; i += 4) {
                uint32_t value = Read32(p + i);
                if (!value || value == 0x80000000u) return IrTxInvalid;
                bool mark = !(value & 0x80000000u);
                if (mark != ((n & 1u) == 0)) return IrTxInvalid;
                runs[n].mark = mark;
                runs[n].duration_us = mark ? value : (0u - value);
                ++n;
            }
        }
        if (!next) break;
        p += (size_t)next; /* WDK offset is relative to Data[0]. */
        bytes -= (size_t)next;
    }
    *count = n;
    return IrTxOk;
}

/* A733 User Manual v0.91 PDF pp. 1932-1934. DRMC selects the
 * low/high ratio. MCR is an eight-bit divider minus one. Compare errors
 * in carrier Hz, not in divider units: the intervals are reciprocal. */
static uint32_t CarrierDivider(uint32_t hz, uint32_t factor)
{
    const uint32_t target = hz * factor;
    uint32_t m = IR_TX_CLOCK / target;
    if (!m || m > 256u) return 0;
    const uint32_t remainder = IR_TX_CLOCK % target;
    if (m == 256u) {
        /* Retain the existing out-of-range rejection at the register limit. */
        return remainder >= (target + 1u) / 2u ? 0u : m;
    }
    if ((uint64_t)remainder * (m + 1u) > (uint64_t)(target - remainder) * m) ++m;
    return m;
}

IR_TX_RESULT IrTxEncode(uint32_t hz, uint32_t duty, const IR_SEGMENT *runs,
                        uint32_t count, IR_TX_PACKET *packet)
{
    static const IR_CAPS limits = {true,20000,60000,200,500,100000,20000,500000,250000,IR_TX_MAX_RUNS};
    uint64_t total;
    if (!packet) return IrTxInvalid;
    packet->Length = 0;
    if (count > IR_TX_MAX_RUNS) return IrTxTooLong;
    if (!IrValidate(&limits,hz,duty,runs,count,&total)) return IrTxInvalid;
    /* 12 MHz / ((DRMC+2) * (MCR+1)), independent of TCR.RCS. */
    uint32_t drmc = duty < 292 ? 2u : duty < 417 ? 1u : 0u;
    uint32_t m = CarrierDivider(hz, drmc + 2u);
    if (!m || m > 256) return IrTxUnsupported;
    packet->Glr = 0x81u | (drmc << 5);
    packet->Mcr = m - 1;
    /* Quantize absolute edges at 12 MHz / 128 (32/3 us per tick).
     * Each run is split into nonzero pieces of at most 127 ticks.
     * Reject the whole request before MMIO if it cannot fit one FIFO. */
    packet->Cr = 5u << 1;
    uint32_t n = 0, elapsed = 0, end = 0;
    for (uint32_t i = 0; i < count; ++i) {
        elapsed += runs[i].duration_us;
        uint32_t ticks = (elapsed * 3u + 16u) / 32u;
        if (ticks == end) return IrTxUnsupported;
        while (end < ticks) {
            if (n == IR_TX_DEPTH) return IrTxTooLong;
            uint32_t span = ticks - end > 127 ? 127 : ticks - end;
            packet->Fifo[n++] = (unsigned char)((runs[i].mark ? 0x80 : 0) | span);
            end += span;
        }
    }
    /* Idle adopts the last output level. Never leave the emitter high. */
    if (runs[count - 1].mark) {
        if (n == IR_TX_DEPTH) return IrTxTooLong;
        packet->Fifo[n++] = 1;
        ++end;
    }
    packet->DurationUs = (end * 32u + 2u) / 3u;
    packet->Length = n;
    return IrTxOk;
}

bool IrTxIdle(uint32_t freeBytes, uint32_t status, uint32_t idle)
{
    return freeBytes == IR_TX_DEPTH && !(status & 8u) && idle >= IR_TX_IDLE;
}

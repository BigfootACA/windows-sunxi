#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production IR TX register sequence with a deterministic clock."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2] / "drivers" / "sunxi_infrared_remote"
MOCK = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ir_tx.h"
typedef uint8_t UCHAR, *PUCHAR;
typedef uint32_t ULONG, *PULONG;
typedef uint64_t ULONGLONG;
typedef int WDFREQUEST, NTSTATUS;
typedef void VOID;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
enum { STATUS_SUCCESS = 0, STATUS_CANCELLED = -1, STATUS_DEVICE_HARDWARE_ERROR = -2,
       STATUS_IO_TIMEOUT = -3, STATUS_INVALID_BUFFER_SIZE = -4 };
static ULONG reg[256], dropped;
static unsigned sent, cancelAt, checks, stuck;
static UCHAR fifo[128];
static ULONGLONG mockTicks;
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(t,n)
#define READ_REGISTER_ULONG(p) (*(p))
#define WRITE_REGISTER_ULONG(p,v) write32((p),(v))
#define WRITE_REGISTER_UCHAR(p,v) push((p),(v))
#define KeQueryInterruptTimePrecise(p) (*(p) = mockTicks)
#define KeStallExecutionProcessor(us) (mockTicks += (us)*10)
#define KeDelayExecutionThread(m,b,p) (mockTicks -= (p)->QuadPart)
#define WdfRequestIsCanceled(r) ((void)(r), ++checks == cancelAt)
static void write32(PULONG p, ULONG value) {
    const unsigned off = (unsigned)(p - reg) * 4;
    assert(off < sizeof(reg) && value <= 255);
    if (off == dropped) return;
    if (off == 0x2c) { *p &= ~value; return; }
    if (off == 0 && (value & 2u) && stuck != 1) {
        value &= ~2u;
        reg[0x28/4] = 128;
        reg[0x14/4] = reg[0x18/4] = 0;
    }
    *p = value;
}
static void push(PUCHAR p, UCHAR value) {
    assert(p == (PUCHAR)reg + 0x80 && sent < 128 && (value & 127));
    assert(reg[0] == 0xa1 && reg[1] == 104 && reg[2] == 10);
    assert(!reg[0x24/4] && reg[0x10/4] == 4 && reg[0x30/4] == 127);
    fifo[sent++] = value;
    --reg[0x28/4];
    if (sent == 128 && stuck != 2) {
        reg[0x28/4] = 128;
        reg[0x18/4] = 4;
    }
}
"""
TESTS = r"""
static void run(ULONG drop, unsigned cancel, unsigned hang, NTSTATUS want, unsigned pushes) {
    IR_TX_DEVICE device = {0};
    IR_SEGMENT runs[128];
    for (unsigned i=0; i<128; ++i) runs[i] = (IR_SEGMENT){i%2==0, 562};
    assert(IrTxEncode(38000,333,runs,128,&device.Packet) == IrTxOk);
    device.Base = (PUCHAR)reg;
    memset(reg,0,sizeof(reg));
    if (drop == 0x0c) reg[3] = 2;
    mockTicks = 0; sent = checks = 0; stuck = hang; cancelAt = cancel; dropped = drop;
    NTSTATUS actual = Send(&device,1);
    if (actual != want) fprintf(stderr, "drop=%u cancel=%u hang=%u got=%d want=%d\n",drop,cancel,hang,actual,want);
    assert(actual == want);
    assert(!reg[0] && !reg[0x24/4] && sent == pushes);
    if (sent) assert(memcmp(device.Packet.Fifo,fifo,sent) == 0);
    if (want == STATUS_SUCCESS) assert(mockTicks >= (ULONGLONG)device.Packet.DurationUs * 10);
}
int main(void) {
    run(1,0,0,STATUS_SUCCESS,128);
    run(1,1,0,STATUS_CANCELLED,0);
    run(1,2,0,STATUS_CANCELLED,0);
    run(1,4,0,STATUS_CANCELLED,128);
    run(1,0,1,STATUS_DEVICE_HARDWARE_ERROR,0);
    run(1,0,2,STATUS_IO_TIMEOUT,128);
    const unsigned bad[] = {4, 8, 0xc, 0x10, 0x30};
    for (unsigned i = 0; i < sizeof bad/sizeof bad[0]; ++i)
        run(bad[i],0,0,STATUS_DEVICE_HARDWARE_ERROR,0);
    run(1,0,0,STATUS_SUCCESS,128);
    puts("PASS IR TX register readback, 128-byte FIFO, cancel, reset timeout and idle");
    return 0;
}
"""


def main():
    source = (ROOT / "ir_tx_device.c").read_text()
    body = source[source.index("enum {"):source.index("static NTSTATUS DecodeStatus")]
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        src = tmp / "send.c"
        src.write_text(MOCK + body + TESTS)
        out = tmp / "send"
        cc = shlex.split(os.environ.get("CC") or "cc")
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                        "-I", str(ROOT), str(src), str(ROOT / "ir_tx.c"), str(ROOT / "ir_request.c"),
                        "-o", str(out)], check=True)
        subprocess.run([out], check=True, timeout=20)


if __name__ == "__main__":
    main()

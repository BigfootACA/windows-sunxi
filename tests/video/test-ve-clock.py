#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the two PEP video clock contexts with private register storage."""
from pathlib import Path
import subprocess
import tempfile

drivers = Path(__file__).resolve().parents[2] / "drivers"
pep = drivers / "sunxi_pep"
clock = (pep / "ve_clock.c").read_text()
media = (pep / "media_opp.h").read_text()
abi = (drivers / "sunxi_cedar_ve/sunxi_ve_clock_interface.h").read_text()


def section(text, first, stop):
    start = text.index(first)
    return text[start:text.index(stop, start)]


code = r"""
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "ve_clock_policy.h"
typedef void VOID;
typedef void *PVOID, *PDEVICE_OBJECT;
typedef unsigned long ULONG;
typedef unsigned long long ULONGLONG;
typedef int FAST_MUTEX, BOOLEAN, UNICODE_STRING, LONG, NTSTATUS;
#define MAXULONG 0xffffffffu
#define FALSE 0
#define TRUE 1
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER -1
#define STATUS_DEVICE_NOT_READY -2
#define TraceLoggingWrite(...) ((void)0)
#define KeStallExecutionProcessor(t) ((void)0)
#define ExAcquireFastMutex(x) assert(++*(x)==1)
#define ExReleaseFastMutex(x) assert(--*(x)==0)
static unsigned writes, refuse;
static ULONGLONG time100ns;
#define KeQueryInterruptTime() (time100ns+=100000)
#define READ_REGISTER_ULONG(p) (*(p))
#define WRITE_REGISTER_ULONG(p,v) do { ++writes; if (!refuse) *(p)=(v); } while(0)
"""
code += section((pep / "dmc.h").read_text(), "enum { DmcLittle", "VOID DmcAttach")
code += section(abi, "typedef enum", "typedef struct {\n    INTERFACE Header")
code += section(media, "#define MEDIA_CLK_FIELDS", "static BOOLEAN MediaOppRead")
code += media[media.index("static ULONG MediaOppHz"):]
code += r"""
static ULONG votes[DmcClients];
static void DmcVote(ULONG i, ULONG value, ULONG max) {
    assert(i<DmcClients && value<=max && max==1);
    votes[i]=value;
}
"""
code += section(clock, "typedef struct {", '#include "media_clock_map.h"')
code += section(clock, "static VOID SetLevel", "static VOID Detach")
code += r"""
int main(void) {
    /* Deliberately different parents, rates and unrelated bits. */
    ULONG enc=0x83004002u, dec=0x83002002u;
    SUNXI_VE_CLOCK_STATE e={0}, d={0};
    Encoder.Reg=&enc;
    Encoder.Opp=(MEDIA_OPPS){{180000000,270000000,540000000},
                              {0x03000002,0x03000001,0x03000000},0,3};
    Encoder.State.Enabled=TRUE;
    Encoder.DmcClient=DmcVe;
    Decoder.Opp=(MEDIA_OPPS){{160000000,240000000,480000000},
                              {0x03000002,0x03000001,0x03000000},0,3};
    Decoder.State.Enabled=TRUE;
    Decoder.DmcClient=DmcVeDec;
    assert(Report(&Decoder,VeClockBegin,1920,1080,0,&d)==STATUS_DEVICE_NOT_READY);
    assert(!votes[DmcVeDec] && !writes);
    Decoder.Reg=&dec;
    assert(!Report(&Encoder,VeClockBegin,1920,1080,0,&e));
    assert(!Report(&Decoder,VeClockBegin,320,240,0,&d));
    assert(e.CurrentMHz==540 && d.CurrentMHz==240 && writes==2);
    assert(enc==0x83004000u && dec==0x83002001u && votes[DmcVe] && votes[DmcVeDec]);
    assert(!Report(&Decoder,VeClockDone,320,240,9000,&d));
    assert(!Report(&Decoder,VeClockBegin,320,240,0,&d));
    assert(d.CurrentMHz==480 && d.LastFrameMHz==240 && writes==3);
    assert(!Report(&Encoder,VeClockIdle,0,0,0,&e));
    assert(e.CurrentMHz==180 && dec==0x83002000u && !votes[DmcVe] && votes[DmcVeDec]);
    assert(!Report(&Decoder,VeClockIdle,0,0,0,&d));
    assert(d.CurrentMHz==160 && dec==0x83002002u && !votes[DmcVeDec]);
    assert(!Report(&Decoder,VeClockBegin,1920,1080,0,&d));
    assert(d.CurrentMHz==480 && d.Changes==4 && writes==6);
    /* A register changed out of band. Do not overwrite it or retain a vote. */
    dec ^= 1;
    assert(!Report(&Decoder,VeClockIdle,0,0,0,&d));
    assert(!d.Enabled && d.Errors==1 && writes==6 && !votes[DmcVeDec]);
    assert(!Report(&Decoder,VeClockBegin,1920,1080,0,&d));
    assert(!votes[DmcVeDec] && writes==6);
    refuse=1;
    assert(!Report(&Encoder,VeClockBegin,1920,1080,0,&e));
    assert(!e.Enabled && e.Errors==1 && writes==7 && !votes[DmcVe]);
    assert(enc==0x83004002u && dec==0x83002001u);
    assert(!Encoder.Lock && !Decoder.Lock);
    puts("PASS separate encoder and decoder levels, votes, idle, missing provider, mismatch and failed write");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "ve-clock"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", pep,
                    "-x", "c", "-", "-o", binary], input=code, text=True, check=True)
    subprocess.run([binary], check=True)

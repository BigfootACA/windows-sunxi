#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the VE2 driver's guard lists and comparisons on private allocations."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "drivers/sunxi_cedar_ve"
hdr = (root / "ve_enc_internal.h").read_text()
mem_source = (root / "ve_enc_mem.c").read_text()
pic_source = (root / "ve_enc_pic.c").read_text()


def section(text, start, end):
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


code = r"""
#include "ve_hw_enc_hevc.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
typedef unsigned ULONG;
typedef int BOOLEAN;
typedef size_t SIZE_T;
typedef unsigned char *PUCHAR;
#define PAGE_SIZE 4096u
#define TRUE 1
#define FALSE 0
#define STATUS_INVALID_PARAMETER 1
#define RTL_NUMBER_OF(x) (sizeof(x)/sizeof((x)[0]))
#define min(x,y) ((x)<(y)?(x):(y))
#define EncError(...) ((void)0)
#define TraceLoggingWrite(...) ((void)0)
#define RtlFillMemory(p,n,v) memset(p,v,n)
static ULONG Align(ULONG n, ULONG a) { return (n+a-1)&~(a-1); }
static size_t RtlCompareMemory(const unsigned char *a,const unsigned char *b,size_t n) {
    size_t i=0;
    while (i<n && a[i]==b[i]) ++i;
    return i;
}
"""
code += section(hdr, "enum { EncSrc,", "EncBufCount };") + "EncBufCount };\n"
code += section(hdr, "#if DBG\n#define ENC_GUARD_BYTES", "typedef struct _ENC_BUF")
code += section(hdr, "typedef struct {\n    ULONG Slot, Offset, Bytes;", "WDF_DECLARE_CONTEXT_TYPE_WITH_NAME")
code += r"""
typedef struct { PUCHAR Va; ULONG Bytes, Reserve; } ENC_BUF;
typedef struct { ENC_BUF Bufs[EncBufCount]; unsigned char GuardPage[PAGE_SIZE]; } VE_ENC_DEVICE;
"""
code += section(mem_source, "BOOLEAN EncGuardsIntact(", "/* Only completed, unmapped")
code += r"""
static int run(ULONG w, ULONG h, BOOLEAN hevc, BOOLEAN split) {
    VE_ENC_DEVICE device={0}, *d=&device;
    memset(d->GuardPage,ENC_GUARD_FILL,PAGE_SIZE);
    struct dims {ULONG Width,Height;} dims={w,h}, *in=&dims;
    const BOOLEAN sequence=TRUE;
    const ULONG stride=Align(w,16), rows=Align(h,16);
    const ULONG recY=SUNXI_VE_AVC_REC_Y_BYTES(stride,rows);
    const ULONG recUv=SUNXI_VE_AVC_REC_C_BYTES(stride,rows);
    const ULONG recBytes=split?recY:recY+recUv;
    const ULONG sideBytes=SUNXI_VE_AVC_SIDE_BYTES(stride,rows);
"""
code += section(pic_source, "ENC_ACTIVE_GUARD guards[]", "VE_ENC_RATE *rate = file")
code += r"""
    const ULONG own=hevc?11u:7u;
    assert(guardCount==own+(split?2u:0u));
    if (split) {
        assert(guards[own].Slot==EncRecUv && guards[own+1].Slot==EncRefUv);
        assert(guards[own].Offset==recUv && guards[own+1].Offset==recUv);
    }
    assert(guards[0].Offset==(split?recY:recY+recUv) && guards[1].Offset==guards[0].Offset);
    assert(guards[6].Slot==(hevc?EncHevc0:EncAvcMvInfo));
    if (!hevc) assert(guards[6].Offset==((w+63)/64)*4*((h+15)/16)*8);
    for (ULONG i=0;i<guardCount;i++) {
        ENC_BUF *b=&d->Bufs[guards[i].Slot];
        assert(!b->Va && guards[i].Offset);
        b->Bytes=Align(guards[i].Offset,PAGE_SIZE)+2*PAGE_SIZE;
        b->Reserve=PAGE_SIZE;
        size_t size=b->Bytes+2*ENC_GUARD_BYTES+b->Reserve;
        b->Va=malloc(size);
        assert(b->Va);
        memset(b->Va,ENC_GUARD_FILL,size);
        b->Va+=ENC_GUARD_BYTES;
    }
    for(int deep=0;deep<=1;deep++) {
        guardsReady=EncActiveGuards(d,guards,guardCount,TRUE,deep,&checked);
        assert(guardsReady);
        for (ULONG i=0;i<guardCount;i++) {
            ENC_ACTIVE_GUARD *g=&guards[i];
            ENC_BUF *b=&d->Bufs[g->Slot];
            assert(g->Bytes==(deep?b->Bytes-g->Offset+ENC_GUARD_BYTES+b->Reserve:PAGE_SIZE));
            b->Va[g->Offset-1]=0;
            assert(EncActiveGuards(d,guards,guardCount,FALSE,deep,&checked));
            const ULONG corrupt[]={g->Offset,g->Offset+g->Bytes-1};
            for(unsigned j=0;j<2;j++) {
                b->Va[corrupt[j]]=0;
                assert(EncGuardsIntact(d,TRUE));
                assert(!EncActiveGuards(d,guards,guardCount,FALSE,deep,&checked));
                b->Va[corrupt[j]]=ENC_GUARD_FILL;
            }
            b->Va[-1]=0;
            assert(!EncGuardsIntact(d,TRUE));
            b->Va[-1]=ENC_GUARD_FILL;
            b->Va[b->Bytes]=0;
            assert(!EncGuardsIntact(d,TRUE));
            b->Va[b->Bytes]=ENC_GUARD_FILL;
        }
    }
    guards[6].Offset=d->Bufs[guards[6].Slot].Bytes+1;
    assert(!EncActiveGuards(d,guards,guardCount,TRUE,TRUE,&checked));
    for(ULONG i=0;i<guardCount;i++) free(d->Bufs[guards[i].Slot].Va-ENC_GUARD_BYTES);
    return 0;
}
int main(void) {
    for(int h=0;h<=1;h++) {
        assert(!run(320,240,h,FALSE));
        assert(!run(768,432,h,FALSE));
        assert(!run(768,432,h,TRUE));
        assert(!run(3840,2160,h,TRUE));
    }
    puts("PASS active and allocation guards for AVC and HEVC, one or two planes, normal and deep scans");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "guards"
    for debug in (0, 1):
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DDBG={debug}",
                        "-I", root, root / "ve_hw_enc.c", root / "ve_hw_enc_hevc.c",
                        "-x", "c", "-", "-o", binary], input=code, text=True, check=True)
        subprocess.run([binary], check=True)

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the VE2 output bank ID decoder and DMA window arithmetic."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "drivers/sunxi_cedar_ve"
dev_source = (root / "ve_enc_dev.c").read_text()
pic_source = (root / "ve_enc_pic.c").read_text()
header = (root / "sunxi_cedar_ve_enc_ioctl.h").read_text()


def section(text, start, end):
    start = text.index(start)
    return text[start:text.index(end, start)]


code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef uint8_t BOOLEAN;
typedef uint8_t *PUCHAR;
typedef struct { ULONGLONG Id[2]; BOOLEAN Queued; } ENC_MAPPING;
typedef struct { PUCHAR Va; ULONGLONG Pa; ULONG Bytes; } ENC_BUF;
#define PAGE_SIZE 4096u
#define C_ASSERT(x) _Static_assert(x, #x)
#define STATUS_INVALID_PARAMETER (-1)
#define ENC_GUARD_FILL 0xa5
#define RtlFillMemory(ptr,n,v) memset(ptr,v,n)
#define TRUE 1
#define FALSE 0
"""
code += "\n".join(line for line in header.splitlines() if line.startswith(
    ("#define SUNXI_VE_ENC_QUEUE_", "#define SUNXI_VE_ENC_MAX_BITSTREAM "))) + "\n"
code += section(dev_source, "static BOOLEAN EncOutputLocation(", "static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL")
code += r"""
typedef struct { ENC_MAPPING Mapping; } DEVICE;
static int window(DEVICE *d, ENC_BUF *base, ULONG streamOffset, int gpuSource, int mapped) {
    ENC_BUF *bs=base;
"""
code += section(pic_source, "    ENC_BUF window;", "    ENC_ACTIVE_GUARD guards[]")
code += r"""
    assert(bs->Va==base->Va+streamOffset && bs->Pa==base->Pa+streamOffset);
    assert(bs->Pa+bs->Bytes==base->Pa+base->Bytes);
    assert(bs->Bytes>=SUNXI_VE_ENC_QUEUE_TAIL && !(bs->Pa&(PAGE_SIZE-1)));
    if (streamOffset) {
        assert(gap==bs->Va-PAGE_SIZE);
        assert(gap[-1]==0x37 && bs->Va[0]==0x37);
        for (ULONG i=0;i<PAGE_SIZE;i++) assert(gap[i]==ENC_GUARD_FILL);
        memset(gap,0x37,PAGE_SIZE);
    } else assert(!gap);
    return 0;
}

int main(void) {
    const ULONG bytes=SUNXI_VE_ENC_MAX_BITSTREAM;
    const ULONG count=SUNXI_VE_ENC_QUEUE_PAGES+1;
    ENC_BUF b={NULL,0x4a000000u,bytes};
    PUCHAR storage=malloc(bytes+2*PAGE_SIZE);
    assert(storage);
    memset(storage,0x37,bytes+2*PAGE_SIZE);
    b.Va=storage+PAGE_SIZE;
    DEVICE d={{{100,100+count},TRUE}};
    BOOLEAN alt;
    ULONG offset;
    for (ULONG i=0;i<2*count;i++) {
        assert(EncOutputLocation(&d.Mapping,100+i,&alt,&offset));
        assert(alt==(i>=count) && offset==(i%count)*PAGE_SIZE);
        assert(!window(&d,&b,offset,1,1));
        assert(b.Pa==0x4a000000u && b.Va==storage+PAGE_SIZE && b.Bytes==bytes);
    }
    assert(!EncOutputLocation(&d.Mapping,99,&alt,&offset));
    assert(!EncOutputLocation(&d.Mapping,100+2*count,&alt,&offset));
    assert(!EncOutputLocation(&d.Mapping,UINT64_MAX,&alt,&offset));
    assert(window(&d,&b,1,1,1)<0 && window(&d,&b,bytes,1,1)<0);
    assert(window(&d,&b,count*PAGE_SIZE,1,1)<0);
    assert(window(&d,&b,PAGE_SIZE,0,1)<0 && window(&d,&b,PAGE_SIZE,1,0)<0);
    d.Mapping.Queued=FALSE;
    assert(!EncOutputLocation(&d.Mapping,101,&alt,&offset));
    assert(window(&d,&b,PAGE_SIZE,1,1)<0);
    d.Mapping.Id[1]=101;
    assert(EncOutputLocation(&d.Mapping,101,&alt,&offset) && alt && !offset);
    assert(!EncOutputLocation(&d.Mapping,102,&alt,&offset));
    memset(&d,0,sizeof(d));
    assert(!EncOutputLocation(&d.Mapping,0,&alt,&offset));
    free(storage);
    printf("PASS %u queued starts, both banks, guard bounds and legacy IDs\n",2*count);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "test"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-x", "c", "-",
                    "-o", binary, "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                   input=code, text=True, check=True)
    subprocess.run([binary], check=True)


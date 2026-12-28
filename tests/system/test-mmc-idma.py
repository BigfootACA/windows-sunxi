#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the miniport's descriptor allocation and BuildDma code with guarded storage."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / 'drivers/sunxi_mmc'
driver = (root / 'driver.c').read_text()
requests = (root / 'requests.inc').read_text()
limits = (root / 'smhc.h').read_text()
platform = (root / 'platform.c').read_text()
common = root.parents[1] / 'lib/sunxi_common'
dma_header = (common / 'sunxi_dma_mem.h').read_text()
dma_code = (common / 'sunxi_dma_mem.c').read_text()


def part(src, start, stop):
    pos = src.index(start)
    return src[pos:src.index(stop, pos)]


types = r"""
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t ULONG, *PULONG;
typedef uint8_t UCHAR;
typedef uint64_t ULONGLONG;
typedef size_t SIZE_T;
typedef int NTSTATUS, BOOLEAN;
typedef void VOID;
typedef void *PVOID;
typedef unsigned char *PUCHAR;
typedef const char *PCSTR;
typedef uintptr_t ULONG_PTR;
typedef int64_t LONGLONG;
typedef struct { PCSTR Compatible; const VOID *Data; } SUNXI_VARIANT;
#define RTL_NUMBER_OF(a) (sizeof(a)/sizeof(*(a)))
#define MAXULONGLONG UINT64_MAX
#define MAXULONG_PTR UINTPTR_MAX
#define RtlZeroMemory(p,n) memset(p,0,n)
#define STATUS_BUFFER_TOO_SMALL (-4)
#define STATUS_DATATYPE_MISALIGNMENT_ERROR (-5)
#define STATUS_INVALID_ADDRESS (-6)
#define STATUS_DEVICE_BUSY (-7)
#define STATUS_INTEGER_OVERFLOW (-8)
#define STATUS_INSUFFICIENT_RESOURCES (-9)
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(x) ((x)>=0)
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_CONFIGURATION_ERROR (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define STATUS_INVALID_BUFFER_SIZE (-3)
#define MAXULONG UINT32_MAX
#define FIELD_OFFSET(t,f) offsetof(t,f)
#define min(a,b) ((a)<(b)?(a):(b))
#define KeMemoryBarrier() ((void)0)
#define C_ASSERT(x) _Static_assert(x,#x)
#define BIT32(x) (1u<<(x))
#define BYTES_TO_PAGES(n) (((n)+4095u)/4096u)
#define TraceLoggingWrite(...) ((void)0)
#define PNPBus 1
#define DEVICE_DESCRIPTION_VERSION2 2
typedef struct { int64_t QuadPart; } PHYSICAL_ADDRESS;
typedef struct { PHYSICAL_ADDRESS Address; ULONG Length; uintptr_t Reserved; } SCATTER_GATHER_ELEMENT;
typedef struct { ULONG NumberOfElements; uintptr_t Reserved; SCATTER_GATHER_ELEMENT Elements[2048]; } SCATTER_GATHER_LIST;
typedef struct { SCATTER_GATHER_LIST *ScatterGatherList; ULONG Length, ScatterGatherListSize; } SDPORT_COMMAND;
typedef struct Adapter *PDMA_ADAPTER;
struct Ops {
    void (*PutDmaAdapter)(PDMA_ADAPTER);
    void *(*AllocateCommonBuffer)(PDMA_ADAPTER, ULONG, PHYSICAL_ADDRESS *, BOOLEAN);
    void (*FreeCommonBuffer)(PDMA_ADAPTER, ULONG, PHYSICAL_ADDRESS, PVOID, BOOLEAN);
};
struct Adapter { struct Ops *DmaOperations; };
"""
mock = r"""
typedef struct { const MMC_VARIANT *Variant; ULONG AddressShift; SUNXI_DMA_ALLOCATION Descriptors; void *Pdo; } MMC_SLOT;
typedef struct { ULONG Version, InterfaceType, Master, Dma32BitAddresses, MaximumLength; } DEVICE_DESCRIPTION;
static int refs, fail;
static void *allocation;
static ULONG allocation_size;
static PHYSICAL_ADDRESS logical;
static void Put(PDMA_ADAPTER a) { assert(a && refs==1 && !allocation); --refs; }
static void *Alloc(PDMA_ADAPTER a, ULONG size, PHYSICAL_ADDRESS *p, BOOLEAN cache) {
    assert(a && !allocation && refs==1 && !cache && size==allocation_size);
    if (fail==2) return NULL;
    logical.QuadPart=fail==3 ? 0xfffffff0LL : fail==4 ? 0x50000004LL :
                     fail==5 ? -1 : fail==6 ? 0x4ffffff4LL : 0x50000000LL;
    *p=logical;
    allocation=malloc(size+16);
    assert(allocation && !((uintptr_t)allocation&15));
    return (PUCHAR)allocation+(fail==6 ? 4 : 0);
}
static void Release(PDMA_ADAPTER a, ULONG size, PHYSICAL_ADDRESS p, PVOID cpu, BOOLEAN cache) {
    assert(a && refs==1 && allocation && size==allocation_size && !cache);
    assert(p.QuadPart==logical.QuadPart && cpu==(PUCHAR)allocation+(fail==6 ? 4 : 0));
    free(allocation);
    allocation=NULL;
}
static struct Ops ops={Put,Alloc,Release};
static struct Adapter adapter={&ops};
static PDMA_ADAPTER IoGetDmaAdapter(void *pdo, DEVICE_DESCRIPTION *d, ULONG *regs) {
    (void)pdo; (void)regs;
    assert(d->Master && d->Dma32BitAddresses && d->MaximumLength>=8192);
    if (fail==1) return NULL;
    allocation_size=d->MaximumLength;
    ++refs;
    return &adapter;
}
"""
main = r"""
static SCATTER_GATHER_LIST sg;
static unsigned cases;
static void exercise(MMC_SLOT *s, ULONG bytes, ULONG count, int bad) {
    SUNXI_DMA_RING *ring=&s->Descriptors.Ring;
    SDPORT_COMMAND c={&sg,bytes,offsetof(SCATTER_GATHER_LIST,Elements)+count*sizeof(sg.Elements[0])};
    sg.NumberOfElements=count;
    ULONG base=0xdeadbeef;
    memset(ring->CpuAddress,0xa5,ring->Length);
    NTSTATUS st=BuildDma(s,&c,&base);
    ++cases;
    if (bad) {
        assert(!NT_SUCCESS(st) && base==0xdeadbeef);
        for (size_t k=0;k<ring->Length;k++) assert(((unsigned char *)ring->CpuAddress)[k]==0xa5);
        return;
    }
    assert(!st && base==(0x50000000u>>s->AddressShift));
    IDMA_DESCRIPTOR *p=ring->CpuAddress;
    ULONG done=0,n=0;
    for (ULONG i=0;i<count;i++) {
        uint64_t addr=sg.Elements[i].Address.QuadPart;
        for (ULONG left=sg.Elements[i].Length;left;) {
            ULONG len=min(left,s->Variant->DescriptorLimit);
            assert((n+1)*sizeof(*p)<=ring->Length);
            assert(p[n].Bytes==len && p[n].Buffer==(addr>>s->AddressShift));
            done+=len;
            ULONG flags=IDMA_OWN|IDMA_CHAIN|(n?0:IDMA_FIRST)|(done==bytes?IDMA_LAST:IDMA_NO_INTERRUPT);
            assert(p[n].Flags==flags);
            assert(p[n].Next==(done==bytes?0:((0x50000000u+(n+1)*16u)>>s->AddressShift)));
            n++; addr+=len; left-=len;
        }
    }
    assert(done==bytes);
    for (size_t k=n*sizeof(*p);k<ring->Length;k++) assert(((unsigned char *)ring->CpuAddress)[k]==0xa5);
}
int main(void) {
    /* Validate production platform.c MmcVariants DescriptorLimit bounds against hardware buf_size width. */
    for (unsigned i = 0; i < RTL_NUMBER_OF(MmcVariants); i++) {
        const MMC_VARIANT *mv = MmcVariants[i].Data;
        assert(mv->DescriptorLimit != 0 && (mv->DescriptorLimit & 3u) == 0);
        if (strstr(MmcVariants[i].Compatible, "v5p6x")) {
            assert(mv->DescriptorLimit <= 2048u);
        } else if (strstr(MmcVariants[i].Compatible, "a100-emmc") ||
                   strstr(MmcVariants[i].Compatible, "v4p6x") ||
                   strstr(MmcVariants[i].Compatible, "v5p3x")) {
            /* 13-bit hardware buf_size field (max 8192 = 0 encoding); keep strictly < 8192. */
            assert(mv->DescriptorLimit <= 8188u);
        } else {
            /* 16-bit hardware buf_size field (max 65536 = 0 encoding); keep strictly < 65536. */
            assert(mv->DescriptorLimit <= 65532u);
        }
    }
    const ULONG limits[]={2048,4096,8192,32768};
    for (unsigned v=0;v<4;v++) {
        MMC_VARIANT variant={.DescriptorLimit=limits[v]};
        MMC_SLOT slot={.Variant=&variant,.AddressShift=v>=2?2:0};
        for (fail=1;fail<=5;fail++) {
            assert(AllocateDescriptors(&slot)<0);
            FreeDescriptors(&slot);
            assert(!refs);
        }
        fail=6;
        assert(!AllocateDescriptors(&slot));
        assert(slot.Descriptors.Ring.DeviceAddress.QuadPart==0x50000000);
        assert(slot.Descriptors.Ring.CpuAddress==(PUCHAR)allocation+16);
        FreeDescriptors(&slot);
        fail=0;
        assert(!AllocateDescriptors(&slot));
        SUNXI_DMA_RING *r=&slot.Descriptors.Ring;
        size_t cap=r->Length;
        assert(cap==(513u+(MMC_MAX_DATA-1)/limits[v])*16);
        sg.Elements[0]=(SCATTER_GATHER_ELEMENT){{0xfffff000},4096,0};
        exercise(&slot,4096,1,0);
        /* Reject negative / >32-bit addresses and unaligned DescriptorLimit. */
        sg.Elements[0]=(SCATTER_GATHER_ELEMENT){{-4096LL},4096,0};
        exercise(&slot,4096,1,1);
        sg.Elements[0]=(SCATTER_GATHER_ELEMENT){{0xfffffffcLL},8,0};
        exercise(&slot,8,1,1);
        variant.DescriptorLimit=limits[v]+2;
        sg.Elements[0]=(SCATTER_GATHER_ELEMENT){{0x40000000},4096,0};
        exercise(&slot,4096,1,1);
        variant.DescriptorLimit=limits[v];
        exercise(&slot,4096,0,1);
        exercise(&slot,0,1,1);
        exercise(&slot,MMC_MAX_DATA+4,1,1);
        exercise(&slot,4092,1,1);
        exercise(&slot,4100,1,1);
        sg.Elements[0].Length=0;
        exercise(&slot,4096,1,1);
        sg.Elements[0]=(SCATTER_GATHER_ELEMENT){{0x40000001},4096,0};
        exercise(&slot,4096,1,1);
        sg.Elements[0].Address.QuadPart=0x100000000LL;
        exercise(&slot,4096,1,1);
        sg.Elements[0].Address.QuadPart=0x40000000;
        const ULONG header=offsetof(SCATTER_GATHER_LIST,Elements);
        SDPORT_COMMAND c={&sg,4096,header+sizeof(sg.Elements[0])-1};
        ULONG base=0xdeadbeef;
        assert(BuildDma(&slot,&c,&base)==STATUS_INVALID_PARAMETER);
        c.ScatterGatherListSize=header-1;
        assert(BuildDma(&slot,&c,&base)==STATUS_INVALID_PARAMETER);
        c.ScatterGatherList=NULL;
        assert(BuildDma(&slot,&c,&base)==STATUS_INVALID_PARAMETER);
        assert(base==0xdeadbeef);
        sg.Elements[0]=(SCATTER_GATHER_ELEMENT){{0xffe00000},MMC_MAX_DATA,0};
        exercise(&slot,MMC_MAX_DATA,1,0);
        r->Length=16u*MMC_MAX_DATA/limits[v]-1;
        exercise(&slot,MMC_MAX_DATA,1,1);
        r->Length=cap;
        sg.Elements[0].Address.QuadPart+=4;
        exercise(&slot,MMC_MAX_DATA,1,1);
        sg.Elements[0].Address.QuadPart=0x40000000;
        sg.Elements[0].Length=1847*512;
        exercise(&slot,1847*512,1,0);
        for (ULONG n=0;n<513;n++) {
            sg.Elements[n].Address.QuadPart=0x40000000u+n*8192u;
            sg.Elements[n].Length=n==0 ? 4 : n==512 ? 4092 : 4096;
        }
        exercise(&slot,MMC_MAX_DATA,513,0);
        sg.Elements[512].Length=4091;
        exercise(&slot,MMC_MAX_DATA,513,1);
        for (ULONG n=0;n<2048;n++) sg.Elements[n]=(SCATTER_GATHER_ELEMENT){{0x60000000u+n*4096u},512,0};
        ULONG entries=(ULONG)(cap/16);
        exercise(&slot,entries*512,entries,0);
        exercise(&slot,(entries+1)*512,entries+1,1);
        for (unsigned loop=0;loop<5000;loop++) {
            ULONG chunks=1+rand()%512;
            ULONG left=512;
            for (ULONG n=0;n<chunks;n++) {
                ULONG pages=n+1==chunks ? left : 1+rand()%(left-(chunks-n-1));
                sg.Elements[n].Length=pages*4096;
                left-=pages;
            }
            exercise(&slot,MMC_MAX_DATA,chunks,0);
        }
        FreeDescriptors(&slot); FreeDescriptors(&slot); assert(!refs);
    }
    /* Reject invalid DescriptorLimit in AllocateDescriptors. */
    {
        MMC_VARIANT bad0={.DescriptorLimit=0}, bad2={.DescriptorLimit=4098};
        MMC_SLOT s0={.Variant=&bad0}, s2={.Variant=&bad2};
        assert(AllocateDescriptors(&s0)==STATUS_DEVICE_CONFIGURATION_ERROR);
        assert(AllocateDescriptors(&s2)==STATUS_DEVICE_CONFIGURATION_ERROR);
        assert(!refs);
    }
    printf("PASS %u IDMA chains, %zu production variants, allocation failure and repeated cleanup\n",
           cases, RTL_NUMBER_OF(MmcVariants));
}
"""
code = ''.join([types, dma_header[dma_header.index('// Non-owning'):],
                dma_code[dma_code.index('static BOOLEAN ValidParameters'):],
                part(limits, 'typedef struct {\n    ULONG FifoOffset;', '} MMC_VARIANT;'), '} MMC_VARIANT;\n',
                part(platform, 'static const MMC_VARIANT Vendor46', 'static NTSTATUS ReadInteger'),
                mock,
                part(limits, '#define MMC_MAX_BLOCK_SIZE', '#define MMC_ACPI_PATH'),
                part(driver, 'typedef struct {\n    ULONG Flags, Bytes, Buffer, Next;', 'static NTSTATUS Initialize('),
                part(requests, '#define IDMA_CHAIN', '#define MMC_COMMAND_DEADLINE'),
                part(requests, 'static NTSTATUS BuildDma(', 'static VOID MovePio('), main])
cc = shlex.split(os.environ.get('CC') or 'cc')
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/'mmc-test'
    subprocess.run([*cc,'-x','c','-std=c11','-O1','-fsanitize=address,undefined','-fno-sanitize-recover=all',
                    '-Wall','-Wextra','-Werror','-','-o',exe],input=code,text=True,check=True)
    subprocess.run([exe],check=True)

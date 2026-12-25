#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run VE2's actual slot allocator with failed WDF and IOVA allocations."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "drivers/sunxi_cedar_ve"
hdr = (root / "ve_enc_internal.h").read_text()
source = (root / "ve_enc_mem.c").read_text()


def section(text, start, end):
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


prelude = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ve_hw_enc.h"
typedef int NTSTATUS, BOOLEAN;
typedef struct {
    struct { void (*InterfaceDereference)(void *); void *Context; } Header;
} SUNXI_IOMMU_INTERFACE;
#define FALSE 0
#define TRUE 1
#define RTL_NUMBER_OF(x) ((ULONG)(sizeof(x)/sizeof((x)[0])))
typedef unsigned ULONG;
typedef void *PFILE_OBJECT;
#define VOID void
#define NT_SUCCESS(x) ((x) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_INSUFFICIENT_RESOURCES (-1)
#define STATUS_DEVICE_BUSY (-2)
#define STATUS_DEVICE_NOT_READY (-3)
#define ENC_TEST_MAX_W 1920u
#define ENC_TEST_MAX_H 1088u
#define SUNXI_VE_ENC_MAX_BITSTREAM (8u << 20)
#define SUNXI_VE_ENC_GOP_MAX_WIDTH 3840u
#define SUNXI_VE_ENC_GOP_MAX_HEIGHT 2160u
#define SUNXI_VE_ENC_QUEUE_TAIL (4u << 20)
#define TraceLoggingWrite(...) (++fallbacks)
#define RtlZeroMemory(ptr,len) memset(ptr,0,len)
static ULONG Align(ULONG v, ULONG a) { return (v+a-1u)&~(a-1u); }
"""
stubs = r"""
typedef struct { ULONG Va, Bytes; } ENC_BUF;
typedef struct {
    ENC_BUF Bufs[EncBufCount];
    unsigned BufW, BufH;
    struct { void *Process; BOOLEAN Queued; } Mapping;
    void *ReferenceFile;
    PFILE_OBJECT IommuFile;
    SUNXI_IOMMU_INTERFACE Iommu;
    BOOLEAN ScatterStopped, Running, Quarantined;
    int MapLock;
} VE_ENC_DEVICE;
static int bad[2], error, live[2], calls[2], fallbacks, closed;
static void EncFreeOne(VE_ENC_DEVICE *d, ENC_BUF *b) {
    if (b->Va) {
        assert(b->Va == (d->IommuFile ? 2u : 1u));
        assert(--live[b->Va-1] >= 0);
        *b = (ENC_BUF){0};
    }
}
static NTSTATUS EncAlloc(VE_ENC_DEVICE *d, ENC_BUF *b, ULONG size) {
    int s = !!d->IommuFile;
    assert(!b->Va && size && !live[!s]);
    ++calls[s];
    if ((b-d->Bufs) == bad[s]) return error;
    ++live[s];
    b->Va = 1+s;
    b->Bytes = Align(size,4096u);
    return STATUS_SUCCESS;
}
static void EncDropSpare(VE_ENC_DEVICE *d, const char *why) {
    assert(!d->IommuFile && !live[0] && !strcmp(why, "scatter"));
}
"""
tests = r"""
static NTSTATUS EncStopTranslation(VE_ENC_DEVICE *d) {
    assert(d->IommuFile); return 0;
}
#define ObDereferenceObject(f) (++closed)
/* What happens to the device while its lock is released. */
enum { Quiet, Mapped, Translated, Running, Quarantined };
static int meanwhile, provider, dereferenced;
static void Dereference(void *context) { assert(context == &provider); ++dereferenced; }
#define WdfWaitLockAcquire(lock,timeout) ((lock) = 1)
#define WdfWaitLockRelease(lock) (assert(lock), (lock) = 0)
static VE_ENC_DEVICE *opening;
static NTSTATUS VeOpenIommu(SUNXI_IOMMU_INTERFACE *iface, PFILE_OBJECT *owner) {
    assert(!opening->MapLock);
    if (!provider) return STATUS_DEVICE_NOT_READY;
    iface->Header.InterfaceDereference = Dereference;
    iface->Header.Context = &provider;
    *owner = &provider;
    if (meanwhile == Mapped) opening->Mapping.Process = opening;
    if (meanwhile == Translated) opening->IommuFile = opening;
    if (meanwhile == Running) opening->Running = 1;
    if (meanwhile == Quarantined) opening->Quarantined = 1;
    return STATUS_SUCCESS;
}
"""
main = r"""
static int cases, jpeg;
static void Attempt(int mode, int output, int slot, int retrySlot, int available, int failure) {
    VE_ENC_DEVICE d = {0};
    SUNXI_IOMMU_INTERFACE iface = {0};
    PFILE_OBJECT owner = available ? &d : NULL;
    bad[0] = slot; bad[1] = retrySlot; error = failure;
    calls[0] = calls[1] = fallbacks = closed = 0;
    int expected = (jpeg ? 4 : 9) - 2*output;
    int result = EncPrepareSlots(&d,3840,2160,2,output,jpeg,mode,&iface,&owner);
    /* A video pool that may still move takes the reference pictures at once. */
    int references = mode == EncFallback && available && !jpeg ? 3 : 0;
    int fallback = mode == EncFallback && slot >= 0 && available && error == STATUS_INSUFFICIENT_RESOURCES;
    int scatter = mode == EncScatter || mode == EncMapOnly || fallback;
    assert(fallbacks == fallback);
    assert(!!calls[1] == scatter);
    assert(!!owner == (available && !scatter));
    if (scatter ? retrySlot >= 0 : slot >= 0) {
        assert(result == error);
        assert(!d.IommuFile && !live[1] && !d.ScatterStopped);
        assert(closed == scatter);
        bad[0] = -1;
        assert(!EncPrepareSlots(&d,3840,2160,2,output,jpeg,EncContiguous,&iface,&owner));
        assert(live[0] == expected);
    } else {
        assert(!result && !!d.IommuFile == scatter);
        assert(live[scatter] == expected + (scatter ? 0 : references));
        assert(d.ScatterStopped == (mode == EncMapOnly));
        assert(!output || (!d.Bufs[EncSrc].Va && !d.Bufs[EncSrcAlt].Va));
        assert(d.Bufs[EncBs].Bytes == d.Bufs[EncBsAlt].Bytes);
    }
    EncCloseScatter(&d);
    EncFreeBuffers(&d);
    assert(!live[0] && !live[1] && closed == scatter);
    ++cases;
}
/* A pool of copied pictures moves behind the IOMMU, and goes when nobody needs it. */
static void Copied(int event) {
    VE_ENC_DEVICE d = {.MapLock = 1};
    opening = &d; meanwhile = event; provider = 1;
    bad[0] = bad[1] = -1; closed = dereferenced = fallbacks = 0;
    assert(!EncAllocateSlots(&d,3840,2160,2,0,0) && live[0] == 9);
    if (event != Quiet) {
        assert(!EncOpenScatter(&d) && d.MapLock);
        assert(live[0] == 9 && closed == 1 && dereferenced == 1 && !fallbacks);
        d.IommuFile = NULL;
        EncFreeBuffers(&d);
        return;
    }
    provider = 0;
    assert(!EncOpenScatter(&d) && d.MapLock && live[0] == 9 && !closed);
    provider = 1;
    assert(EncOpenScatter(&d) && d.MapLock && !live[0] && d.IommuFile == &provider && fallbacks == 1);
    assert(!EncOpenScatter(&d) && !closed);
    assert(!EncAllocateSlots(&d,3840,2160,2,0,0) && live[1] == 9);
    d.Mapping.Process = &d; EncCloseCopied(&d); d.Mapping.Process = NULL;
    d.ReferenceFile = &d; EncCloseCopied(&d); d.ReferenceFile = NULL;
    d.Running = 1; EncCloseCopied(&d); d.Running = 0;
    d.Quarantined = 1; EncCloseCopied(&d); d.Quarantined = 0;
    assert(live[1] == 9 && !closed);
    EncCloseCopied(&d);
    assert(!live[1] && !d.IommuFile && closed == 1 && dereferenced == 1);
}
int main(void) {
    int slots[] = {EncSrc, EncRec, EncSide, EncLine0, EncLine1, EncBs, EncRecUv, EncSrcAlt, EncBsAlt};
    for (jpeg=0;jpeg<=1;jpeg++) for (int output=0;output<=1;output++) {
        Attempt(EncFallback,output,-1,-1,1,-1);
        Attempt(EncFallback,output,-1,-1,0,-1);
        Attempt(EncScatter,output,-1,-1,1,-1);
        Attempt(EncMapOnly,output,-1,-1,1,-1);
        for (unsigned i=0;i<sizeof(slots)/sizeof(int);i++) {
            int s=slots[i];
            if (jpeg && s!=EncSrc && s!=EncSrcAlt && s!=EncBs && s!=EncBsAlt) continue;
            if (output && (s==EncSrc || s==EncSrcAlt)) continue;
            Attempt(EncContiguous,output,s,-1,0,-1);
            Attempt(EncFallback,output,s,-1,1,-1);
            Attempt(EncFallback,output,s,-1,0,-1);
            Attempt(EncFallback,output,s,-1,1,-2);
            Attempt(EncFallback,output,EncBsAlt,s,1,-1);
        }
    }
    int references[] = {EncRef, EncRefSide, EncAvcMvInfo};
    jpeg = 0;
    for (int output=0;output<=1;output++) {
        for (unsigned i=0;i<RTL_NUMBER_OF(references);i++) Attempt(EncFallback,output,references[i],-1,1,-1);
        Attempt(EncFallback,output,EncRef,EncBsAlt,1,-1);
        Attempt(EncFallback,output,EncRef,-1,1,-2);
    }
    for (int event=Quiet;event<=Quarantined;event++) Copied(event);
    VE_ENC_DEVICE d={0};
    bad[0]=-1;
    for (int i=0;i<20;++i) {
        assert(!EncAllocateSlots(&d,3840,2160,2,0,1));
        assert(live[0]==4 && !d.Bufs[EncRec].Va && !d.Bufs[EncSide].Va);
        d.Mapping.Process=&d;
        assert(EncEnsureBuffers(&d,3840,2160,1,0)==STATUS_DEVICE_BUSY);
        assert(live[0]==4);
        d.Mapping.Process=NULL;
        assert(!EncAllocateSlots(&d,3840,2160,2,0,0));
        assert(live[0]==9 && d.Bufs[EncRec].Va && d.Bufs[EncRecUv].Va);
    }
    EncFreeBuffers(&d);
    assert(!live[0] && !live[1]);
    assert(!EncAllocateSlots(&d,1920,1080,2,1,0));
    assert(d.Bufs[EncBs].Bytes == SUNXI_VE_ENC_QUEUE_TAIL);
    d.Mapping.Queued=1;
    assert(!EncAllocateSlots(&d,1920,1080,2,1,0));
    assert(!d.Bufs[EncSrc].Va && !d.Bufs[EncSrcAlt].Va);
    assert(d.Bufs[EncBs].Bytes == SUNXI_VE_ENC_MAX_BITSTREAM);
    assert(d.Bufs[EncBsAlt].Bytes == d.Bufs[EncBs].Bytes);
    EncFreeBuffers(&d);
    for (int i=0;i<2;i++) {
        bad[0]=i ? EncBsAlt : EncBs;
        error=STATUS_INSUFFICIENT_RESOURCES;
        assert(EncAllocateSlots(&d,1920,1080,2,1,0)==error);
        EncFreeBuffers(&d);
        assert(!live[0] && !live[1]);
    }
    printf("PASS %d cases, copied pictures, 20 JPEG/video switches, queue allocation and rollback\n",cases);
}
"""
code = "".join([
    prelude, section(hdr, "enum { EncSrc,", "EncBufCount };") + "EncBufCount };\n",
    section(hdr, "enum { EncContiguous,", "EncFallback };") + "EncFallback };\n",
    stubs, section(source, "VOID EncFreeBuffers(", "/* Keep guard and reserve"),
    section(source, "NTSTATUS EncEnsureBuffers(", "/* Only the payload pages"),
    tests, section(source, "VOID EncCloseScatter(", "/* MapLock also spans"),
    section(source, "static NTSTATUS EncAllocateSlots(", "static NTSTATUS EncMapLocked("), main,
])
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "slots"
    subprocess.run(["cc", "-x", "c", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", root,
                    "-", "-o", binary], input=code, text=True, check=True)
    subprocess.run([binary], check=True)

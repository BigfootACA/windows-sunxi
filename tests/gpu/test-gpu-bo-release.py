#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host regression for the GPU BO release paths, with fake page and IOMMU operations."""
from pathlib import Path
import subprocess
import sys
import tempfile

source = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / "drivers/sunxi_gpu/gpu/gpu_bo.cxx"
text = source.read_text()
functions = []
for signature in ("static void EngIovaDropLocked", "static void IommuUnmapBo",
                  "VOID FreeBoEntryLocked", "VOID FreeBoBackingLocked",
                  "VOID ReleaseBoLocked"):
    start = text.index(signature + "(")
    functions.append(text[start:text.index("\n}", start) + 2])

stubs = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "failed: %s\n", #x); std::exit(1); } } while (0)
using VOID = void;
using ULONG = unsigned;
struct SUNXI_GPU_BO {
    void *BackingMdl, *UserVa, *UserProcess, *OwnerPid;
    ULONG EngIova, EngIovaPages, EngIovaUse, Iova, IovaPages, SizeBytes, Flags, AliasOf, ShareRefs;
    bool InUse, Foreign, Detached;
};
struct SUNXI_GPU_MEM_MGR { SUNXI_GPU_BO Bos[2]; ULONG BoFree, BoEnd; };
static ULONG g_EngIovaPages, engine, unmap, orphan, freed, spares, foreign;
static bool gone, keep;
static int self, other, page;
static void Unmap(void*, ULONG addr, ULONG count) {
    if (addr == 0x1000) { CHECK(count == 4); ++unmap; }
    else { CHECK(addr == 0x8000 && count == 3); ++engine; }
}
static struct { struct { void *Context; } Header; void (*Unmap)(void*,ULONG,ULONG); } g_Iommu = {{}, Unmap};
static void *PsGetCurrentProcess() { return &self; }
static bool IsProcessGone(void*) { return gone; }
static void ExFreePool(void*) { ++foreign; }
static void FreeBoPages(void*) { ++freed; }
static bool StashContigSpare(void*,ULONG,ULONG) { ++spares; return false; }
static void DropExportsLocked(SUNXI_GPU_MEM_MGR*,ULONG) {}
static void UnmapBoUserLocked(SUNXI_GPU_BO* b) { b->UserVa = b->UserProcess = nullptr; }
static bool OrphanBoLocked(SUNXI_GPU_BO *b) {
    if (!keep) return false;
    CHECK(b->UserVa && b->BackingMdl && b->UserProcess == &other);
    ++orphan;
    b->BackingMdl = b->UserVa = b->UserProcess = nullptr;
    return true;
}
#define RtlZeroMemory(p,n) std::memset(p,0,n)
"""
checks = r"""
int main() {
    for (unsigned trial=0; trial<1000; ++trial) {
        SUNXI_GPU_MEM_MGR m = {};
        auto &s = m.Bos[0], &a = m.Bos[1];
        auto reset = [&] {
            m = {};
            s.InUse = true;
            s.BackingMdl = &page;
            s.UserVa = &page;
            s.UserProcess = &other;
            s.Iova = 0x1000;
            s.IovaPages = 4;
            s.EngIova = 0x8000;
            s.EngIovaPages = g_EngIovaPages = 3;
            unmap = orphan = engine = freed = spares = foreign = 0;
            gone = false;
            keep = true;
        };
        reset();
        FreeBoBackingLocked(&s);
        CHECK(orphan == 1 && !freed && !spares);
        CHECK(unmap == 1 && !s.IovaPages && !s.Iova);
        CHECK(engine == 1 && !g_EngIovaPages);
        for (int k=0;k<3;k++) {
            reset();
            if(k==0) s.UserProcess=&self;
            if(k==1) gone=true;
            if(k==2) keep=false;
            FreeBoBackingLocked(&s);
            CHECK(!orphan && unmap==1 && engine==1 && freed==1 && !spares);
        }
        reset();
        s.UserProcess = &self;
        s.Iova = s.IovaPages = 0;
        FreeBoBackingLocked(&s);
        CHECK(!unmap && spares==1 && freed==1);
        reset();
        s.Foreign = true;
        FreeBoBackingLocked(&s);
        CHECK(foreign==1 && !freed && !spares && !unmap);
        for (int first=0;first<2;first++) {
            reset();
            s.ShareRefs=1;
            a.InUse=true;
            a.BackingMdl=s.BackingMdl;
            a.Iova=s.Iova;
            a.IovaPages=s.IovaPages;
            a.AliasOf=1;
            ReleaseBoLocked(&m,&m.Bos[first]);
            CHECK(!unmap && !freed && !orphan);
            ReleaseBoLocked(&m,&m.Bos[1-first]);
            CHECK(unmap==1 && engine==1 && !spares && freed+orphan==1);
        }
    }
    std::puts("PASS 1000 iterations: orphan, owner, exited, handoff failure, physical, foreign and both alias orders");
}
"""
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "test"
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-x", "c++", "-", "-o", str(exe)],
                   input=stubs + "\n".join(functions) + checks, text=True, check=True)
    sys.exit(subprocess.run([str(exe)]).returncode)

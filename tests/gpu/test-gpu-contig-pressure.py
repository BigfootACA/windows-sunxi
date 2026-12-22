#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inject allocation pressure into the GPU driver's physical-run allocator."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / "drivers/sunxi_gpu/gpu/gpu_bo.cxx").read_text()
start = source.index("ULONGLONG TrimContigSpares(bool all)")
end = source.index("VOID FreeBoBackingLocked(", start)
stubs = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
using ULONG = unsigned;
using ULONGLONG = unsigned long long;
using SIZE_T = size_t;
using MEMORY_CACHING_TYPE = unsigned;
using KIRQL = unsigned;
struct PHYSICAL_ADDRESS { uint64_t QuadPart; };
struct Mdl { SIZE_T n; };
using PMDL = Mdl *;
struct CONTIG_SPARE { PMDL Mdl; SIZE_T Bytes; MEMORY_CACHING_TYPE Cache; ULONGLONG FreedAt; };
constexpr unsigned kContigSpares = 4;
constexpr ULONGLONG kContigSpareLife = 30;
constexpr unsigned MM_ALLOCATE_FULLY_REQUIRED = 1, MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS = 2;
CONTIG_SPARE g_ContigSpares[kContigSpares];
int g_ContigSpareLock, g_ContigForceRuns;
bool locked;
void KeAcquireSpinLock(int*, KIRQL *irql) { assert(!locked); locked = true; *irql = 0; }
void KeReleaseSpinLock(int*, KIRQL) { assert(locked); locked = false; }
ULONGLONG KeQueryInterruptTime() { assert(locked); return 100; }
void RtlZeroMemory(void *p, SIZE_T n) { std::memset(p, 0, n); }
int InterlockedCompareExchange(int *p, int, int) { return *p; }
void SunxiGpuLog(const char*, ...) {}
Mdl idle{4096}, small{4096}, full{8192};
int attempts, runs, released, partial;
bool shortMdl, succeed, recover;
void FreeBoPages(PMDL p) {
    assert(!locked);
    if (p == &idle) ++released;
    else { assert(p == &small); ++partial; }
}
SIZE_T MmGetMdlByteCount(PMDL p) { return p->n; }
void CheckParams(SIZE_T bytes, PHYSICAL_ADDRESS high, unsigned cache) {
    assert(!locked && bytes == 8192 && high.QuadPart == 0xffffffff && cache == 7);
}
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS low, PHYSICAL_ADDRESS high, PHYSICAL_ADDRESS skip,
                            SIZE_T bytes, unsigned cache, unsigned flags) {
    CheckParams(bytes, high, cache);
    assert(!low.QuadPart && !skip.QuadPart && flags == 3);
    ++attempts;
    if (succeed || (recover && released)) return &full;
    return shortMdl ? &small : nullptr;
}
PMDL AllocContigRun(SIZE_T bytes, PHYSICAL_ADDRESS high, unsigned cache) {
    CheckParams(bytes, high, cache);
    ++runs;
    return recover && released ? &full : nullptr;
}
"""
tests = r"""
int main() {
    const PHYSICAL_ADDRESS high{0xffffffff};
    auto alloc = [&]() { return AllocPhysicalRun(8192, high, 7); };
    auto seed = []() {
        attempts = runs = released = partial = 0;
        g_ContigSpares[1] = {&idle, 4096, 3, 99};
    };
    seed();
    assert(TrimContigSpares(false) == 0);
    succeed = true;
    assert(alloc() == &full && attempts == 1 && !released && !runs);
    succeed = false;
    shortMdl = recover = true;
    assert(alloc() == &full && attempts == 3 && partial == 1 && released == 1 && runs == 1);
    assert(!g_ContigSpares[1].Mdl);
    seed();
    recover = false;
    assert(!alloc() && attempts == 2 && partial == 2 && released == 1 && runs == 2);
    assert(!alloc() && attempts == 3 && partial == 3 && released == 1 && runs == 3);
    seed();
    g_ContigForceRuns = 1;
    recover = true;
    assert(alloc() == &full && !attempts && released == 1 && runs == 2);
    seed();
    g_ContigSpares[1].FreedAt = 70;
    assert(TrimContigSpares(false) == 4096 && released == 1);
    std::puts("PASS physical runs: reuse, pressure, partial MDL, bounded retry, empty cache, force mode, expiry");
}
"""
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "test"
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-x", "c++", "-", "-o", str(exe)],
                   input=stubs + source[start:end] + tests, text=True, check=True)
    subprocess.run([str(exe)], check=True)

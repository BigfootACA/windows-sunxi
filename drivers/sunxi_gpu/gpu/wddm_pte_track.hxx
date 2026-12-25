/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/*
 * The pages of one allocation, put together from the page table updates of
 * DXGKRNL (one update covers at most one page table, 512 pages, and every
 * process has its own mapping).
 *
 * Only pages that are locked may be mapped by the kernel (bugcheck 0x1A,
 * 0x1233 otherwise), and a mapping can go away without an update (its process
 * ended). So the list never mixes placements: a page that is found somewhere
 * else means the allocation moved, and everything not written by the running
 * pass (updates of one mapping, ascending from page 0) is forgotten.
 *
 * No kernel dependencies: tests/gpu/test_pte_track.cpp runs it on the host.
 */
namespace sunxi_wddm {

struct PteTrack {
    const void *Process;            /* the mapping of the last valid update */
    unsigned long long BaseVa;      /* GPU address of the allocation's page 0 there */
    unsigned long PassNext;         /* its pages [0, PassNext) were written in this pass */
};

/* Entry i of an update: its page frame, 0 = not mapped. */
template <typename Pfn, typename EntryFn>
bool PteTrackUpdate(PteTrack *t, Pfn *pfns, unsigned long total, unsigned long *validPages,
                    const void *process, unsigned long long baseVa,
                    unsigned long start, unsigned long count, EntryFn entry)
{
    /* True: pages the list held before are gone or moved, a mapping made of them must go. */
    if (start >= total) return false;
    if (count > total - start) count = total - start;
    const bool same = t->Process == process && t->BaseVa == baseVa;
    bool moved = false, unmaps = false, maps = false;
    for (unsigned long i = 0; i < count; ++i) {
        const Pfn now = entry(i), was = pfns[start + i];
        if (!now) unmaps = true;
        else maps = true;
        if (now && was && now != was) moved = true;
    }
    if (maps) {
        if (start == 0u) t->PassNext = 0u;
        else if (!same || start != t->PassNext) t->PassNext = 0u;   /* not a pass from page 0 */
        t->Process = process;
        t->BaseVa = baseVa;
    }
    bool lost = false;
    if (moved || (unmaps && !same)) {
        /* Pages before start stay only when this pass wrote them. */
        const unsigned long keep = (maps && start != 0u && t->PassNext == start) ? start : 0u;
        for (unsigned long p = keep; p < total; ++p) {
            if (p >= start && p < start + count) continue;
            if (pfns[p]) lost = true;
            pfns[p] = 0;
        }
    }
    for (unsigned long i = 0; i < count; ++i) {
        const Pfn now = entry(i);
        if (pfns[start + i] && pfns[start + i] != now) lost = true;
        pfns[start + i] = now;
    }
    if (maps && !unmaps && t->PassNext == start) t->PassNext = start + count;
    else if (unmaps) t->PassNext = 0u;
    unsigned long valid = 0u;
    for (unsigned long p = 0; p < total; ++p) valid += pfns[p] ? 1u : 0u;
    *validPages = valid;
    return lost;
}

} // namespace sunxi_wddm

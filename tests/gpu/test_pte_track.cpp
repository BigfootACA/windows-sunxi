// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of drivers/sunxi_gpu/gpu/wddm_pte_track.hxx: the pages the driver maps of an allocation
// must all be of its present placement, whatever the order of mappings, evictions and process ends.
//   c++ -std=c++17 -O2 -o test_pte_track test_pte_track.cpp && ./test_pte_track
#include "../../drivers/sunxi_gpu/gpu/wddm_pte_track.hxx"
#include <cstdio>
#include <cstdint>
#include <random>
#include <vector>
using namespace sunxi_wddm;
typedef uint64_t Pfn;

// The rule before: one list, every update written into it, mapped once every page has an entry.
static bool OldUpdate(Pfn *pfns, unsigned long total, unsigned long *valid, unsigned long start, unsigned long count,
                      const Pfn *e)
{
    bool dirty = false;
    for (unsigned long i = 0; i < count && start + i < total; ++i) {
        Pfn &p = pfns[start + i];
        if (e[i]) { if (!p) ++*valid; else if (p != e[i]) dirty = true; }
        else if (p) { --*valid; dirty = true; }
        p = e[i];
    }
    return dirty;
}

struct Sim {
    bool oldRule; std::mt19937 rng; unsigned long total;
    std::vector<Pfn> now, list, mdl;            // placement, tracked list, what the driver has mapped
    unsigned long valid = 0; PteTrack t{};
    struct Map { int proc; uint64_t va; bool dead; };
    std::vector<Map> maps;
    long badMaps = 0, missing = 0, passes = 0;

    void Update(const Map &m, unsigned long start, unsigned long count, bool map)
    {
        std::vector<Pfn> e(count);
        for (unsigned long i = 0; i < count; ++i) e[i] = map ? now[start + i] : 0;
        const bool lost = oldRule ? OldUpdate(list.data(), total, &valid, start, count, e.data())
            : PteTrackUpdate(&t, list.data(), total, &valid, reinterpret_cast<const void *>(uintptr_t(m.proc)), m.va,
                             start, count, [&](unsigned long i) { return e[i]; });
        if (lost) mdl.clear();
        if (mdl.empty() && valid == total) { mdl = list; if (mdl != now) { ++badMaps; } }
    }
    void Pass(const Map &m, bool map)
    {
        unsigned long s = 0, c = std::min<unsigned long>(total, 1 + (m.va >> 12) % 512);
        while (s < total) { Update(m, s, c, map); s += c; c = std::min<unsigned long>(total - s, 512); }
    }
    void Commit()
    {
        for (auto &m : maps) if (!m.dead) { Pass(m, true); ++passes; if (mdl != now) ++missing; }
    }
    void Run(int steps)
    {
        now.assign(total, 0); list.assign(total, 0);
        Pfn next = 1000;
        for (auto &p : now) p = next++;
        for (int s = 0; s < steps; ++s) {
            switch (rng() % 4) {
            case 0: if (maps.size() < 4) { maps.push_back({int(rng() % 3) + 1, uint64_t(rng() % 4096) << 12, false}); Pass(maps.back(), true); ++passes; if (mdl != now) ++missing; } break;
            case 1: if (!maps.empty()) { const size_t i = rng() % maps.size(); if (rng() % 2) Pass(maps[i], false); maps.erase(maps.begin() + i); } break;   // half end without an update
            default:   // evicted, then back: all pages elsewhere, or only some of them
                for (auto &m : maps) Pass(m, false);
                { const unsigned mode = rng() % 3; for (auto &p : now) if (mode == 0 || (mode == 1 && rng() % 64 == 0)) p = next++; }
                Commit();
            }
        }
    }
};

int main()
{
    int fail = 0;
    long oldBad = 0, newBad = 0, newMissing = 0, passes = 0;
    for (unsigned seed = 1; seed <= 400; ++seed) {
        const unsigned long sizes[] = {1, 90, 512, 513, 2025, 2040};
        for (int rule = 0; rule < 2; ++rule) {
            Sim s; s.oldRule = rule == 0; s.rng.seed(seed); s.total = sizes[seed % 6];
            s.Run(120);
            if (rule == 0) oldBad += s.badMaps; else { newBad += s.badMaps; newMissing += s.missing; passes += s.passes; }
        }
    }
    printf("old rule: %ld mappings with pages of an earlier placement\n", oldBad);
    printf("new rule: %ld such mappings, %ld of %ld passes without the right mapping\n", newBad, newMissing, passes);
    if (!oldBad) { puts("FAIL: the simulation does not show the old fault"); fail = 1; }
    if (newBad || newMissing) { puts("FAIL"); fail = 1; }
    puts(fail ? "FAILED" : "PASS");
    return fail;
}

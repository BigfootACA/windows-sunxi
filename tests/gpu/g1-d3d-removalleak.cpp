/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-d3d-removalleak: what does a program keep after its Direct3D device was released, normally and
// after the GPU device was restarted under it? Prints its private and shared commit after each cycle
// and what was added per cycle: address ranges and heap blocks by size.
//
// usage: g1-d3d-removalleak.exe CYCLES MODE [INSTANCE_ID to restart in each cycle; needs administrator rights]
//   MODE, any of: s shared textures, p private ones, d draw to them, r read one back, w WARP, v count views at each step;
//   t: instead, CYCLES devices in each of 4 threads at once, each has to draw and read back; e.g. "spdr"
//   aarch64-w64-mingw32-clang++ -O1 -static -s -o g1-d3d-removalleak.exe g1-d3d-removalleak.cpp -ld3d11 -ldxgi -ld3dcompiler_47 -luuid -lntdll
#include "g1-d3d-edges.h"
#include <csignal>
#include <map>
#include <thread>

struct Counters { SIZE_T values[14]; };   // VM_COUNTERS_EX2: PrivateUsage at 11, PrivateWorkingSetSize 12, SharedCommitUsage 13.
extern "C" LONG NTAPI NtQueryInformationProcess(HANDLE, int, void *, ULONG, ULONG *);

extern "C" LONG NTAPI NtQueryObject(HANDLE, int, void *, ULONG, ULONG *);

// Handles by the type of their object.
static std::map<std::string, int> handleTypes()
{
    std::map<std::string, int> all;
    for (ULONG_PTR h = 4; h < 4096 * 4; h += 4) {
        alignas(16) char b[1024];
        if (NtQueryObject((HANDLE)h, 2 /* ObjectTypeInformation */, b, sizeof b, nullptr) < 0) continue;
        struct Name { USHORT length, maximum; WCHAR *text; } *n = (Name *)b;
        std::string s;
        for (USHORT i = 0; i < n->length / 2; ++i) s += (char)n->text[i];
        ++all[s];
    }
    return all;
}

// No memory from a heap while it is walked.
struct Seen { SIZE_T size; char kind; };
static Seen list[1 << 19];
static size_t used;
static void add(char kind, SIZE_T size) { if (used < ARRAYSIZE(list)) list[used++] = {size, kind}; }

typedef std::map<std::pair<char, SIZE_T>, int> Counts;
static Counts count()
{
    used = 0;
    MEMORY_BASIC_INFORMATION m;
    for (char *p = nullptr; VirtualQuery(p, &m, sizeof m); p = (char *)m.BaseAddress + m.RegionSize)
        if (m.State == MEM_COMMIT && m.Type == MEM_MAPPED) add(m.Protect == PAGE_READONLY ? 'r' : 'm', m.RegionSize);
    HANDLE heaps[64];
    const DWORD n = GetProcessHeaps(64, heaps);
    for (DWORD i = 0; i < n && i < 64; ++i) {
        PROCESS_HEAP_ENTRY e = {};
        HeapLock(heaps[i]);
        while (HeapWalk(heaps[i], &e)) if (e.wFlags & PROCESS_HEAP_ENTRY_BUSY) add('h', e.cbData);
        HeapUnlock(heaps[i]);
    }
    const size_t total = used;
    Counts all;
    for (size_t i = 0; i < total; ++i) ++all[{list[i].kind, list[i].size}];
    return all;
}

// Mode v: the views of 1 MiB, the size of a shared texture, after a step.
static void views(bool on, const char *step)
{
    if (!on) return;
    unsigned n = 0;
    MEMORY_BASIC_INFORMATION m;
    for (char *p = nullptr; VirtualQuery(p, &m, sizeof m); p = (char *)m.BaseAddress + m.RegionSize) n += m.State == MEM_COMMIT && m.Type == MEM_MAPPED && m.RegionSize == 1 << 20;
    std::printf("  %s: %u views\n", step, n);
}

// Mode t: the last device of the process goes while others come.
static int threads(unsigned cycles)
{
    static volatile LONG good, bad;
    std::vector<std::thread> all;
    for (int k = 0; k < 4; ++k) all.emplace_back([=] {
        for (unsigned c = 0; c < cycles; ++c) {
            Gpu g;
            bool ok = open(&g, false);
            if (ok) {
                ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 64, 64, 1, 1, 1, c & 1 ? D3D11_RESOURCE_MISC_SHARED : 0);
                ID3D11RenderTargetView *v = g.rtv(t);
                const float color[4] = {(float)(c % 5) / 5, 1, (float)k / 5, 1};
                if (v) g.ctx->ClearRenderTargetView(v, color);
                const Bytes r = g.read(t, 4);
                ok = g.error.empty() && r.size() == 64 * 64 * 4 && r[0] == c % 5 * 51 && r[1] == 255 && r[2] == k * 51;
                if (v) v->Release();
                if (t) t->Release();
                g.ctx->Release(); g.dev->Release();
            }
            InterlockedIncrement(ok ? &good : &bad);
        }
    });
    for (std::thread &t : all) t.join();
    std::printf("%s: %ld devices in 4 threads, %ld wrong\n", bad ? "FAIL" : "PASS", good + bad, bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    const unsigned cycles = argc > 1 ? std::max(4ul, std::strtoul(argv[1], nullptr, 0)) : 6;
    const std::string mode = argc > 2 ? argv[2] : "spdr", restart = argc > 3 ? std::string("pnputil /restart-device \"") + argv[3] + "\" >nul" : "";
    const auto has = [&](char c) { return mode.find(c) != std::string::npos; };
    SetUnhandledExceptionFilter(crashed);
    if (has('t')) return threads(cycles);
    Counts first;
    std::map<std::string, int> firstHandles;
    for (unsigned c = 0; c < cycles; ++c) {
        Gpu g;
        while (!open(&g, has('w'))) SwitchToThread();
        ID3D11Texture2D *t[8] = {}; ID3D11RenderTargetView *v[8] = {};
        views(has('v'), "device");
        for (int i = 0; i < 8; ++i) {
            const bool shared = i & 1;
            if (!has(shared ? 's' : 'p')) continue;
            t[i] = g.tex(DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 512, 512, 1, 1, 1, shared ? D3D11_RESOURCE_MISC_SHARED : 0);
            v[i] = g.rtv(t[i]);
            const float color[4] = {0.5f, 0.25f, 1, 1};
            if (v[i] && has('d')) g.ctx->ClearRenderTargetView(v[i], color);
        }
        views(has('v'), "before the flush");
        g.ctx->Flush();
        views(has('v'), "flushed");
        if (has('r')) for (int i = 0; i < 2; ++i) if (t[i]) { (void)g.read(t[i], 4); break; }
        if (!restart.empty()) std::system(restart.c_str());
        views(has('v'), "restarted");
        const HRESULT gone = g.dev->GetDeviceRemovedReason();
        g.ctx->ClearState();
        for (int i = 0; i < 8; ++i) { if (v[i]) v[i]->Release(); if (t[i]) t[i]->Release(); }
        views(has('v'), "before the flush");
        g.ctx->Flush();
        views(has('v'), "flushed");
        g.ctx->Release();
        const ULONG left = g.dev->Release();
        views(has('v'), "released");
        Counters m = {}; ULONG size = 0;
        NtQueryInformationProcess(GetCurrentProcess(), 3, &m, sizeof m, &size);
        DWORD handles = 0; GetProcessHandleCount(GetCurrentProcess(), &handles);
        std::printf("%s cycle %u: removed 0x%08lx, references left %lu, private %zu KiB, shared %zu KiB, handles %lu\n", mode.c_str(), c, (unsigned long)gone, (unsigned long)left, m.values[11] / 1024, m.values[13] / 1024, handles);
        std::fflush(stdout);
        if (c == 1) { first = count(); firstHandles = handleTypes(); }
    }
    std::printf("SIGABRT handler of the program %s\n", std::signal(SIGABRT, SIG_DFL) == SIG_DFL ? "unchanged" : "CHANGED");
    const Counts last = count();
    const int span = (int)cycles - 2;
    for (const auto &e : handleTypes()) if (e.second - firstHandles[e.first] >= span) std::printf("  +%d per cycle: %s handle\n", (e.second - firstHandles[e.first]) / span, e.first.c_str());
    for (const auto &e : last) {
        const auto o = first.find(e.first);
        const int more = e.second - (o == first.end() ? 0 : o->second);
        if (more >= span) std::printf("  +%d per cycle: %s of %zu bytes\n", more / span, e.first.first == 'h' ? "heap block" : e.first.first == 'r' ? "read-only view" : "view", e.first.second);
    }
    return 0;
}

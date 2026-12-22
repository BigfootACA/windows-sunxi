/* SPDX-License-Identifier: MIT */
/*
 * g1-kmt-caps: what the kernel (dxgkrnl) tells user mode about every display
 * adapter, as the Direct3D runtimes ask it before they load a user-mode
 * driver: the driver model version, the adapter type, the WDDM 2.0 caps
 * (GPU virtual addressing), the GPU MMU caps and the user-mode driver name
 * for each Direct3D version.
 *
 * The question it answers: when D3D12CreateDevice turns an adapter down
 * without loading its Direct3D 12 driver, which of these answers is the one
 * the runtime does not accept. Compare the lines of the adapter with those
 * of an adapter Direct3D 12 works on (the Microsoft Basic Render Driver is
 * always there).
 *
 *   g1-kmt-caps.exe
 *
 * Build (llvm-mingw): aarch64-w64-mingw32-clang -O2 -Wall -Wextra -o g1-kmt-caps.exe g1-kmt-caps.c
 *
 * The D3DKMT structures and numbers below are the binary interface of
 * gdi32.dll (d3dkmthk.h), written out here so that no WDK is needed.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t KMT_HANDLE;

typedef struct {
    KMT_HANDLE hAdapter;
    LUID AdapterLuid;
    uint32_t NumOfSources;
    int32_t bPresentMoveRegionsPreferred;
} KMT_ADAPTERINFO;

typedef struct {
    uint32_t NumAdapters;
    KMT_ADAPTERINFO *pAdapters;
} KMT_ENUMADAPTERS2;

typedef struct {
    KMT_HANDLE hAdapter;
} KMT_CLOSEADAPTER;

typedef struct {
    KMT_HANDLE hAdapter;
    uint32_t Type;
    void *pPrivateDriverData;
    uint32_t PrivateDriverDataSize;
} KMT_QUERYADAPTERINFO;

enum {
    QAI_UMDRIVERNAME = 1,
    QAI_GETSEGMENTSIZE = 3,
    QAI_ADAPTERGUID = 4,
    QAI_DRIVERVERSION = 13,
    QAI_ADAPTERTYPE = 15,
    QAI_WDDM_1_2_CAPS = 17,
    QAI_UMD_DRIVER_VERSION = 18,
    QAI_WDDM_1_3_CAPS = 21,
    QAI_WDDM_2_0_CAPS = 24,
    QAI_PHYSICALADAPTERCOUNT = 30,
    QAI_ADAPTERREGISTRYINFO = 8,
    QAI_QUERY_GPUMMU_CAPS = 34,
    QAI_DRIVERVERSION_RENDER = 56,
    QAI_WDDM_2_7_CAPS = 70,
    QAI_WDDM_2_9_CAPS = 75,
};

typedef struct {
    uint32_t Version;           /* 0 = Direct3D 9, 1 = 10, 2 = 11, 3 = 12 */
    WCHAR UmdFileName[MAX_PATH];
} KMT_UMDFILENAMEINFO;

typedef struct {
    WCHAR AdapterString[MAX_PATH];
    WCHAR BiosString[MAX_PATH];
    WCHAR DacType[MAX_PATH];
    WCHAR ChipType[MAX_PATH];
} KMT_ADAPTERREGISTRYINFO;

typedef int32_t (WINAPI *PFN_ENUM)(KMT_ENUMADAPTERS2 *);
typedef int32_t (WINAPI *PFN_CLOSE)(const KMT_CLOSEADAPTER *);
typedef int32_t (WINAPI *PFN_QUERY)(const KMT_QUERYADAPTERINFO *);

static PFN_QUERY g_query;

static int32_t Query(KMT_HANDLE adapter, uint32_t type, void *data, uint32_t bytes)
{
    KMT_QUERYADAPTERINFO q;
    memset(&q, 0, sizeof(q));
    q.hAdapter = adapter;
    q.Type = type;
    q.pPrivateDriverData = data;
    q.PrivateDriverDataSize = bytes;
    return g_query(&q);
}

/* One query whose answer is a 32-bit word. */
static int Word(KMT_HANDLE adapter, uint32_t type, const char *name, uint32_t *out)
{
    uint32_t value = 0;
    const int32_t status = Query(adapter, type, &value, sizeof(value));
    if (status < 0) {
        printf("  %-22s query failed, status 0x%08x\n", name, (unsigned)status);
        return 0;
    }
    if (out) *out = value;
    return 1;
}

int main(void)
{
    HMODULE gdi32 = LoadLibraryW(L"gdi32.dll");
    PFN_ENUM enumerate = gdi32 ? (PFN_ENUM)(void *)GetProcAddress(gdi32, "D3DKMTEnumAdapters2") : NULL;
    PFN_CLOSE closeAdapter = gdi32 ? (PFN_CLOSE)(void *)GetProcAddress(gdi32, "D3DKMTCloseAdapter") : NULL;
    g_query = gdi32 ? (PFN_QUERY)(void *)GetProcAddress(gdi32, "D3DKMTQueryAdapterInfo") : NULL;
    if (!enumerate || !closeAdapter || !g_query) {
        printf("gdi32.dll has no D3DKMT entry points\n");
        return 1;
    }

    KMT_ADAPTERINFO adapters[16];
    KMT_ENUMADAPTERS2 e;
    memset(adapters, 0, sizeof(adapters));
    e.NumAdapters = 16;
    e.pAdapters = adapters;
    const int32_t status = enumerate(&e);
    if (status < 0) {
        printf("D3DKMTEnumAdapters2 failed, status 0x%08x\n", (unsigned)status);
        return 1;
    }
    printf("%u adapters\n", e.NumAdapters);

    for (uint32_t i = 0; i < e.NumAdapters; ++i) {
        const KMT_HANDLE a = adapters[i].hAdapter;
        static KMT_ADAPTERREGISTRYINFO reg;
        memset(&reg, 0, sizeof(reg));
        const int haveName = Query(a, QAI_ADAPTERREGISTRYINFO, &reg, sizeof(reg)) >= 0;
        printf("adapter %u: luid %08lx:%08lx, %u sources, \"%ls\"\n", i,
               (unsigned long)adapters[i].AdapterLuid.HighPart, (unsigned long)adapters[i].AdapterLuid.LowPart,
               adapters[i].NumOfSources, haveName ? reg.AdapterString : L"(no registry info)");

        uint32_t v = 0;
        if (Word(a, QAI_DRIVERVERSION, "driver model", &v))
            printf("  %-22s %u (WDDM %u.%u)\n", "driver model", v, v / 1000, (v % 1000) / 100);
        if (Word(a, QAI_DRIVERVERSION_RENDER, "driver model (render)", &v))
            printf("  %-22s %u\n", "driver model (render)", v);
        if (Word(a, QAI_ADAPTERTYPE, "adapter type", &v))
            printf("  %-22s 0x%08x: render %u, display %u, software %u, post %u, hybrid discrete %u, "
                   "hybrid integrated %u, indirect display %u, paravirtualized %u, compute only %u\n",
                   "adapter type", v, v & 1, (v >> 1) & 1, (v >> 2) & 1, (v >> 3) & 1, (v >> 4) & 1,
                   (v >> 5) & 1, (v >> 6) & 1, (v >> 7) & 1, (v >> 11) & 1);
        if (Word(a, QAI_WDDM_1_2_CAPS, "WDDM 1.2 caps", &v))
            printf("  %-22s 0x%08x\n", "WDDM 1.2 caps", v);
        if (Word(a, QAI_WDDM_1_3_CAPS, "WDDM 1.3 caps", &v))
            printf("  %-22s 0x%08x\n", "WDDM 1.3 caps", v);
        if (Word(a, QAI_WDDM_2_0_CAPS, "WDDM 2.0 caps", &v))
            printf("  %-22s 0x%08x: 64-bit atomics %u, GpuMmu %u, IoMmu %u, flip overwrite %u, "
                   "contextless present %u, surprise removal %u\n",
                   "WDDM 2.0 caps", v, v & 1, (v >> 1) & 1, (v >> 2) & 1, (v >> 3) & 1, (v >> 4) & 1, (v >> 5) & 1);
        if (Word(a, QAI_WDDM_2_7_CAPS, "WDDM 2.7 caps", &v))
            printf("  %-22s 0x%08x\n", "WDDM 2.7 caps", v);
        if (Word(a, QAI_WDDM_2_9_CAPS, "WDDM 2.9 caps", &v))
            printf("  %-22s 0x%08x\n", "WDDM 2.9 caps", v);
        if (Word(a, QAI_PHYSICALADAPTERCOUNT, "physical adapters", &v))
            printf("  %-22s %u\n", "physical adapters", v);

        uint32_t mmu[3] = { 0, 0, 0 };  /* in: physical adapter index; out: flags, address bits */
        const int32_t ms = Query(a, QAI_QUERY_GPUMMU_CAPS, mmu, sizeof(mmu));
        if (ms < 0)
            printf("  %-22s query failed, status 0x%08x\n", "GPU MMU caps", (unsigned)ms);
        else
            printf("  %-22s flags 0x%x (read-only %u, no-execute %u, cache-coherent %u), %u address bits\n",
                   "GPU MMU caps", mmu[1], mmu[1] & 1, (mmu[1] >> 1) & 1, (mmu[1] >> 2) & 1, mmu[2]);

        static const char *const versions[4] = { "Direct3D 9", "Direct3D 10", "Direct3D 11", "Direct3D 12" };
        for (uint32_t ver = 0; ver < 4; ++ver) {
            static KMT_UMDFILENAMEINFO name;
            memset(&name, 0, sizeof(name));
            name.Version = ver;
            const int32_t ns = Query(a, QAI_UMDRIVERNAME, &name, sizeof(name));
            if (ns < 0)
                printf("  driver for %-11s query failed, status 0x%08x\n", versions[ver], (unsigned)ns);
            else
                printf("  driver for %-11s \"%ls\"\n", versions[ver], name.UmdFileName);
        }

        KMT_CLOSEADAPTER c;
        c.hAdapter = a;
        closeAdapter(&c);
    }
    return 0;
}

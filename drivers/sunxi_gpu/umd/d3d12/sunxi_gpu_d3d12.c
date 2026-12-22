/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_gpu_d3d12.dll, step 0: find out whether the D3D12 runtime comes to
 * a D3D12 user-mode driver of this adapter at all.
 *
 * The kernel driver runs WDDM 2.0 without GPU virtual addressing. Direct3D
 * 12 has no allocation and patch lists, so the runtime is expected to want
 * GPU virtual addressing before it loads a driver; nobody here has seen it
 * refuse. This DLL exports OpenAdapter12, counts the calls and fails them.
 * tools/g1-d3d12-probe.cpp reads the count through SunxiD3D12ProbeState.
 *
 * It needs no DDI header: the argument is never looked into.
 */
#include <windows.h>
#include <evntprov.h>
#include <stdio.h>

/* The provider of the kernel driver and of the Mesa driver. */
static const GUID kProvider = { 0x683e834b, 0xe81c, 0x4186,
    { 0x98, 0x17, 0x33, 0x45, 0xf4, 0xde, 0x20, 0x81 } };

static REGHANDLE g_Etw;
static volatile LONG g_OpenAdapter12Calls;

static void Trace(const wchar_t *text)
{
    if (g_Etw)
        EventWriteString(g_Etw, 4 /* information */, 0, text);
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter12(void *arg)
{
    const LONG n = InterlockedIncrement(&g_OpenAdapter12Calls);
    wchar_t text[96];
    _snwprintf(text, 96, L"sunxi_gpu_d3d12: OpenAdapter12 call %ld, arg %p, pid %lu",
               n, arg, GetCurrentProcessId());
    text[95] = 0;
    Trace(text);
    return E_NOINTERFACE;
}

/* How often the runtime has called OpenAdapter12 in this process. */
__declspec(dllexport) LONG APIENTRY SunxiD3D12ProbeState(void)
{
    return g_OpenAdapter12Calls;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        if (EventRegister(&kProvider, NULL, NULL, &g_Etw) != ERROR_SUCCESS)
            g_Etw = 0;
        Trace(L"sunxi_gpu_d3d12: loaded");
    } else if (reason == DLL_PROCESS_DETACH && g_Etw) {
        EventUnregister(g_Etw);
        g_Etw = 0;
    }
    return TRUE;
}

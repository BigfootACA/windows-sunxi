/* SPDX-License-Identifier: MIT */
/*
 * g1-modeswitch: change the primary display mode and restore it, for the
 * primary destroy/recreate path of direct scan-out (sunxi_gpu).
 *
 *   g1-modeswitch.exe out.txt [width height [hold_ms]]
 *
 * Lists the modes, switches to width x height (default 1280x720) for
 * hold_ms (default 5000), then restores the registry mode. Run it in the
 * interactive (console) session, e.g. from an /it scheduled task.
 *
 * Build: aarch64-w64-mingw32-clang -O2 -o g1-modeswitch.exe g1-modeswitch.c -luser32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static FILE *g_out;

static void Log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_out, fmt, ap);
    va_end(ap);
    fflush(g_out);
}

static void Current(const char *what)
{
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm)) {
        Log("%s: %lux%lu %lu bpp %lu Hz\n", what, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel,
            dm.dmDisplayFrequency);
    } else {
        Log("%s: EnumDisplaySettings failed %lu\n", what, GetLastError());
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: g1-modeswitch out.txt [width height [hold_ms]]\n");
        return 2;
    }
    g_out = fopen(argv[1], "w");
    if (!g_out) return 2;
    const DWORD w = argc > 3 ? (DWORD)strtoul(argv[2], NULL, 0) : 1280u;
    const DWORD h = argc > 3 ? (DWORD)strtoul(argv[3], NULL, 0) : 720u;
    const DWORD hold = argc > 4 ? (DWORD)strtoul(argv[4], NULL, 0) : 5000u;

    DEVMODEW dm;
    for (DWORD i = 0;; ++i) {
        ZeroMemory(&dm, sizeof(dm));
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(NULL, i, &dm)) break;
        if (dm.dmBitsPerPel == 32) Log("mode %lu: %lux%lu %lu Hz\n", i, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
    }
    Current("before");

    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    dm.dmPelsWidth = w;
    dm.dmPelsHeight = h;
    dm.dmBitsPerPel = 32;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
    LONG r = ChangeDisplaySettingsExW(NULL, &dm, NULL, CDS_FULLSCREEN, NULL);
    Log("switch to %lux%lu: %ld\n", w, h, r);
    Sleep(1000);
    Current("switched");
    Sleep(hold);

    r = ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL);
    Log("restore: %ld\n", r);
    Sleep(1000);
    Current("after");
    Log("done\n");
    fclose(g_out);
    return r == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
}

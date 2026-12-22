// SPDX-License-Identifier: MIT
//
// ve-vc1-probe: is there a VC-1 block at VE+0x300 on this video engine?
// Calls IOCTL_SUNXI_VE_PROBE_VC1 of sunxi_cedar_ve (VE 22.0.0.32+) and prints
// what the driver read: VE_MODE after a reset with the VC-1 engine selected,
// VE+0x300..0x3FC, a write/read-back of three registers, and one of them read
// with the H.264 engine selected (out/ref/ve-notes/vc1-a733-programming.md).
//
//   aarch64-w64-mingw32-clang -O2 -Wall -Wextra -std=c11 -I../../drivers/sunxi_cedar_ve \
//       -o ve-vc1-probe.exe ve-vc1-probe.c -lcfgmgr32

#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdio.h>
#include <stdlib.h>
#include "sunxi_cedar_ve_ioctl.h"

static HANDLE OpenVe(void)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2) {
        return INVALID_HANDLE_VALUE;
    }
    WCHAR *list = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!list) return INVALID_HANDLE_VALUE;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL, list, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && list[0]) {
        h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    }
    free(list);
    return h;
}

int main(void)
{
    HANDLE h = OpenVe();
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "no sunxi_cedar_ve device (error %lu)\n", GetLastError());
        return 1;
    }
    SUNXI_VE_PROBE_VC1_OUT o;
    DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_SUNXI_VE_PROBE_VC1, NULL, 0, &o, sizeof(o), &got, NULL) || got != sizeof(o)) {
        fprintf(stderr, "IOCTL_SUNXI_VE_PROBE_VC1 failed: error %lu, %lu bytes\n", GetLastError(), got);
        CloseHandle(h);
        return 1;
    }
    CloseHandle(h);
    printf("VE_MODE after the reset with engine 2: 0x%08lx\n", o.ModeAfterReset);
    printf("VE+0x300..0x3FC:\n");
    for (unsigned i = 0; i < SUNXI_VE_PROBE_VC1_WORDS; ++i)
        printf("%s0x%08lx%s", (i % 8u) ? " " : "  ", o.Before[i], (i % 8u) == 7u ? "\n" : "");
    static const char *names[3] = { "V+20 PICSIZE", "V+1C FSIZE", "V+40 current luma" };
    int latched = 0;
    for (unsigned i = 0; i < 3; ++i) {
        printf("%-18s wrote 0x%08lx read 0x%08lx\n", names[i], o.Written[i], o.ReadBack[i]);
        latched += o.ReadBack[i] != 0u;
    }
    printf("with VE_MODE 0x%08lx (H.264 engine): V+20 reads 0x%08lx\n", o.ModeOtherEngine, o.PicSizeOtherEngine);
    printf("RESULT %s: %d of 3 registers latched\n", latched ? "BLOCK PRESENT" : "NO BLOCK", latched);
    return 0;
}

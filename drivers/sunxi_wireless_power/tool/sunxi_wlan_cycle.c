/* SPDX-License-Identifier: GPL-2.0-or-later */
// sunxi_wlan_cycle: recover the board's USB Wi-Fi module through
// sunxi_wireless_power (IOCTL_SUNXI_WLAN_POWER_CYCLE, sunxi_wlan_ioctl.h).
//
// A hot power cycle alone surprise-removes the Wi-Fi function, and the A7Z's
// third-party aicwlan + WifiCx then bugcheck (0x139 in WxPeerTable::Remove).
// So the tool first disables the Wi-Fi function (orderly PnP removal), then
// cycles the module power, waits for the function to enumerate again and
// re-enables it. The Bluetooth function on the same module is left alone.
//
// Run as SYSTEM or an administrator; no arguments (Task Scheduler strips
// quotes, so nothing here depends on quoting). Exit code 0 on success,
// otherwise a Win32 error or CONFIGRET-derived code.
#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include "../sunxi_wlan_ioctl.h"

// GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER (power.h, kernel-only header).
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER,
    0x50037746, 0x5b63, 0x470a, 0xbe, 0x51, 0xfa, 0x33, 0xf9, 0xd2, 0x71, 0xca);

// AIC8800D80 Wi-Fi function (FCU760K on the Cubie A7Z, USB1).
static const WCHAR WifiFunctionPrefix[] = L"USB\\VID_A69C&PID_8D81&MI_02\\";

#define DISAPPEAR_TIMEOUT_MS 5000
#define REENUMERATE_TIMEOUT_MS 30000
#define POLL_MS 500

// Find the Wi-Fi function's device instance ID among all known devices
// (present or not: after the cycle it is briefly absent).
static BOOL FindWifiInstance(WCHAR *id, size_t idChars)
{
    ULONG length = 0;
    WCHAR *list, *p;
    BOOL found = FALSE;
    if (CM_Get_Device_ID_List_SizeW(&length, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS || length <= 1)
        return FALSE;
    list = calloc(length, sizeof(WCHAR));
    if (!list) return FALSE;
    if (CM_Get_Device_ID_ListW(L"USB", list, length, CM_GETIDLIST_FILTER_ENUMERATOR) == CR_SUCCESS) {
        for (p = list; *p; p += wcslen(p) + 1) {
            if (!_wcsnicmp(p, WifiFunctionPrefix, wcslen(WifiFunctionPrefix))) {
                wcsncpy_s(id, idChars, p, _TRUNCATE);
                found = TRUE;
                break;
            }
        }
    }
    free(list);
    return found;
}

static CONFIGRET LocatePresent(const WCHAR *id, DEVINST *node)
{
    return CM_Locate_DevNodeW(node, (DEVINSTID_W)id, CM_LOCATE_DEVNODE_NORMAL);
}

static DWORD CyclePower(void)
{
    ULONG length = 0;
    WCHAR *list;
    HANDLE device;
    DWORD returned = 0, error;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(&length,
        (LPGUID)&GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER, NULL,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || length <= 1) {
        fwprintf(stderr, L"sunxi_wlan_cycle: no power provider interface (CONFIGRET %lu)\n", cr);
        return ERROR_NOT_FOUND;
    }
    list = calloc(length, sizeof(WCHAR));
    if (!list) return ERROR_OUTOFMEMORY;
    cr = CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER,
        NULL, list, length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || !list[0]) {
        fwprintf(stderr, L"sunxi_wlan_cycle: interface list failed (CONFIGRET %lu)\n", cr);
        free(list);
        return ERROR_NOT_FOUND;
    }
    // One sequencer per board: use the first present instance.
    device = CreateFileW(list, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        fwprintf(stderr, L"sunxi_wlan_cycle: open %ls failed (%lu)\n", list, error);
        free(list);
        return error;
    }
    free(list);
    error = ERROR_SUCCESS;
    if (!DeviceIoControl(device, IOCTL_SUNXI_WLAN_POWER_CYCLE, NULL, 0, NULL, 0, &returned, NULL))
        error = GetLastError();
    CloseHandle(device);
    if (error != ERROR_SUCCESS)
        fwprintf(stderr, L"sunxi_wlan_cycle: power cycle failed (%lu)\n", error);
    return error;
}

int wmain(void)
{
    WCHAR id[MAX_DEVICE_ID_LEN];
    DEVINST node;
    CONFIGRET cr;
    DWORD error, waited;
    BOOL haveWifi = FindWifiInstance(id, ARRAYSIZE(id));

    if (haveWifi && LocatePresent(id, &node) == CR_SUCCESS) {
        // Orderly removal: the function driver unloads before its USB device goes away.
        cr = CM_Disable_DevNode(node, CM_DISABLE_UI_NOT_OK);
        if (cr != CR_SUCCESS) {
            fwprintf(stderr, L"sunxi_wlan_cycle: disable %ls failed (CONFIGRET %lu), not cycling\n", id, cr);
            return 0x20000000 | cr;
        }
        wprintf(L"sunxi_wlan_cycle: disabled %ls\n", id);
    } else {
        wprintf(L"sunxi_wlan_cycle: Wi-Fi function not present, cycling anyway\n");
    }

    error = CyclePower();
    if (error != ERROR_SUCCESS && !haveWifi) return (int)error;
    if (error == ERROR_SUCCESS) wprintf(L"sunxi_wlan_cycle: module power cycled\n");
    if (!haveWifi) return 0;

    // The USB host notices the disconnect asynchronously: wait for the old
    // node to go away first, so the enable below is not aimed at it.
    for (waited = 0; waited < DISAPPEAR_TIMEOUT_MS; waited += POLL_MS) {
        if (LocatePresent(id, &node) != CR_SUCCESS) break;
        Sleep(POLL_MS);
    }
    // The module first enumerates as its firmware loader, then as the
    // composite device with the Wi-Fi function; wait for the function node.
    for (waited = 0; waited < REENUMERATE_TIMEOUT_MS; waited += POLL_MS) {
        if (LocatePresent(id, &node) == CR_SUCCESS) break;
        Sleep(POLL_MS);
    }
    if (LocatePresent(id, &node) != CR_SUCCESS) {
        fwprintf(stderr, L"sunxi_wlan_cycle: %ls did not come back within %u ms\n", id, REENUMERATE_TIMEOUT_MS);
        return ERROR_TIMEOUT;
    }
    cr = CM_Enable_DevNode(node, 0);
    if (cr != CR_SUCCESS) {
        fwprintf(stderr, L"sunxi_wlan_cycle: enable %ls failed (CONFIGRET %lu)\n", id, cr);
        return 0x20000000 | cr;
    }
    wprintf(L"sunxi_wlan_cycle: re-enabled %ls after %lu ms\n", id, waited);
    return (int)error;
}

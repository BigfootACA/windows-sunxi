/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Allwinner Sunxi Mentor MUSB Dual-Role USB 2.0 Driver (sunxi_musb.sys).
 *
 * Unified KMDF driver supporting all three roles based on ACPI / URS Hardware ID:
 *   - ACPI\RADXA340                          -> URS 1.0 Dual-Role OTG Parent
 *   - ACPI\RADXA341 / URS\SUNXI_MUSB_FUNCTION -> UFX 1.1 USB 2.0 Function Controller
 *   - ACPI\RADXA342 / URS\SUNXI_MUSB_HOST     -> UCX 1.4 USB 2.0 Host Controller
 */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "musb_drv.h"

static BOOLEAN WstrContainsI(PCWSTR hay, PCWSTR needle)
{
    if (!hay || !needle || !needle[0]) return FALSE;
    for (PCWSTR p = hay; *p != L'\0'; ++p) {
        PCWSTR a = p;
        PCWSTR b = needle;
        while (*a != L'\0' && *b != L'\0') {
            WCHAR ca = (*a >= L'a' && *a <= L'z') ? (WCHAR)(*a - L'a' + L'A') : *a;
            WCHAR cb = (*b >= L'a' && *b <= L'z') ? (WCHAR)(*b - L'a' + L'A') : *b;
            if (ca != cb) break;
            ++a; ++b;
        }
        if (*b == L'\0') return TRUE;
    }
    return FALSE;
}

static EVT_WDF_DRIVER_DEVICE_ADD MusbDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD MusbDriverUnload;

static NTSTATUS MusbDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WCHAR hwIdBuf[256];
    RtlZeroMemory(hwIdBuf, sizeof(hwIdBuf));
    ULONG resLen = 0u;
    NTSTATUS st = WdfFdoInitQueryProperty(
        DeviceInit,
        DevicePropertyHardwareID,
        sizeof(hwIdBuf) - sizeof(WCHAR),
        hwIdBuf,
        &resLen);

    if (NT_SUCCESS(st) && resLen >= sizeof(WCHAR)) {
        /* Multi-SZ hardware ID list: scan each NUL-terminated string */
        ULONG chars = resLen / sizeof(WCHAR);
        ULONG pos = 0u;
        while (pos < chars && hwIdBuf[pos] != L'\0') {
            PCWSTR id = &hwIdBuf[pos];
            if (WstrContainsI(id, L"RADXA340") || WstrContainsI(id, L"DUAL")) {
                return MusbAddUrsDualRole(Driver, DeviceInit);
            }
            if (WstrContainsI(id, L"RADXA342") || WstrContainsI(id, L"HOST")) {
                return MusbAddUcxHost(Driver, DeviceInit);
            }
            if (WstrContainsI(id, L"RADXA341") || WstrContainsI(id, L"FUNC")) {
                return MusbAddUfxFunction(Driver, DeviceInit);
            }
            while (pos < chars && hwIdBuf[pos] != L'\0') ++pos;
            ++pos;
        }
    }

    /* Default to UFX USB 2.0 Function controller */
    return MusbAddUfxFunction(Driver, DeviceInit);
}

static VOID MusbDriverUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS st = SunxiLogRegister();
    if (!NT_SUCCESS(st)) return st;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, MusbDeviceAdd);
    cfg.EvtDriverUnload = MusbDriverUnload;

    st = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) {
        SunxiLogUnregister();
    }
    return st;
}

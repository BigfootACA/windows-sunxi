/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <initguid.h>
#include <pwm.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static const WCHAR Pwm2Instance[] = L"ACPI\\RADXA130\\2";

static BOOL Equal(PCWSTR left, PCWSTR right)
{
    return CompareStringOrdinal(left, -1, right, -1, TRUE) == CSTR_EQUAL;
}

static BOOL HasPwmHardwareId(HDEVINFO set, SP_DEVINFO_DATA *owner)
{
    WCHAR ids[1024];
    DWORD type, bytes;
    if (!SetupDiGetDeviceRegistryPropertyW(set, owner, SPDRP_HARDWAREID,
            &type, (PBYTE)ids, sizeof(ids), &bytes) ||
        type != REG_MULTI_SZ || bytes % sizeof(WCHAR) || bytes < 2 * sizeof(WCHAR)) {
        return FALSE;
    }

    size_t remaining = bytes / sizeof(WCHAR);
    if (remaining > ARRAYSIZE(ids) || ids[remaining - 1] || ids[remaining - 2])
        return FALSE;

    for (const WCHAR *id = ids; *id; id += wcslen(id) + 1) {
        if (Equal(id, L"ACPI\\RADXA130") || Equal(id, L"ACPI\\VEN_RADX&DEV_A130"))
            return TRUE;
    }
    return FALSE;
}

static BOOL IsPwmService(HDEVINFO set, SP_DEVINFO_DATA *owner, WCHAR *name, DWORD capacity)
{
    DWORD type, bytes;
    return SetupDiGetDeviceRegistryPropertyW(set, owner, SPDRP_SERVICE,
               &type, (PBYTE)name, capacity, &bytes) &&
        type == REG_SZ && bytes == sizeof(L"sunxi_pwm") &&
        name[ARRAYSIZE(L"sunxi_pwm") - 1] == L'\0' && Equal(name, L"sunxi_pwm");
}

static BOOL Win32Error(PCWSTR operation, DWORD code)
{
    fwprintf(stderr, L"%ls failed (Win32 %lu).\n", operation, (unsigned long)code);
    return FALSE;
}

static BOOL FindPwm2(HDEVINFO set, PCWSTR expected,
    SP_DEVICE_INTERFACE_DETAIL_DATA_W **matched)
{
    for (DWORD index = 0; ; ++index) {
        SP_DEVICE_INTERFACE_DATA iface = { 0 };
        iface.cbSize = sizeof(iface);
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &GUID_DEVINTERFACE_PWM_CONTROLLER,
                index, &iface)) {
            DWORD error = GetLastError();
            if (error != ERROR_NO_MORE_ITEMS)
                return Win32Error(L"SetupDiEnumDeviceInterfaces", error);
            if (*matched)
                return TRUE;
            fwprintf(stderr, L"No active PWM controller interface on %ls.\n", expected);
            return FALSE;
        }
        if (!(iface.Flags & SPINT_ACTIVE) || (iface.Flags & SPINT_REMOVED))
            continue;
        if (*matched) {
            fwprintf(stderr, L"Multiple active PWM controller interfaces on %ls.\n", expected);
            return FALSE;
        }

        DWORD bytes = 0;
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, NULL, 0, &bytes, NULL)) {
            fwprintf(stderr, L"Unexpected SetupAPI size query result.\n");
            return FALSE;
        }
        DWORD error = GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER)
            return Win32Error(L"SetupDiGetDeviceInterfaceDetailW (size)", error);
        if (bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            fwprintf(stderr, L"Invalid interface detail size.\n");
            return FALSE;
        }

        SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = malloc(bytes);
        if (!detail)
            return Win32Error(L"Allocating interface details", ERROR_OUTOFMEMORY);
        *matched = detail;
        detail->cbSize = sizeof(*detail);

        SP_DEVINFO_DATA owner = { 0 };
        owner.cbSize = sizeof(owner);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, bytes, NULL, &owner))
            return Win32Error(L"SetupDiGetDeviceInterfaceDetailW", GetLastError());
        size_t pathChars = (bytes - offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath)) /
            sizeof(WCHAR);
        if (!detail->DevicePath[0] || !wmemchr(detail->DevicePath, L'\0', pathChars)) {
            fwprintf(stderr, L"Invalid SetupAPI device interface path.\n");
            return FALSE;
        }
        WCHAR instance[MAX_DEVICE_ID_LEN];
        if (!SetupDiGetDeviceInstanceIdW(set, &owner, instance, ARRAYSIZE(instance), NULL))
            return Win32Error(L"SetupDiGetDeviceInstanceIdW", GetLastError());
        WCHAR service[64];
        if (!Equal(instance, expected) || !HasPwmHardwareId(set, &owner) ||
            !IsPwmService(set, &owner, service, sizeof(service))) {
            fwprintf(stderr, L"Interface owner %ls failed the instance, hardware ID or sunxi_pwm service check.\n",
                instance);
            return FALSE;
        }
        wprintf(L"Verified instance: %ls\nService: %ls\n", instance, service);
    }
}

static BOOL ReadControllerInfo(PCWSTR path)
{
    HANDLE controller = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (controller == INVALID_HANDLE_VALUE)
        return Win32Error(L"CreateFileW (PWM controller read handle)", GetLastError());

    PWM_CONTROLLER_INFO info = { 0 };
    DWORD bytes = 0;
    BOOL success = DeviceIoControl(controller, IOCTL_PWM_CONTROLLER_GET_INFO,
        NULL, 0, &info, sizeof(info), &bytes, NULL);
    DWORD error = success ? ERROR_SUCCESS : GetLastError();
    if (!CloseHandle(controller))
        return Win32Error(L"CloseHandle", GetLastError());
    if (!success)
        return Win32Error(L"IOCTL_PWM_CONTROLLER_GET_INFO", error);
    if (bytes != sizeof(info) || info.Size != sizeof(info) || info.PinCount != 10 ||
        !info.MinimumPeriod || info.MaximumPeriod < info.MinimumPeriod) {
        fwprintf(stderr, L"Unexpected A7Z PWM2 capability response.\n");
        return FALSE;
    }

    wprintf(L"Controller reports %lu hardware channels.\nMinimum period: %llu ps\n"
        L"Maximum period: %llu ps\n",
        (unsigned long)info.PinCount, (unsigned long long)info.MinimumPeriod,
        (unsigned long long)info.MaximumPeriod);
    return TRUE;
}

int wmain(int argc, WCHAR **argv)
{
    if (argc != 3 || !Equal(argv[1], L"--instance") || !Equal(argv[2], Pwm2Instance)) {
        fwprintf(stderr, L"Usage: pwm2-probe.exe --instance \"%ls\"\n", Pwm2Instance);
        return 2;
    }

    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_PWM_CONTROLLER,
        argv[2], NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) {
        Win32Error(L"SetupDiGetClassDevsW", GetLastError());
        return 1;
    }

    SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = NULL;
    BOOL found = FindPwm2(set, argv[2], &detail);
    SetupDiDestroyDeviceInfoList(set);
    BOOL success = FALSE;
    if (found) {
        wprintf(L"PWM controller interface: %ls\n", detail->DevicePath);
        fflush(stdout);
        success = ReadControllerInfo(detail->DevicePath);
    }
    free(detail);
    return success ? 0 : 1;
}

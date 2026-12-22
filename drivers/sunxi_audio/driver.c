/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <windef.h>
#include <wdf.h>
#define NOBITMAP
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <acx.h>
#include "../../lib/sunxi_common/sunxi_common.h"

NTSTATUS SunxiAudioI2sAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init);
NTSTATUS SunxiAudioHdmiAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init);
NTSTATUS SunxiAudioDmicAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init);
NTSTATUS SunxiAudioSpdifAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init);

static BOOLEAN MultiSzContainsW(_In_reads_(chCount) PCWSTR buf, _In_ SIZE_T chCount, _In_ PCWSTR needle)
{
    SIZE_T nlen = 0u;
    while (needle[nlen] != L'\0') ++nlen;
    if (nlen == 0u || chCount < nlen) return FALSE;
    for (SIZE_T i = 0u; i + nlen <= chCount; ++i) {
        BOOLEAN match = TRUE;
        for (SIZE_T j = 0u; j < nlen; ++j) {
            WCHAR a = buf[i + j];
            WCHAR b = needle[j];
            if (a >= L'a' && a <= L'z') a = (WCHAR)(a - L'a' + L'A');
            if (b >= L'a' && b <= L'z') b = (WCHAR)(b - L'a' + L'A');
            if (a != b) { match = FALSE; break; }
        }
        if (match) return TRUE;
    }
    return FALSE;
}

static EVT_WDF_DRIVER_DEVICE_ADD SunxiAudioDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD SunxiAudioUnload;

static NTSTATUS SunxiAudioDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    WCHAR hwIds[256];
    ULONG bytes = 0u;
    RtlZeroMemory(hwIds, sizeof(hwIds));

    NTSTATUS st = WdfFdoInitQueryProperty(
        Init, DevicePropertyHardwareID, sizeof(hwIds) - sizeof(WCHAR), hwIds, &bytes);
    if (!NT_SUCCESS(st) || bytes < sizeof(WCHAR)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    SIZE_T chars = bytes / sizeof(WCHAR);
    if (MultiSzContainsW(hwIds, chars, L"RADXA700")) {
        return SunxiAudioI2sAdd(Driver, Init);
    }
    if (MultiSzContainsW(hwIds, chars, L"RADXA710")) {
        return SunxiAudioHdmiAdd(Driver, Init);
    }
    if (MultiSzContainsW(hwIds, chars, L"RADXA720")) {
        return SunxiAudioDmicAdd(Driver, Init);
    }
    if (MultiSzContainsW(hwIds, chars, L"RADXA730")) {
        return SunxiAudioSpdifAdd(Driver, Init);
    }
    return STATUS_NOT_SUPPORTED;
}

static VOID SunxiAudioUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, SunxiAudioDeviceAdd);
    cfg.EvtDriverUnload = SunxiAudioUnload;

    WDFDRIVER driver = NULL;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, &driver);
    if (!NT_SUCCESS(status)) {
        SunxiLogUnregister();
        return status;
    }

    ACX_DRIVER_CONFIG acx;
    ACX_DRIVER_CONFIG_INIT(&acx);
    status = AcxDriverInitialize(driver, &acx);
    if (!NT_SUCCESS(status)) {
        SunxiLogUnregister();
    }
    return status;
}

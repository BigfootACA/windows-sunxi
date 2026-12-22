/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "fan.h"
#include <initguid.h>
#include <wdmguid.h>
#include <poclass.h>
#include <ntstrsafe.h>

static NTSTATUS ReadUlongAt(SUNXI_ARG package, ULONG index, PULONG out)
{
    SUNXI_ARG item;
    ULONGLONG value = 0;
    NTSTATUS status = SunxiElement(package, index, &item);
    if (NT_SUCCESS(status)) status = SunxiInteger(item, &value);
    if (NT_SUCCESS(status) && value > MAXULONG) status = STATUS_ACPI_INVALID_DATA;
    if (NT_SUCCESS(status)) *out = (ULONG)value;
    return status;
}

static BOOLEAN ValidRootedPath(PCSTR path)
{
    if (*path++ != '\\') return FALSE;
    for (;;) {
        ULONG length = 0;
        while (*path && *path != '.') {
            CHAR c = *path++;
            if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (length && c >= '0' && c <= '9'))) return FALSE;
            if (++length > 4) return FALSE;
        }
        if (!length) return FALSE;
        if (!*path) return TRUE;
        ++path;
    }
}

EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(raw);
    if (resources && WdfCmResourceListGetCount(resources)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    static const SUNXI_VARIANT variants[] = {{"pwm-fan", NULL}};
    const SUNXI_VARIANT *match;
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG pwms = NULL, levels = NULL, item = NULL;
    PCSTR provider = NULL;
    FAN *fan = FanContext(device);
    ULONG channel = 0, periodNs = 0, flags = 0;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd, variants, RTL_NUMBER_OF(variants), &match);
    if (NT_SUCCESS(status)) status = SunxiProperty(dsd, "pwms", &pwms);
    if (NT_SUCCESS(status)) status = SunxiElement(pwms, 0, &item);
    if (NT_SUCCESS(status)) status = SunxiString(item, &provider);
    if (NT_SUCCESS(status) && !ValidRootedPath(provider)) status = STATUS_ACPI_INVALID_DATA;
    if (NT_SUCCESS(status)) status = RtlStringCchCopyA(fan->Provider,
        RTL_NUMBER_OF(fan->Provider), provider);
    if (NT_SUCCESS(status)) status = ReadUlongAt(pwms, 1, &channel);
    if (NT_SUCCESS(status)) status = ReadUlongAt(pwms, 2, &periodNs);
    if (NT_SUCCESS(status)) status = ReadUlongAt(pwms, 3, &flags);
    if (NT_SUCCESS(status) && SunxiElement(pwms, 4, &item) != STATUS_NO_MORE_ENTRIES)
        status = STATUS_ACPI_INVALID_DATA;
    if (NT_SUCCESS(status) && (channel >= 32 || periodNs == 0 || (flags & ~1u) != 0))
        status = STATUS_ACPI_INVALID_DATA;
    if (NT_SUCCESS(status)) {
        fan->Channel = channel;
        fan->PeriodPs = (ULONGLONG)periodNs * 1000ULL;
        fan->ActiveLow = (flags & 1u) != 0;
        status = SunxiProperty(dsd, "cooling-levels", &levels);
    }
    fan->LevelCount = 0;
    for (ULONG i = 0; NT_SUCCESS(status); ++i) {
        ULONGLONG value = 0;
        NTSTATUS elemStatus = SunxiElement(levels, i, &item);
        if (elemStatus == STATUS_NO_MORE_ENTRIES) break;
        if (!NT_SUCCESS(elemStatus)) { status = elemStatus; break; }
        if (i >= FAN_MAX_LEVELS) { status = STATUS_ACPI_INVALID_DATA; break; }
        status = SunxiInteger(item, &value);
        if (!NT_SUCCESS(status)) break;
        if (value > 255 || (i > 0 && value < fan->Levels[i - 1])) {
            status = STATUS_ACPI_INVALID_DATA;
            break;
        }
        fan->Levels[i] = (ULONG)value;
        fan->LevelCount = i + 1;
    }
    if (NT_SUCCESS(status) && (fan->LevelCount == 0 || fan->Levels[fan->LevelCount - 1] == 0))
        status = STATUS_ACPI_INVALID_DATA;
    ExFreePool(dsd);
    return status;
}

EVT_WDF_DEVICE_D0_ENTRY Enter;
NTSTATUS Enter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    FAN *fan = FanContext(device);
    NTSTATUS status = FanAcquire(fan);
    if (NT_SUCCESS(status)) InterlockedExchange(&fan->Ready, TRUE);
    return status;
}

EVT_WDF_DEVICE_D0_EXIT Leave;
NTSTATUS Leave(WDFDEVICE device, WDF_POWER_DEVICE_STATE next)
{
    UNREFERENCED_PARAMETER(next);
    FAN *fan = FanContext(device);
    InterlockedExchange(&fan->Ready, FALSE);
    if (fan->Lease) {
        ZwClose(fan->Lease);
        fan->Lease = NULL;
    }
    return STATUS_SUCCESS;
}

static VOID Reference(PVOID context) { WdfObjectReference((WDFDEVICE)context); }
static VOID Dereference(PVOID context) { WdfObjectDereference((WDFDEVICE)context); }
static VOID Active(PVOID context, BOOLEAN engaged)
{
    // Both requests resolve to the verified full-duty firmware baseline.
    // The callback never touches the file handle, including across D0 exit.
    InterlockedExchange(&FanContext((WDFDEVICE)context)->CoolingRequested, engaged != FALSE);
}

EVT_WDF_DEVICE_PROCESS_QUERY_INTERFACE_REQUEST Check;
NTSTATUS Check(WDFDEVICE device, LPGUID type, PINTERFACE exposed, PVOID extra)
{
    UNREFERENCED_PARAMETER(type); UNREFERENCED_PARAMETER(exposed); UNREFERENCED_PARAMETER(extra);
    return InterlockedCompareExchange(&FanContext(device)->Ready, 0, 0) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

EVT_WDF_DRIVER_DEVICE_ADD Add;
NTSTATUS Add(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = Prepare;
    pnp.EvtDeviceD0Entry = Enter;
    pnp.EvtDeviceD0Exit = Leave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES a;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, FAN);
    a.ExecutionLevel = WdfExecutionLevelPassive;
    WDFDEVICE device;
    NTSTATUS status = WdfDeviceCreate(&init, &a, &device);
    if (!NT_SUCCESS(status)) return status;
    THERMAL_COOLING_INTERFACE iface = {0};
    iface.Size = sizeof(iface);
    iface.Version = THERMAL_COOLING_INTERFACE_VERSION;
    iface.Context = device;
    iface.InterfaceReference = Reference;
    iface.InterfaceDereference = Dereference;
    iface.ActiveCooling = Active;
    WDF_QUERY_INTERFACE_CONFIG cfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&cfg, (PINTERFACE)&iface, &GUID_THERMAL_COOLING_INTERFACE, Check);
    return WdfDeviceAddQueryInterface(device, &cfg);
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, Add);
    return WdfDriverCreate(object, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

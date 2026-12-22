/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntifs.h>
#include "fan.h"
#include <initguid.h>
#include <pwm.h>
#include <ntstrsafe.h>

static NTSTATUS OpenPath(PCUNICODE_STRING name, ACCESS_MASK access, ULONG share, PHANDLE handle)
{
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK ios;
    InitializeObjectAttributes(&attributes, (PUNICODE_STRING)name,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    return ZwCreateFile(handle, access | SYNCHRONIZE, &attributes, &ios, NULL, 0, share,
        FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
}

static NTSTATUS Get(HANDLE file, ULONG code, PVOID out, ULONG bytes)
{
    IO_STATUS_BLOCK ios = {0};
    NTSTATUS status = ZwDeviceIoControlFile(file, NULL, NULL, NULL, &ios,
        code, NULL, 0, out, bytes);
    if (!NT_SUCCESS(status)) return status;
    return ios.Information == bytes ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static PDEVICE_OBJECT Base(HANDLE file)
{
    PFILE_OBJECT object;
    if (!NT_SUCCESS(ObReferenceObjectByHandle(file, 0, *IoFileObjectType,
        KernelMode, (PVOID *)&object, NULL))) return NULL;
    PDEVICE_OBJECT pdo = IoGetDeviceAttachmentBaseRef(IoGetRelatedDeviceObject(object));
    ObDereferenceObject(object);
    return pdo;
}

// ACPI may expose omitted trailing NameSeg underscores in the expanded form.
static BOOLEAN SamePath(PCSTR a, PCSTR b)
{
    if (*a++ != '\\' || *b++ != '\\') return FALSE;
    for (;;) {
        for (ULONG i = 0; i < 4; ++i) {
            CHAR x = !*a || *a == '.' ? '_' : *a++;
            CHAR y = !*b || *b == '.' ? '_' : *b++;
            if (x >= 'a' && x <= 'z') x -= 'a' - 'A';
            if (y >= 'a' && y <= 'z') y -= 'a' - 'A';
            if (x != y) return FALSE;
        }
        if (!*a || !*b) return *a == *b;
        if (*a++ != '.' || *b++ != '.') return FALSE;
    }
}

static BOOLEAN Matches(PDEVICE_OBJECT pdo, PCSTR expected)
{
    const ULONG size = 64 * 1024;
    ACPI_ENUM_CHILDREN_INPUT_BUFFER input = {0};
    PACPI_ENUM_CHILDREN_OUTPUT_BUFFER out = ExAllocatePool2(POOL_FLAG_PAGED, size, 'nFaS');
    if (!out) return FALSE;
    input.Signature = ACPI_ENUM_CHILDREN_INPUT_BUFFER_SIGNATURE;
    input.Flags = ENUM_CHILDREN_IMMEDIATE_ONLY;
    KEVENT done;
    IO_STATUS_BLOCK ios = {0};
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_ACPI_ENUM_CHILDREN, pdo, &input, sizeof(input),
        out, size, FALSE, &done, &ios);
    BOOLEAN match = FALSE;
    if (irp) {
        NTSTATUS status = IoCallDriver(pdo, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
            status = ios.Status;
        }
        if (NT_SUCCESS(status) && ios.Information >= FIELD_OFFSET(ACPI_ENUM_CHILDREN_OUTPUT_BUFFER, Children) &&
            ios.Information <= size && out->Signature == ACPI_ENUM_CHILDREN_OUTPUT_BUFFER_SIGNATURE) {
            PUCHAR end = (PUCHAR)out + ios.Information;
            PACPI_ENUM_CHILD child = out->Children;
            PCSTR self = NULL;
            ULONG shortest = MAXULONG;
            for (ULONG i = 0; i < out->NumberOfChildren; ++i) {
                if ((PUCHAR)child > end || (SIZE_T)(end - (PUCHAR)child) < FIELD_OFFSET(ACPI_ENUM_CHILD, Name) ||
                    !child->NameLength || child->NameLength > (SIZE_T)(end - (PUCHAR)child->Name) ||
                    child->Name[0] != '\\' || child->Name[child->NameLength-1] != 0 ||
                    strlen(child->Name) + 1 != child->NameLength) { self = NULL; break; }
                if (child->NameLength < shortest) { self = child->Name; shortest = child->NameLength; }
                child = ACPI_ENUM_CHILD_NEXT(child);
            }
            if (self) match = SamePath(self, expected);
        }
    }
    ExFreePool(out);
    return match;
}

static NTSTATUS ValidateLease(const FAN *fan, HANDLE controller, PCUNICODE_STRING path, PDEVICE_OBJECT pdo, PHANDLE lease)
{
    PWM_CONTROLLER_GET_INFO_OUTPUT info = {0};
    PWM_CONTROLLER_GET_ACTUAL_PERIOD_OUTPUT period = {0};
    NTSTATUS status = Get(controller, IOCTL_PWM_CONTROLLER_GET_INFO, &info, sizeof(info));
    const PWM_PERIOD expected = fan->PeriodPs;
    if (!NT_SUCCESS(status)) return status;
    if (info.Size < sizeof(info) || info.PinCount <= fan->Channel || info.MinimumPeriod > expected ||
        info.MaximumPeriod < expected) return STATUS_DEVICE_CONFIGURATION_ERROR;
    status = Get(controller, IOCTL_PWM_CONTROLLER_GET_ACTUAL_PERIOD, &period, sizeof(period));
    if (!NT_SUCCESS(status)) return status;
    if (period.ActualPeriod != expected) return STATUS_DEVICE_CONFIGURATION_ERROR;
    WCHAR suffix[16];
    status = RtlStringCchPrintfW(suffix, RTL_NUMBER_OF(suffix), L"\\%lu", fan->Channel);
    if (!NT_SUCCESS(status)) return status;
    SIZE_T suffixBytes = wcslen(suffix) * sizeof(WCHAR);
    if (path->Length > MAXUSHORT - suffixBytes - sizeof(WCHAR)) return STATUS_NAME_TOO_LONG;
    UNICODE_STRING pin = {0};
    pin.MaximumLength = (USHORT)(path->Length + suffixBytes + sizeof(WCHAR));
    pin.Buffer = ExAllocatePool2(POOL_FLAG_PAGED, pin.MaximumLength, 'nFaS');
    if (!pin.Buffer) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyUnicodeString(&pin, path);
    status = RtlAppendUnicodeToString(&pin, suffix);
    HANDLE file = NULL;
    if (NT_SUCCESS(status)) status = OpenPath(&pin, FILE_GENERIC_READ | FILE_GENERIC_WRITE, FILE_SHARE_READ, &file);
    ExFreePool(pin.Buffer);
    if (!NT_SUCCESS(status)) return status;
    PDEVICE_OBJECT actual = Base(file);
    if (actual != pdo) status = STATUS_NO_SUCH_DEVICE;
    if (actual) ObDereferenceObject(actual);
    PWM_PIN_GET_POLARITY_OUTPUT pol = {0};
    PWM_PIN_IS_STARTED_OUTPUT started = {0};
    PWM_PIN_GET_ACTIVE_DUTY_CYCLE_PERCENTAGE_OUTPUT duty = {0};
    if (NT_SUCCESS(status)) status = Get(file, IOCTL_PWM_PIN_GET_POLARITY, &pol, sizeof(pol));
    if (NT_SUCCESS(status)) status = Get(file, IOCTL_PWM_PIN_IS_STARTED, &started, sizeof(started));
    if (NT_SUCCESS(status)) status = Get(file, IOCTL_PWM_PIN_GET_ACTIVE_DUTY_CYCLE_PERCENTAGE, &duty, sizeof(duty));
    if (NT_SUCCESS(status)) {
        PWM_POLARITY expectedPol = fan->ActiveLow ? PWM_ACTIVE_LOW : PWM_ACTIVE_HIGH;
        BOOLEAN fullMax = fan->LevelCount > 0 && fan->Levels[fan->LevelCount - 1] == 255;
        BOOLEAN dutyOk = fullMax ? (duty.Percentage == MAXULONGLONG) : (duty.Percentage != 0);
        if (pol.Polarity != expectedPol || !started.IsStarted || !dutyOk)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (NT_SUCCESS(status)) *lease = file;
    else ZwClose(file);
    return status;
}

NTSTATUS FanAcquire(FAN *fan)
{
    PWSTR links = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_PWM_CONTROLLER, NULL, 0, &links);
    if (!NT_SUCCESS(status)) return status;
    status = STATUS_NO_SUCH_DEVICE;
    for (PWSTR link = links; *link; link += wcslen(link) + 1) {
        UNICODE_STRING path;
        HANDLE controller;
        RtlInitUnicodeString(&path, link);
        if (!NT_SUCCESS(OpenPath(&path, FILE_GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &controller))) continue;
        PDEVICE_OBJECT pdo = Base(controller);
        BOOLEAN match = pdo && Matches(pdo, fan->Provider);
        if (match) status = ValidateLease(fan, controller, &path, pdo, &fan->Lease);
        if (pdo) ObDereferenceObject(pdo);
        ZwClose(controller);
        if (match) break;
    }
    ExFreePool(links);
    return status;
}

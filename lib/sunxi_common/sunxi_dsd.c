/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_common.h"
#include <string.h>
#define DSD_LIMIT (1024u * 1024u)
#define ARG_HEADER FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data)
static NTSTATUS Next(const UCHAR **p, const UCHAR *end, SUNXI_ARG *value)
{
    SUNXI_ARG a;
    ULONG size;
    if (*p == end) return STATUS_NO_MORE_ENTRIES;
    if ((SIZE_T)(end - *p) < ARG_HEADER) return STATUS_ACPI_INVALID_DATA;
    a = (SUNXI_ARG)*p;
    size = ARG_HEADER + max(sizeof(ULONG), a->DataLength);
    if (size > (SIZE_T)(end - *p)) return STATUS_ACPI_INVALID_DATA;
    *value = a;
    *p += size;
    return STATUS_SUCCESS;
}
NTSTATUS SunxiEvaluatePackage(PDEVICE_OBJECT pdo, const CHAR name[4], SUNXI_DSD *dsd)
{
    ACPI_EVAL_INPUT_BUFFER in = {0};
    ULONG size = 1024;
    if (!pdo || !name || !dsd) return STATUS_INVALID_PARAMETER;
    *dsd = NULL;
    in.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(in.MethodName, name, 4);
    while (size <= DSD_LIMIT) {
        SUNXI_DSD out = ExAllocatePool2(POOL_FLAG_NON_PAGED, size, 'dDxS');
        IO_STATUS_BLOCK ios = {0};
        KEVENT event;
        PIRP irp;
        NTSTATUS s;
        if (!out) return STATUS_INSUFFICIENT_RESOURCES;
        KeInitializeEvent(&event, NotificationEvent, FALSE);
        irp = IoBuildDeviceIoControlRequest(IOCTL_ACPI_EVAL_METHOD, pdo, &in, sizeof(in),
            out, size, FALSE, &event, &ios);
        if (!irp) { ExFreePool(out); return STATUS_INSUFFICIENT_RESOURCES; }
        s = IoCallDriver(pdo, irp);
        if (s == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            s = ios.Status;
        }
        if (s == STATUS_BUFFER_OVERFLOW || s == STATUS_BUFFER_TOO_SMALL) {
            ExFreePool(out);
            size *= 2;
            continue;
        }
        if (NT_SUCCESS(s)) {
            if (ios.Information < (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) ||
                out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || out->Length > size ||
                out->Length > ios.Information || out->Length < (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument))
                s = STATUS_ACPI_INVALID_DATA;
            else { *dsd = out; return STATUS_SUCCESS; }
        }
        ExFreePool(out);
        return s;
    }
    return STATUS_BUFFER_OVERFLOW;
}
NTSTATUS SunxiEvaluateDsd(PDEVICE_OBJECT pdo, SUNXI_DSD *dsd)
{
    return SunxiEvaluatePackage(pdo, "_DSD", dsd);
}
NTSTATUS SunxiElement(SUNXI_ARG package, ULONG index, SUNXI_ARG *value)
{
    const UCHAR *cursor, *end;
    NTSTATUS s;
    if (!package || !value || package->Type != ACPI_METHOD_ARGUMENT_PACKAGE) return STATUS_OBJECT_TYPE_MISMATCH;
    cursor = package->Data;
    end = cursor + package->DataLength;
    do { s = Next(&cursor, end, value); } while (NT_SUCCESS(s) && index--);
    return s;
}
NTSTATUS SunxiInteger(SUNXI_ARG arg, ULONGLONG *value)
{
    if (!arg || !value || arg->Type != ACPI_METHOD_ARGUMENT_INTEGER ||
        (arg->DataLength != 4 && arg->DataLength != 8)) return STATUS_OBJECT_TYPE_MISMATCH;
    *value = 0;
    RtlCopyMemory(value, arg->Data, arg->DataLength);
    return STATUS_SUCCESS;
}
NTSTATUS SunxiString(SUNXI_ARG arg, PCSTR *value)
{
    if (!arg || !value || arg->Type != ACPI_METHOD_ARGUMENT_STRING || !arg->DataLength ||
        memchr(arg->Data, 0, arg->DataLength) != arg->Data + arg->DataLength - 1)
        return STATUS_OBJECT_TYPE_MISMATCH;
    *value = (PCSTR)arg->Data;
    return STATUS_SUCCESS;
}
NTSTATUS SunxiReference(SUNXI_ARG arg, PCSTR *path)
{
    NTSTATUS s = SunxiString(arg, path);
    if (NT_SUCCESS(s) && **path != '\\') return STATUS_ACPI_INVALID_DATA;
    return s;
}
NTSTATUS SunxiProperty(SUNXI_DSD dsd, PCSTR name, SUNXI_ARG *value)
{
    static const UCHAR uuid[] = {0x14,0xd8,0xff,0xda,0xba,0x6e,0x8c,0x4d,0x8a,0x91,0xbc,0x9b,0xbf,0x4a,0xa3,0x01};
    const UCHAR *cursor, *end;
    ULONG i;
    if (!dsd || !name || !value) return STATUS_INVALID_PARAMETER;
    cursor = (const UCHAR *)dsd->Argument;
    end = (const UCHAR *)dsd + dsd->Length;
    for (i = 0; i < dsd->Count; i += 2) {
        SUNXI_ARG id, properties;
        const UCHAR *p, *limit;
        if (!NT_SUCCESS(Next(&cursor,end,&id)) || !NT_SUCCESS(Next(&cursor,end,&properties)))
            return STATUS_ACPI_INVALID_DATA;
        if (id->Type != ACPI_METHOD_ARGUMENT_BUFFER || id->DataLength != sizeof(uuid) ||
            memcmp(id->Data,uuid,sizeof(uuid))) continue;
        if (properties->Type != ACPI_METHOD_ARGUMENT_PACKAGE) return STATUS_ACPI_INVALID_DATA;
        p = properties->Data;
        limit = p + properties->DataLength;
        while (p < limit) {
            SUNXI_ARG pair, key, val;
            PCSTR text;
            if (!NT_SUCCESS(Next(&p,limit,&pair)) || !NT_SUCCESS(SunxiElement(pair,0,&key)) ||
                !NT_SUCCESS(SunxiElement(pair,1,&val)) || !NT_SUCCESS(SunxiString(key,&text)))
                return STATUS_ACPI_INVALID_DATA;
            if (strcmp(text,name) == 0) { *value = val; return STATUS_SUCCESS; }
        }
    }
    return STATUS_NOT_FOUND;
}

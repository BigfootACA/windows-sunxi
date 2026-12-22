/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <aux_klib.h>

static BOOLEAN Intersects(ULONGLONG base, ULONG length, ULONGLONG gas)
{
    return gas >= base ? gas - base < length : base - gas < sizeof(ULONG);
}

// Run before mapping either address. All failures leave ownership with firmware.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS UartCheckSpcr(PHYSICAL_ADDRESS raw, PHYSICAL_ADDRESS translated, ULONG length)
{
    ULONG bytes = 0, actual = 0, count = 0, tableLength;
    ULONG *ids = NULL;
    UCHAR *table = NULL, checksum = 0;
    ULONGLONG address;
    NTSTATUS status = AuxKlibInitialize();
    if (!NT_SUCCESS(status)) return status;
    status = AuxKlibEnumerateSystemFirmwareTables('ACPI',NULL,0,&bytes);
    if (!NT_SUCCESS(status) && status != STATUS_BUFFER_TOO_SMALL) return status;
    if (!bytes || bytes > 65536 || bytes % sizeof(ULONG)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    ids = ExAllocatePool2(POOL_FLAG_PAGED,bytes,'sUrA');
    if (!ids) return STATUS_INSUFFICIENT_RESOURCES;
    status = AuxKlibEnumerateSystemFirmwareTables('ACPI',ids,bytes,&actual);
    if (NT_SUCCESS(status)) {
        if (actual != bytes) status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else for (ULONG i=0;i<actual/sizeof(ULONG);i++) if (ids[i]=='RCPS') count++;
    }
    ExFreePool(ids);
    if (!NT_SUCCESS(status) || !count) return status;
    if (count != 1) return STATUS_DEVICE_CONFIGURATION_ERROR;
    bytes = 0;
    status = AuxKlibGetSystemFirmwareTable('ACPI','RCPS',NULL,0,&bytes);
    if (!NT_SUCCESS(status) && status != STATUS_BUFFER_TOO_SMALL) return status;
    if (bytes < 80 || bytes > 65536) return STATUS_DEVICE_CONFIGURATION_ERROR;
    table = ExAllocatePool2(POOL_FLAG_PAGED,bytes,'sUrA');
    if (!table) return STATUS_INSUFFICIENT_RESOURCES;
    status = AuxKlibGetSystemFirmwareTable('ACPI','RCPS',table,bytes,&actual);
    if (NT_SUCCESS(status)) {
        RtlCopyMemory(&tableLength,table+4,4);
        RtlCopyMemory(&address,table+44,8);
        for (ULONG i=0;i<bytes;i++) checksum=(UCHAR)(checksum+table[i]);
        if (actual!=bytes || tableLength!=bytes || RtlCompareMemory(table,"SPCR",4)!=4 ||
            checksum || table[40]!=0 || table[42]!=0 || table[43]>3 || !address ||
            Intersects((ULONGLONG)raw.QuadPart,length,address) ||
            Intersects((ULONGLONG)translated.QuadPart,length,address))
            status=STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    ExFreePool(table);
    return status;
}

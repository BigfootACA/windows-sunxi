/* SPDX-License-Identifier: GPL-2.0-or-later */
// Included exclusively in a board verification build. No escape
// opcode or user request data can arm a fault. Only the selected
// process, ticket and operation consume the one-shot test case.
static ULONG NpuBoardCase(NPU_ADAPTER *a, ULONG op)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (op != SunxiNpuEscCompactTiles && op != SunxiNpuEscFilterBank && op != SunxiNpuEscNbgReuse))
        return 0;
    HANDLE key;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(a->Pdo,PLUGPLAY_REGKEY_DRIVER,KEY_QUERY_VALUE,&key)))
        return 0;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"Vip9000BoardVerifyOnce");
    ULONG storage[8] = {0}, length = 0;
    PKEY_VALUE_PARTIAL_INFORMATION value = (PKEY_VALUE_PARTIAL_INFORMATION)storage;
    NTSTATUS st = ZwQueryValueKey(key,&name,KeyValuePartialInformation,storage,sizeof(storage),&length);
    ZwClose(key);
    if (!NT_SUCCESS(st) || value->Type != REG_BINARY || value->DataLength != 4u*sizeof(ULONG)) return 0;
    ULONG fields[4];
    RtlCopyMemory(fields,value->Data,sizeof(fields));
    if (fields[0] != HandleToULong(PsGetCurrentProcessId()) || fields[1] != op ||
        !fields[2] || fields[2] == a->TestSerial || fields[3] < 1 || fields[3] > 5) return 0;
    a->TestSerial = fields[2];
    return fields[3];
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_mmio.h"
static BOOLEAN Valid(const SUNXI_MMIO *m, ULONG offset)
{
    return m && m->Base && (((ULONG_PTR)m->Base | offset) & 3) == 0 &&
        m->Length >= sizeof(ULONG) && offset <= m->Length - sizeof(ULONG);
}
NTSTATUS SunxiRead32(const SUNXI_MMIO *m, ULONG offset, ULONG *value)
{
    if (!value || !Valid(m, offset)) return STATUS_INVALID_PARAMETER;
    *value = READ_REGISTER_ULONG((PULONG)(m->Base + offset));
    return STATUS_SUCCESS;
}
NTSTATUS SunxiWrite32(const SUNXI_MMIO *m, ULONG offset, ULONG value)
{
    if (!Valid(m, offset)) return STATUS_INVALID_PARAMETER;
    WRITE_REGISTER_ULONG((PULONG)(m->Base + offset), value);
    return STATUS_SUCCESS;
}
NTSTATUS SunxiModify32(const SUNXI_MMIO *m, ULONG offset, ULONG mask, ULONG bits)
{
    ULONG value;
    NTSTATUS status = SunxiRead32(m, offset, &value);
    if (!NT_SUCCESS(status)) return status;
    return SunxiWrite32(m, offset, (value & ~mask) | (bits & mask));
}
NTSTATUS SunxiPoll32(const SUNXI_MMIO *m, ULONG offset, ULONG mask, ULONG expected, ULONG timeoutUs)
{
    ULONG value;
    ULONGLONG counter;
    ULONGLONG start = KeQueryInterruptTimePrecise(&counter);
    if (expected & ~mask) return STATUS_INVALID_PARAMETER;
    for (;;) {
        NTSTATUS status = SunxiRead32(m, offset, &value);
        if (!NT_SUCCESS(status)) return status;
        if ((value & mask) == expected) return STATUS_SUCCESS;
        if (KeQueryInterruptTimePrecise(&counter) - start >= (ULONGLONG)timeoutUs * 10)
            return STATUS_IO_TIMEOUT;
        KeStallExecutionProcessor(1);
    }
}

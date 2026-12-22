/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pep.h"
#include "dmc.h"
#include "npu_clock.h"
#include "media_opp.h"
#include "media_clock_map.h"
#include <initguid.h>
#include "../../lib/sunxi_common/sunxi_npu_clock.h"

static struct {
    KSPIN_LOCK Lock;
    PDEVICE_OBJECT Pdo;
    UNICODE_STRING Link;
    BOOLEAN Ready, Published;
    volatile ULONG *Reg;
    MEDIA_OPPS Table;
    ULONG Current;
    LONG References;
} Npu;

/* F-state requests can arrive at DISPATCH_LEVEL. Never wait or touch
 * the regulator here. ACPI supplies only levels safe on the boot rail. */
static NTSTATUS Activity(PVOID context, BOOLEAN busy, ULONG *hz)
{
    KIRQL irql;
    if (context != &Npu || !hz) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    KeAcquireSpinLock(&Npu.Lock,&irql);
    if (Npu.Reg) {
        const MEDIA_OPPS *t = &Npu.Table;
        const ULONG next = busy ? t->Count - 1u : t->Boot;
        const ULONG reg = READ_REGISTER_ULONG(Npu.Reg);
        if (MediaOppHz(t,reg) == t->Hz[Npu.Current]) {
            if (next != Npu.Current) {
                WRITE_REGISTER_ULONG(Npu.Reg,(reg & ~MEDIA_CLK_FIELDS) | t->Config[next]);
                KeStallExecutionProcessor(1);
            }
            *hz = MediaOppHz(t,READ_REGISTER_ULONG(Npu.Reg));
            if (*hz == t->Hz[next]) {
                Npu.Current = next;
                DmcVote(DmcNpu,busy,1);
                status = STATUS_SUCCESS;
            } else status = STATUS_IO_DEVICE_ERROR;
        }
    }
    KeReleaseSpinLock(&Npu.Lock,irql);
    return status;
}

VOID PepNpuClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    if (!Npu.Ready) {
        KeInitializeSpinLock(&Npu.Lock);
        Npu.Ready = TRUE;
    }
    if (pdo) Npu.Pdo = pdo;
    MEDIA_OPPS table;
    if (!Npu.Pdo || Npu.Reg || !MediaOppRead(Npu.Pdo,"npu",FALSE,&table) ||
        table.Count < 2 || table.Boot != 0) return;
    volatile ULONG *reg = MediaMapClock("sunxi,npu-clock",Npu.Pdo,raw,translated);
    if (!reg) return;
    if (MediaOppHz(&table,READ_REGISTER_ULONG(reg)) != table.Hz[table.Boot] ||
        !NT_SUCCESS(IoRegisterDeviceInterface(Npu.Pdo,&GUID_SUNXI_NPU_CLOCK,NULL,&Npu.Link))) {
        MmUnmapIoSpace((PVOID)reg,sizeof(ULONG));
        return;
    }
    KIRQL irql;
    KeAcquireSpinLock(&Npu.Lock,&irql);
    Npu.Table = table;
    Npu.Current = table.Boot;
    Npu.Reg = reg;
    KeReleaseSpinLock(&Npu.Lock,irql);
    Npu.Published = NT_SUCCESS(IoSetDeviceInterfaceState(&Npu.Link,TRUE));
    if (!Npu.Published) PepNpuClockDetach();
}

VOID PepNpuClockDetach(VOID)
{
    if (!Npu.Ready) return;
    if (Npu.Published) IoSetDeviceInterfaceState(&Npu.Link,FALSE);
    Npu.Published = FALSE;
    if (Npu.Link.Buffer) RtlFreeUnicodeString(&Npu.Link);
    KIRQL irql;
    KeAcquireSpinLock(&Npu.Lock,&irql);
    volatile ULONG *reg = Npu.Reg;
    Npu.Reg = NULL;
    KeReleaseSpinLock(&Npu.Lock,irql);
    if (reg) MmUnmapIoSpace((PVOID)reg,sizeof(ULONG));
}

static VOID Ref(PVOID c) { UNREFERENCED_PARAMETER(c); InterlockedIncrement(&Npu.References); }
static VOID Unref(PVOID c) { UNREFERENCED_PARAMETER(c); InterlockedDecrement(&Npu.References); }

NTSTATUS PepNpuClockQuery(PIO_STACK_LOCATION stack)
{
    const GUID *type = stack->Parameters.QueryInterface.InterfaceType;
    SUNXI_NPU_CLOCK_INTERFACE *out = (SUNXI_NPU_CLOCK_INTERFACE *)stack->Parameters.QueryInterface.Interface;
    if (!type || !IsEqualGUID(type,&GUID_SUNXI_NPU_CLOCK)) return STATUS_NOT_SUPPORTED;
    if (!out || stack->Parameters.QueryInterface.Version != SUNXI_NPU_CLOCK_VERSION ||
        stack->Parameters.QueryInterface.Size < sizeof(*out)) return STATUS_INVALID_PARAMETER;
    if (!Npu.Published) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(out,sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_NPU_CLOCK_VERSION;
    out->Header.Context = &Npu;
    out->Header.InterfaceReference = Ref;
    out->Header.InterfaceDereference = Unref;
    out->BootHz = Npu.Table.Hz[Npu.Table.Boot];
    out->Activity = Activity;
    Ref(&Npu);
    return STATUS_SUCCESS;
}

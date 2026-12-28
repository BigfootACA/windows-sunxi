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
    *hz = 0;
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
                DmcVote(DmcNpu,busy ? 1u : 0u,1u);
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
    Npu.Published = TRUE;
    KeReleaseSpinLock(&Npu.Lock,irql);
    if (!NT_SUCCESS(IoSetDeviceInterfaceState(&Npu.Link,TRUE))) {
        KeAcquireSpinLock(&Npu.Lock,&irql);
        Npu.Published = FALSE;
        KeReleaseSpinLock(&Npu.Lock,irql);
        PepNpuClockDetach();
    }
}

VOID PepNpuClockDetach(VOID)
{
    if (!Npu.Ready) return;
    KIRQL irql;
    KeAcquireSpinLock(&Npu.Lock,&irql);
    BOOLEAN published = Npu.Published;
    UNICODE_STRING link = Npu.Link;
    volatile ULONG *reg = Npu.Reg;
    Npu.Published = FALSE;
    RtlZeroMemory(&Npu.Link,sizeof(Npu.Link));
    Npu.Reg = NULL;
    DmcVote(DmcNpu,0,1);
    KeReleaseSpinLock(&Npu.Lock,irql);
    if (published) IoSetDeviceInterfaceState(&link,FALSE);
    if (link.Buffer) RtlFreeUnicodeString(&link);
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
    if (!Npu.Ready) return STATUS_DEVICE_NOT_READY;
    KIRQL irql;
    ULONG bootHz = 0;
    BOOLEAN ready;
    KeAcquireSpinLock(&Npu.Lock,&irql);
    ready = Npu.Published && Npu.Reg != NULL;
    if (ready)
        bootHz = Npu.Table.Hz[Npu.Table.Boot];
    KeReleaseSpinLock(&Npu.Lock,irql);
    if (!ready) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(out,sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_NPU_CLOCK_VERSION;
    out->Header.Context = &Npu;
    out->Header.InterfaceReference = Ref;
    out->Header.InterfaceDereference = Unref;
    out->BootHz = bootHz;
    out->Activity = Activity;
    Ref(&Npu);
    return STATUS_SUCCESS;
}

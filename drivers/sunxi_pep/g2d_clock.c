/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * G2D clock levels (GUID_SUNXI_G2D_CLOCK_INTERFACE v1, see
 * drivers/sunxi_g2d/sunxi_g2d_clock_interface.h). The firmware
 * gives PEP0 the word G2D_CLK (CCU +0xA40, PcdSunxiPepG2dClock); sunxi_g2d
 * asks for a level while its engine is idle. Parameters\G2dDvfs = 0 or no
 * such word: no interface, the G2D keeps the firmware's 300 MHz.
 *
 * G2D_CLK (A733 UM 4.1.6.108): [31] gate, [26:24] source (0 PERI0_300M,
 * 1 PERI0_400M, 2/3 video PLLs), [4:0] M - 1.
 */
#include "pep.h"
#include "feature_policy.h"
#include "g2d_clock.h"
#include "media_opp.h"
/* Storage for GUID_SUNXI_G2D_CLOCK_INTERFACE only (pepfx.h's GUIDs are declared above). */
#include <initguid.h>
#include "../sunxi_g2d/sunxi_g2d_clock_interface.h"

#define G2D_CLK_RAW 0x02002A40ULL
#define G2D_CLK_LEN 4u

static struct {
    volatile ULONG *Reg;
    PDEVICE_OBJECT Pdo;
    UNICODE_STRING Link;
    BOOLEAN LinkValid;
    FAST_MUTEX Lock;
    BOOLEAN LockInit;
    MEDIA_OPPS Opp;
    ULONG Levels;
    ULONG Level;
    LONG References;
} G2d;

VOID G2dClockInitialize(VOID)
{
    if (!G2d.LockInit) {
        ExInitializeFastMutex(&G2d.Lock);
        G2d.LockInit = TRUE;
    }
}

static volatile ULONG *MapWord(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    if (!raw || !translated || raw->Count != 1 || translated->Count != 1)
        return NULL;
    const CM_PARTIAL_RESOURCE_LIST *r = &raw->List[0].PartialResourceList;
    const CM_PARTIAL_RESOURCE_LIST *t = &translated->List[0].PartialResourceList;
    if (r->Count != t->Count)
        return NULL;
    for (ULONG i = 0; i < r->Count; ++i) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *rd = &r->PartialDescriptors[i];
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *td = &t->PartialDescriptors[i];
        if (rd->Type == CmResourceTypeDeviceSpecific || td->Type == CmResourceTypeDeviceSpecific)
            break;
        if (rd->Type == CmResourceTypeMemory && td->Type == CmResourceTypeMemory &&
            (ULONGLONG)rd->u.Memory.Start.QuadPart == G2D_CLK_RAW &&
            rd->u.Memory.Length == G2D_CLK_LEN && td->u.Memory.Length == G2D_CLK_LEN)
            return (volatile ULONG *)MmMapIoSpaceEx(td->u.Memory.Start, G2D_CLK_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    }
    return NULL;
}

VOID G2dClockDetach(VOID)
{
    if (!G2d.LockInit)
        return;
    ExAcquireFastMutex(&G2d.Lock);
    volatile ULONG *reg = G2d.Reg;
    UNICODE_STRING link = G2d.Link;
    BOOLEAN hadLink = G2d.LinkValid;
    G2d.Reg = NULL;
    G2d.Levels = 0;
    G2d.LinkValid = FALSE;
    RtlZeroMemory(&G2d.Link, sizeof(G2d.Link));
    ExReleaseFastMutex(&G2d.Lock);
    if (hadLink)
        (void)IoSetDeviceInterfaceState(&link, FALSE);
    if (link.Buffer)
        RtlFreeUnicodeString(&link);
    if (reg)
        MmUnmapIoSpace((PVOID)reg, G2D_CLK_LEN);
}

VOID G2dClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    G2dClockInitialize();
    if (pdo)
        G2d.Pdo = pdo;
    if (!PepG2dDvfsEnabled() || !G2d.Pdo)
        return;
    ExAcquireFastMutex(&G2d.Lock);
    BOOLEAN attached = G2d.Reg != NULL;
    ExReleaseFastMutex(&G2d.Lock);
    if (attached)
        return;
    MEDIA_OPPS opp;
    if (!MediaOppRead(G2d.Pdo, "g2d", FALSE, &opp) || opp.Count > SUNXI_G2D_CLOCK_LEVELS)
        return;
    volatile ULONG *reg = MapWord(raw, translated);
    if (!reg)
        return;
    const ULONG maxMHz = PepG2dMaxMHz();
    if (MediaOppHz(&opp, READ_REGISTER_ULONG(reg)) != opp.Hz[opp.Boot] ||
        !NT_SUCCESS(IoRegisterDeviceInterface(G2d.Pdo, &GUID_SUNXI_G2D_CLOCK_INTERFACE, NULL, &G2d.Link))) {
        MmUnmapIoSpace((PVOID)reg, G2D_CLK_LEN);
        return;
    }
    ULONG levels = opp.Count;
    while (maxMHz && levels > 1u &&
        opp.Hz[levels - 1u] > (ULONGLONG)maxMHz * 1000000u)
        --levels;
    ExAcquireFastMutex(&G2d.Lock);
    G2d.Reg = reg;
    G2d.Opp = opp;
    G2d.Level = opp.Boot;
    G2d.Levels = levels;
    G2d.LinkValid = TRUE;
    ExReleaseFastMutex(&G2d.Lock);
    if (!NT_SUCCESS(IoSetDeviceInterfaceState(&G2d.Link, TRUE))) {
        ExAcquireFastMutex(&G2d.Lock);
        G2d.LinkValid = FALSE;
        ExReleaseFastMutex(&G2d.Lock);
        G2dClockDetach();
    }
}

static VOID InterfaceReference(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    InterlockedIncrement(&G2d.References);
}

static VOID InterfaceDereference(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    InterlockedDecrement(&G2d.References);
}

static NTSTATUS SetLevel(PVOID context, ULONG level, ULONG *outHz)
{
    UNREFERENCED_PARAMETER(context);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!G2d.LockInit)
        return STATUS_DEVICE_NOT_READY;
    ULONG hz = 0;
    NTSTATUS status = STATUS_SUCCESS;
    ExAcquireFastMutex(&G2d.Lock);
    if (!G2d.Reg || !G2d.Levels) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        if (level >= G2d.Levels)
            level = G2d.Levels - 1u;
        if (level != G2d.Level) {
            ULONG old = READ_REGISTER_ULONG(G2d.Reg);
            if (MediaOppHz(&G2d.Opp, old) != G2d.Opp.Hz[G2d.Level]) {
                status = STATUS_DEVICE_NOT_READY;
            } else {
                WRITE_REGISTER_ULONG(G2d.Reg, (old & ~MEDIA_CLK_FIELDS) | G2d.Opp.Config[level]);
                if (MediaOppHz(&G2d.Opp, READ_REGISTER_ULONG(G2d.Reg)) != G2d.Opp.Hz[level]) {
                    status = STATUS_IO_DEVICE_ERROR;
                } else {
                    G2d.Level = level;
                }
            }
        }
        if (NT_SUCCESS(status))
            hz = G2d.Opp.Hz[level];
    }
    ExReleaseFastMutex(&G2d.Lock);
    if (NT_SUCCESS(status) && outHz)
        *outHz = hz;
    return status;
}

NTSTATUS G2dClockQueryInterface(PIO_STACK_LOCATION stack)
{
    const GUID *type = stack->Parameters.QueryInterface.InterfaceType;
    SUNXI_G2D_CLOCK_INTERFACE *out = (SUNXI_G2D_CLOCK_INTERFACE *)stack->Parameters.QueryInterface.Interface;
    if (!type || !IsEqualGUID(type, &GUID_SUNXI_G2D_CLOCK_INTERFACE))
        return STATUS_NOT_SUPPORTED;
    if (!out || stack->Parameters.QueryInterface.Version != SUNXI_G2D_CLOCK_INTERFACE_VERSION ||
        stack->Parameters.QueryInterface.Size < sizeof(*out))
        return STATUS_INVALID_PARAMETER;
    if (!G2d.LockInit)
        return STATUS_DEVICE_NOT_READY;
    ULONG levels;
    ULONG levelHz[SUNXI_G2D_CLOCK_LEVELS] = {0};
    ExAcquireFastMutex(&G2d.Lock);
    if (!G2d.Reg || !G2d.Levels || !G2d.LinkValid) {
        ExReleaseFastMutex(&G2d.Lock);
        return STATUS_DEVICE_NOT_READY;
    }
    levels = G2d.Levels;
    for (ULONG i = 0; i < levels && i < SUNXI_G2D_CLOCK_LEVELS; ++i)
        levelHz[i] = G2d.Opp.Hz[i];
    ExReleaseFastMutex(&G2d.Lock);
    RtlZeroMemory(out, sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_G2D_CLOCK_INTERFACE_VERSION;
    out->Header.Context = &G2d;
    out->Header.InterfaceReference = InterfaceReference;
    out->Header.InterfaceDereference = InterfaceDereference;
    out->Levels = levels;
    for (ULONG i = 0; i < SUNXI_G2D_CLOCK_LEVELS; ++i)
        out->LevelHz[i] = levelHz[i];
    out->SetLevel = SetLevel;
    InterfaceReference(&G2d);
    return STATUS_SUCCESS;
}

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
} G2d;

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

VOID G2dClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    if (!G2d.LockInit) {
        ExInitializeFastMutex(&G2d.Lock);
        G2d.LockInit = TRUE;
    }
    if (pdo)
        G2d.Pdo = pdo;
    if (!PepG2dDvfsEnabled())
        return;
    MEDIA_OPPS opp;
    if (!MediaOppRead(G2d.Pdo,"g2d",FALSE,&opp) || opp.Count > SUNXI_G2D_CLOCK_LEVELS) return;
    if (!G2d.Reg)
        G2d.Reg = MapWord(raw, translated);
    if (!G2d.Reg)
        return;
    const ULONG maxMHz = PepG2dMaxMHz();
    if (MediaOppHz(&opp, READ_REGISTER_ULONG(G2d.Reg)) != opp.Hz[opp.Boot]) return;
    G2d.Opp = opp;
    G2d.Level = opp.Boot;
    G2d.Levels = opp.Count;
    while (maxMHz && G2d.Levels > 1u &&
        opp.Hz[G2d.Levels-1u] > (ULONGLONG)maxMHz * 1000000u) --G2d.Levels;
    if (!G2d.LinkValid && G2d.Pdo) {
        NTSTATUS status = IoRegisterDeviceInterface(G2d.Pdo, &GUID_SUNXI_G2D_CLOCK_INTERFACE, NULL, &G2d.Link);
        if (NT_SUCCESS(status)) {
            G2d.LinkValid = TRUE;
            (void)IoSetDeviceInterfaceState(&G2d.Link, TRUE);
        }
    }
}

static VOID InterfaceReference(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
}

static VOID InterfaceDereference(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
}

static NTSTATUS SetLevel(PVOID context, ULONG level, ULONG *outHz)
{
    UNREFERENCED_PARAMETER(context);
    if (!G2d.Reg || !G2d.Levels)
        return STATUS_DEVICE_NOT_READY;
    if (level >= G2d.Levels)
        level = G2d.Levels - 1u;
    ExAcquireFastMutex(&G2d.Lock);
    if (level != G2d.Level) {
        ULONG old = READ_REGISTER_ULONG(G2d.Reg);
        if (MediaOppHz(&G2d.Opp,old) != G2d.Opp.Hz[G2d.Level]) {
            ExReleaseFastMutex(&G2d.Lock);
            return STATUS_DEVICE_NOT_READY;
        }
        WRITE_REGISTER_ULONG(G2d.Reg, (old & ~MEDIA_CLK_FIELDS) | G2d.Opp.Config[level]);
        if (MediaOppHz(&G2d.Opp,READ_REGISTER_ULONG(G2d.Reg)) != G2d.Opp.Hz[level]) {
            ExReleaseFastMutex(&G2d.Lock);
            return STATUS_IO_DEVICE_ERROR;
        }
        G2d.Level = level;
    }
    ExReleaseFastMutex(&G2d.Lock);
    if (outHz)
        *outHz = G2d.Opp.Hz[level];
    return STATUS_SUCCESS;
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
    if (!G2d.Reg || !G2d.Levels)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(out, sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_G2D_CLOCK_INTERFACE_VERSION;
    out->Header.Context = &G2d;
    out->Header.InterfaceReference = InterfaceReference;
    out->Header.InterfaceDereference = InterfaceDereference;
    out->Levels = G2d.Levels;
    for (ULONG i = 0; i < SUNXI_G2D_CLOCK_LEVELS; ++i)
        out->LevelHz[i] = G2d.Opp.Hz[i];
    out->SetLevel = SetLevel;
    return STATUS_SUCCESS;
}

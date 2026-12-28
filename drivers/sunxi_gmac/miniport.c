/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <ndis.h>
#include <string.h>
#ifndef SUNXI_WDM
#define SUNXI_WDM 1
#endif
#include "../../lib/sunxi_common/sunxi_common.h"

#include "gmac_adapter.h"
#include "gmac_media.h"

static NDIS_HANDLE DriverRegistration;

static NTSTATUS ReadInteger(SUNXI_DSD dsd, PCSTR name, ULONGLONG *value)
{
    SUNXI_ARG argument;
    NTSTATUS status = SunxiProperty(dsd, name, &argument);
    return NT_SUCCESS(status) ? SunxiInteger(argument, value) : status;
}

static NTSTATUS ReadString(SUNXI_DSD dsd, PCSTR name, PCSTR *value)
{
    SUNXI_ARG argument;
    NTSTATUS status = SunxiProperty(dsd, name, &argument);
    return NT_SUCCESS(status) ? SunxiString(argument, value) : status;
}

static BOOLEAN CandidateCompatible(SUNXI_DSD dsd)
{
    const PCSTR names[] = { GMAC_A5E_COMPATIBLE, GMAC_EMAC_COMPATIBLE };
    SUNXI_ARG package, element;
    if (!NT_SUCCESS(SunxiProperty(dsd, "compatible", &package))) return FALSE;
    for (ULONG i = 0; i < RTL_NUMBER_OF(names); ++i) {
        PCSTR name;
        if (!NT_SUCCESS(SunxiElement(package, i, &element)) ||
            !NT_SUCCESS(SunxiString(element, &name)) || strcmp(name, names[i]) != 0)
            return FALSE;
    }
    return SunxiElement(package, RTL_NUMBER_OF(names), &element) == STATUS_NO_MORE_ENTRIES;
}

static BOOLEAN HasCompatible(SUNXI_DSD dsd, PCSTR want)
{
    SUNXI_ARG package, element;
    if (!NT_SUCCESS(SunxiProperty(dsd, "compatible", &package))) return FALSE;
    for (ULONG i = 0; i < 8; ++i) {
        PCSTR name;
        NTSTATUS st = SunxiElement(package, i, &element);
        if (st == STATUS_NO_MORE_ENTRIES) break;
        if (NT_SUCCESS(st) && NT_SUCCESS(SunxiString(element, &name)) && strcmp(name, want) == 0)
            return TRUE;
    }
    return FALSE;
}

// The address as the package of six numbers that ACPI allows in _DSD, or as the buffer of older firmware.
static BOOLEAN ReadMac(SUNXI_DSD dsd, UCHAR mac[6])
{
    SUNXI_ARG address, element;
    ULONGLONG byte;
    if (!NT_SUCCESS(SunxiProperty(dsd, "mac-address", &address))) return FALSE;
    if (address->Type == ACPI_METHOD_ARGUMENT_BUFFER) {
        if (address->DataLength != 6) return FALSE;
        RtlCopyMemory(mac, address->Data, 6);
        return TRUE;
    }
    for (ULONG i = 0; i < 6; ++i) {
        if (!NT_SUCCESS(SunxiElement(address, i, &element)) || !NT_SUCCESS(SunxiInteger(element, &byte)) || byte > 0xff)
            return FALSE;
        mac[i] = (UCHAR)byte;
    }
    return SunxiElement(address, 6, &element) == STATUS_NO_MORE_ENTRIES;
}

static BOOLEAN CandidateProperties(SUNXI_DSD dsd, GMAC_PLATFORM *platform)
{
    ULONGLONG handoff, phy, parent, csrRange;
    PCSTR mode, board;
    if (!NT_SUCCESS(SunxiCheckInterface(dsd))) return FALSE;
    if (!NT_SUCCESS(ReadInteger(dsd, "sunxi,gmac-handoff", &handoff)) || handoff != 1 ||
        !ReadMac(dsd, platform->Mac))
        return FALSE;

    if (HasCompatible(dsd, GMAC_EQOS_COMPATIBLE)) {
        if (!NT_SUCCESS(ReadInteger(dsd, "phy-address", &phy)) || phy >= 32)
            return FALSE;
        if (!NT_SUCCESS(ReadInteger(dsd, "sunxi,gmac-csr-clock-range", &csrRange)) || csrRange > 15)
            csrRange = 4;
        platform->IsEqos = TRUE;
        platform->PhyAddr = (ULONG)phy;
        platform->CsrClockRange = (ULONG)csrRange;
        return TRUE;
    }

    if (!CandidateCompatible(dsd) ||
        !NT_SUCCESS(ReadString(dsd, "sunxi,gmac-board", &board)) ||
        strcmp(board, "radxa,cubie-a5e") != 0 ||
        !NT_SUCCESS(ReadInteger(dsd, "phy-address", &phy)) || phy != GMAC_A5E_PHY ||
        !NT_SUCCESS(ReadString(dsd, "phy-mode", &mode)) || strcmp(mode, "rgmii-id") != 0 ||
        !NT_SUCCESS(ReadInteger(dsd, "sunxi,gmac-mdio-parent-hz", &parent)) || parent > MAXULONG)
        return FALSE;
    platform->IsEqos = FALSE;
    platform->PhyAddr = (ULONG)phy;
    platform->MdioParentHz = (ULONG)parent;
    return TRUE;
}

static BOOLEAN CandidateResources(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated,
    GMAC_PLATFORM *platform)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR r, t;
    ULONG count;
    BOOLEAN gotMem = FALSE, gotIrq = FALSE;
    if (!raw || !translated || raw->Count != 1 || translated->Count != 1)
        return FALSE;
    count = raw->List[0].PartialResourceList.Count;
    if (count < 2 || translated->List[0].PartialResourceList.Count != count)
        return FALSE;
    r = raw->List[0].PartialResourceList.PartialDescriptors;
    t = translated->List[0].PartialResourceList.PartialDescriptors;
    for (ULONG i = 0; i < count; ++i) {
        if (!gotMem && r[i].Type == CmResourceTypeMemory && t[i].Type == CmResourceTypeMemory) {
            if (r[i].u.Memory.Length != t[i].u.Memory.Length ||
                (r[i].Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) ||
                (t[i].Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)))
                return FALSE;
            platform->RawMmio = (ULONGLONG)r[i].u.Memory.Start.QuadPart;
            platform->TranslatedMmio = (ULONGLONG)t[i].u.Memory.Start.QuadPart;
            platform->MmioLength = r[i].u.Memory.Length;
            gotMem = TRUE;
        } else if (!gotIrq && r[i].Type == CmResourceTypeInterrupt && t[i].Type == CmResourceTypeInterrupt) {
            if ((r[i].Flags & (CM_RESOURCE_INTERRUPT_MESSAGE | CM_RESOURCE_INTERRUPT_LATCHED)) ||
                (t[i].Flags & (CM_RESOURCE_INTERRUPT_MESSAGE | CM_RESOURCE_INTERRUPT_LATCHED)))
                return FALSE;
            platform->RawGsiv = r[i].u.Interrupt.Vector;
            gotIrq = TRUE;
        }
    }
    return gotMem && gotIrq;
}

MINIPORT_INITIALIZE GmacInitialize;
NDIS_STATUS GmacInitialize(NDIS_HANDLE adapter, NDIS_HANDLE driver,
    PNDIS_MINIPORT_INIT_PARAMETERS parameters)
{
    GMAC_PLATFORM platform = {0};
    GMAC_BACKEND backend;
    PDEVICE_OBJECT pdo = NULL;
    PCM_RESOURCE_LIST raw = NULL, translated = NULL;
    SUNXI_DSD dsd = NULL;
    NTSTATUS status;
    BOOLEAN candidate;

    UNREFERENCED_PARAMETER(driver);
    UNREFERENCED_PARAMETER(parameters);
    NdisMGetDeviceProperty(adapter, &pdo, NULL, NULL, &raw, &translated);
    if (!pdo || !CandidateResources(raw, translated, &platform))
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    status = SunxiEvaluateDsd(pdo, &dsd);
    if (!NT_SUCCESS(status)) return (NDIS_STATUS)status;
    candidate = CandidateProperties(dsd, &platform) && GmacValidPlatform(&platform);
    ExFreePool(dsd);
    if (!candidate) return NDIS_STATUS_ADAPTER_NOT_FOUND;

    status = GmacAcquireVerifiedBackend(pdo, &platform, &backend);
    if (status != NDIS_STATUS_SUCCESS) {
        TraceLoggingWrite(SunxiTrace, "GmacCandidateOffline",
            TraceLoggingString(platform.IsEqos ? GMAC_EQOS_COMPATIBLE : GMAC_A5E_COMPATIBLE, "Compatible"),
            TraceLoggingUInt32(platform.RawGsiv, "Gsiv"));
        return (NDIS_STATUS)status;
    }
    return GmacAttach(adapter, pdo, &platform, &backend);
}

MINIPORT_UNLOAD GmacUnload;
VOID GmacUnload(PDRIVER_OBJECT object)
{
    UNREFERENCED_PARAMETER(object);
    NdisMDeregisterMiniportDriver(DriverRegistration);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING path)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS handlers = {0};
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    handlers.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    handlers.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    handlers.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    handlers.MajorNdisVersion = 6;
    handlers.MinorNdisVersion = 30;
    handlers.MajorDriverVersion = GMAC_DRIVER_MAJOR;
    handlers.MinorDriverVersion = GMAC_DRIVER_MINOR;
    handlers.InitializeHandlerEx = GmacInitialize;
    handlers.HaltHandlerEx = GmacHalt;
    handlers.UnloadHandler = GmacUnload;
    handlers.PauseHandler = GmacPause;
    handlers.RestartHandler = GmacRestart;
    handlers.OidRequestHandler = GmacOid;
    handlers.CancelOidRequestHandler = GmacCancelOid;
    handlers.SendNetBufferListsHandler = GmacSend;
    handlers.CancelSendHandler = GmacCancelSend;
    handlers.ReturnNetBufferListsHandler = GmacReturn;
    handlers.DevicePnPEventNotifyHandler = GmacPnpEvent;
    handlers.ShutdownHandlerEx = GmacShutdown;
    handlers.ResetHandlerEx = GmacReset;

    status = (NTSTATUS)NdisMRegisterMiniportDriver(object, path, NULL, &handlers, &DriverRegistration);
    if (status != STATUS_SUCCESS) SunxiLogUnregister();
    return status;
}

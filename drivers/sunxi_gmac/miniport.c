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

static BOOLEAN CandidateProperties(SUNXI_DSD dsd, GMAC_PLATFORM *platform)
{
    SUNXI_ARG address;
    ULONGLONG handoff, phy, parent;
    PCSTR mode, board;
    if (!NT_SUCCESS(SunxiCheckInterface(dsd)) || !CandidateCompatible(dsd) ||
        !NT_SUCCESS(ReadInteger(dsd, "sunxi,gmac-handoff", &handoff)) || handoff != 1 ||
        !NT_SUCCESS(ReadString(dsd, "sunxi,gmac-board", &board)) ||
        strcmp(board, "radxa,cubie-a5e") != 0 ||
        !NT_SUCCESS(ReadInteger(dsd, "phy-address", &phy)) || phy != GMAC_A5E_PHY ||
        !NT_SUCCESS(ReadString(dsd, "phy-mode", &mode)) || strcmp(mode, "rgmii-id") != 0 ||
        !NT_SUCCESS(ReadInteger(dsd, "sunxi,gmac-mdio-parent-hz", &parent)) || parent > MAXULONG ||
        !NT_SUCCESS(SunxiProperty(dsd, "mac-address", &address)) ||
        address->Type != ACPI_METHOD_ARGUMENT_BUFFER ||
        address->DataLength != sizeof(platform->Mac))
        return FALSE;
    platform->MdioParentHz = (ULONG)parent;
    RtlCopyMemory(platform->Mac, address->Data, sizeof(platform->Mac));
    return TRUE;
}

static BOOLEAN CandidateResources(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated,
    GMAC_PLATFORM *platform)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR r, t;
    if (!raw || !translated || raw->Count != 1 || translated->Count != 1 ||
        raw->List[0].PartialResourceList.Count != 2 ||
        translated->List[0].PartialResourceList.Count != 2)
        return FALSE;
    r = raw->List[0].PartialResourceList.PartialDescriptors;
    t = translated->List[0].PartialResourceList.PartialDescriptors;
    if (r[0].Type != CmResourceTypeMemory || t[0].Type != CmResourceTypeMemory ||
        r[0].u.Memory.Length != t[0].u.Memory.Length ||
        (r[0].Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) ||
        (t[0].Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) ||
        r[1].Type != CmResourceTypeInterrupt || t[1].Type != CmResourceTypeInterrupt ||
        (r[1].Flags & (CM_RESOURCE_INTERRUPT_MESSAGE | CM_RESOURCE_INTERRUPT_LATCHED)) ||
        (t[1].Flags & (CM_RESOURCE_INTERRUPT_MESSAGE | CM_RESOURCE_INTERRUPT_LATCHED)) ||
        r[0].ShareDisposition != CmResourceShareDeviceExclusive ||
        t[0].ShareDisposition != CmResourceShareDeviceExclusive)
        return FALSE;
    platform->RawMmio = (ULONGLONG)r[0].u.Memory.Start.QuadPart;
    platform->TranslatedMmio = (ULONGLONG)t[0].u.Memory.Start.QuadPart;
    platform->MmioLength = r[0].u.Memory.Length;
    platform->RawGsiv = r[1].u.Interrupt.Vector;
    return TRUE;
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
            TraceLoggingString(GMAC_A5E_COMPATIBLE, "Compatible"),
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

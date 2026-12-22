/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "pcie_hw.h"
#include "sunxi_dw_pcie_ioctl.h"

typedef struct _PCIE_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    PULONG SetSpi;
    PHYSICAL_ADDRESS Doorbell;
    ULONG SpiBase;
    ULONG SavedMask[DWC_MSI_BANKS];
    ULONG BankMask[DWC_MSI_BANKS];
    BOOLEAN MsiEnabled;
    PUCHAR DbiRegs;
    SIZE_T DbiBytes;
    PUCHAR CfgRegs;
    SIZE_T CfgBytes;
    PHYSICAL_ADDRESS CfgPhys;
    KMUTEX CfgLock;
    volatile LONG MsiCount;
    volatile LONG MsiPendingMask;
    volatile LONG MsiVectorCounts[32];
    BOOLEAN Active;
} PCIE_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PCIE_DEVICE, PcieDev)

static uint32_t PcieRead32(void *ctx, uint32_t off)
{
    PCIE_DEVICE *d = (PCIE_DEVICE *)ctx;
    if (!d || !d->DbiRegs || off + 4u > d->DbiBytes) return 0xFFFFFFFFu;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->DbiRegs + off));
}

static void PcieWrite32(void *ctx, uint32_t off, uint32_t val)
{
    PCIE_DEVICE *d = (PCIE_DEVICE *)ctx;
    if (!d || !d->DbiRegs || off + 4u > d->DbiBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->DbiRegs + off), val);
}

static SUNXI_PCIE_HW_IO MakePcieIo(PCIE_DEVICE *d)
{
    SUNXI_PCIE_HW_IO io = { d, PcieRead32, PcieWrite32 };
    return io;
}

static EVT_WDF_INTERRUPT_ISR PcieIsr;
static EVT_WDF_INTERRUPT_ENABLE PcieEnable;
static EVT_WDF_INTERRUPT_DISABLE PcieDisable;

static BOOLEAN PcieIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    PCIE_DEVICE *d = PcieDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->MsiEnabled) return FALSE;
    SUNXI_PCIE_HW_IO io = MakePcieIo(d);
    BOOLEAN handled = FALSE;
    for (ULONG b = 0; b < DWC_MSI_BANKS; ++b) {
        if (!d->BankMask[b]) continue;
        ULONG bits = SunxiPcieHwAckBank(&io, b, d->BankMask[b]);
        if (!bits) continue;
        handled = TRUE;
        /* Keep the original status IOCTL scoped to hardware bank zero. */
        if (!b) InterlockedOr(&d->MsiPendingMask, (LONG)bits);
        for (ULONG bit = 0; bits; ++bit, bits >>= 1) {
            if (!(bits & 1u)) continue;
            WRITE_REGISTER_ULONG(d->SetSpi, SunxiPcieHwMsiId(d->SpiBase, b, bit));
            if (!b) InterlockedIncrement(&d->MsiVectorCounts[bit]);
        }
    }
    if (handled) InterlockedIncrement(&d->MsiCount);
    return handled;
}

static NTSTATUS PcieEnable(_In_ WDFINTERRUPT Interrupt, _In_ WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Interrupt);
    PCIE_DEVICE *d = PcieDev(Device);
    if (PcieRead32(d, DWC_MSI_ADDR_LO) != 0 || PcieRead32(d, DWC_MSI_ADDR_HI) != 0)
        return STATUS_DEVICE_BUSY;
    for (ULONG b = 0; b < DWC_MSI_BANKS; ++b) {
        if (PcieRead32(d, DWC_MSI_INTR0_ENABLE + b * DWC_MSI_STRIDE))
            return STATUS_DEVICE_BUSY;
    }
    PcieWrite32(d, DWC_MSI_ADDR_HI, d->Doorbell.HighPart);
    PcieWrite32(d, DWC_MSI_ADDR_LO, d->Doorbell.LowPart);
    d->MsiEnabled = TRUE;
    for (ULONG b = 0; b < DWC_MSI_BANKS; ++b) {
        if (!d->BankMask[b]) continue;
        ULONG off = b * DWC_MSI_STRIDE;
        d->SavedMask[b] = PcieRead32(d, DWC_MSI_INTR0_MASK + off);
        PcieWrite32(d, DWC_MSI_INTR0_MASK + off, ~d->BankMask[b]);
        PcieWrite32(d, DWC_MSI_INTR0_ENABLE + off, d->BankMask[b]);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PcieDisable(_In_ WDFINTERRUPT Interrupt, _In_ WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Interrupt);
    PCIE_DEVICE *d = PcieDev(Device);
    if (d->MsiEnabled) {
        for (ULONG b = 0; b < DWC_MSI_BANKS; ++b) {
            if (!d->BankMask[b]) continue;
            ULONG off = b * DWC_MSI_STRIDE;
            PcieWrite32(d, DWC_MSI_INTR0_ENABLE + off, 0);
            PcieWrite32(d, DWC_MSI_INTR0_STATUS + off, d->BankMask[b]);
            PcieWrite32(d, DWC_MSI_INTR0_MASK + off, d->SavedMask[b]);
        }
        PcieWrite32(d, DWC_MSI_ADDR_LO, 0);
        PcieWrite32(d, DWC_MSI_ADDR_HI, 0);
        d->MsiEnabled = FALSE;
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PcieIoControl;

static VOID PcieIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    PCIE_DEVICE *d = PcieDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Active) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    SUNXI_PCIE_HW_IO io = MakePcieIo(d);

    /* ECAM and link initialization belong to firmware and pci.sys. */
    if (d->SetSpi && IoControlCode != IOCTL_SUNXI_PCIE_QUERY_LINK &&
        IoControlCode != IOCTL_SUNXI_PCIE_GET_MSI_STATUS) {
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
    switch (IoControlCode) {
    case IOCTL_SUNXI_PCIE_QUERY_LINK: {
        SUNXI_PCIE_LINK_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            SUNXI_PCIE_LINK_INFO li;
            SunxiPcieHwQueryLink(&io, &li);
            out->VendorDeviceId = li.VendorDeviceId;
            out->ClassRevision  = li.ClassRevision;
            out->LinkSpeed      = li.LinkSpeed;
            out->LinkWidth      = li.LinkWidth;
            out->LinkUp         = li.LinkUp ? 1u : 0u;
            out->MsiCount       = (ULONG)InterlockedCompareExchange(&d->MsiCount, 0, 0);
            out->PcieCapOffset  = SunxiPcieHwFindCap(&io, 0x10u);
            out->MsiCapOffset   = SunxiPcieHwFindCap(&io, 0x05u);
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_SUNXI_PCIE_START_LINK: {
        KeWaitForSingleObject(&d->CfgLock, Executive, KernelMode, FALSE, NULL);
        SunxiPcieHwInitRootComplex(&io);
        KeReleaseMutex(&d->CfgLock, FALSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_PCIE_CFG_READ32: {
        SUNXI_PCIE_CFG_REQ *req = NULL;
        SUNXI_PCIE_CFG_OUT *out = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        }
        if (!NT_SUCCESS(status)) break;
        if ((req->Offset & 3u) != 0u || req->Offset >= 0x1000u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        KeWaitForSingleObject(&d->CfgLock, Executive, KernelMode, FALSE, NULL);
        if (req->Bus == 0u) {
            out->Value = (req->Device == 0u && req->Function == 0u)
                ? PcieRead32(d, req->Offset)
                : 0xFFFFFFFFu;
        } else {
            SUNXI_PCIE_LINK_INFO li;
            SunxiPcieHwQueryLink(&io, &li);
            if (!li.LinkUp || !d->CfgRegs || d->CfgBytes < 0x1000u ||
                (req->Bus == 1u && req->Device != 0u)) {
                out->Value = 0xFFFFFFFFu;
            } else {
                uint32_t type = (req->Bus == 1u) ? DWC_IATU_TYPE_CFG0 : DWC_IATU_TYPE_CFG1;
                uint32_t tgt = SunxiPcieHwMakeCfgTarget(req->Bus, req->Device, req->Function);
                SunxiPcieHwProgramOutboundAtu(&io, 0u, type, (uint64_t)d->CfgPhys.QuadPart, (uint64_t)tgt, 0x1000u);
                KeMemoryBarrier();
                out->Value = READ_REGISTER_ULONG((volatile ULONG *)(d->CfgRegs + req->Offset));
            }
        }
        KeReleaseMutex(&d->CfgLock, FALSE);
        info = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_PCIE_CFG_WRITE32: {
        SUNXI_PCIE_CFG_WRITE_REQ *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        if ((req->Offset & 3u) != 0u || req->Offset >= 0x1000u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        KeWaitForSingleObject(&d->CfgLock, Executive, KernelMode, FALSE, NULL);
        if (req->Bus == 0u) {
            if (req->Device == 0u && req->Function == 0u) {
                PcieWrite32(d, req->Offset, req->Value);
                status = STATUS_SUCCESS;
            } else {
                status = STATUS_NO_SUCH_DEVICE;
            }
        } else {
            SUNXI_PCIE_LINK_INFO li;
            SunxiPcieHwQueryLink(&io, &li);
            if (!li.LinkUp || !d->CfgRegs || d->CfgBytes < 0x1000u ||
                (req->Bus == 1u && req->Device != 0u)) {
                status = STATUS_NO_SUCH_DEVICE;
            } else {
                uint32_t type = (req->Bus == 1u) ? DWC_IATU_TYPE_CFG0 : DWC_IATU_TYPE_CFG1;
                uint32_t tgt = SunxiPcieHwMakeCfgTarget(req->Bus, req->Device, req->Function);
                SunxiPcieHwProgramOutboundAtu(&io, 0u, type, (uint64_t)d->CfgPhys.QuadPart, (uint64_t)tgt, 0x1000u);
                KeMemoryBarrier();
                WRITE_REGISTER_ULONG((volatile ULONG *)(d->CfgRegs + req->Offset), req->Value);
                status = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&d->CfgLock, FALSE);
        break;
    }

    case IOCTL_SUNXI_PCIE_PROGRAM_IATU: {
        SUNXI_PCIE_IATU_REQ *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        if (req->Region == 0u || req->Region >= 16u || req->SizeBytes == 0u ||
            (req->Type != DWC_IATU_TYPE_MEM && req->Type != DWC_IATU_TYPE_IO)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        KeWaitForSingleObject(&d->CfgLock, Executive, KernelMode, FALSE, NULL);
        SunxiPcieHwProgramOutboundAtu(&io, req->Region, req->Type, req->CpuBase, req->PciTarget, req->SizeBytes);
        KeReleaseMutex(&d->CfgLock, FALSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_PCIE_GET_MSI_STATUS: {
        SUNXI_PCIE_MSI_STATUS_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            out->TotalMsiCount = (ULONG)InterlockedCompareExchange(&d->MsiCount, 0, 0);
            out->PendingMask = (ULONG)InterlockedExchange(&d->MsiPendingMask, 0);
            for (ULONG v = 0u; v < 32u; ++v) {
                out->VectorCounts[v] = (ULONG)InterlockedCompareExchange(&d->MsiVectorCounts[v], 0, 0);
            }
            info = sizeof(*out);
        }
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE PciePrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE PcieRelease;
static BOOLEAN PcieReadProperty(SUNXI_DSD dsd, PCSTR name, PULONGLONG value)
{
    SUNXI_ARG arg;
    return NT_SUCCESS(SunxiProperty(dsd, name, &arg)) && NT_SUCCESS(SunxiInteger(arg, value));
}

static NTSTATUS PciePrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    PCIE_DEVICE *d = PcieDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR dbi = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!dbi || dbi->u.Memory.Length < SUNXI_PCIE_APP_LINK_STAT + 4 ||
        !SunxiResource(Translated, CmResourceTypeInterrupt, 0, 0)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    SUNXI_DSD dsd;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(Device), &dsd);
    if (!NT_SUCCESS(status)) return status;
    ULONGLONG frame = 0, base = 0, count = 0;
    BOOLEAN ok = NT_SUCCESS(SunxiCheckInterface(dsd)) &&
        PcieReadProperty(dsd, "mbi-alias", &frame) &&
        PcieReadProperty(dsd, "sunxi,msi-spi-base", &base) &&
        PcieReadProperty(dsd, "sunxi,msi-spi-count", &count);
    ExFreePool(dsd);
    if (!ok || !frame || (frame & 0xfff) || frame > MAXULONG ||
        !SunxiPcieHwValidMsiRange(base, count))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->SpiBase = (ULONG)base;
    for (ULONG b = 0; b < DWC_MSI_BANKS; ++b)
        d->BankMask[b] = SunxiPcieHwMsiMask(d->SpiBase, (ULONG)count, b);
    d->Doorbell.QuadPart = (LONGLONG)frame + 0x40; /* GICD_SETSPI_NSR */

    d->DbiRegs = (PUCHAR)MmMapIoSpaceEx(dbi->u.Memory.Start, dbi->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->DbiRegs) return STATUS_INSUFFICIENT_RESOURCES;
    d->DbiBytes = dbi->u.Memory.Length;

    d->SetSpi = (PULONG)MmMapIoSpaceEx(d->Doorbell, sizeof(ULONG), PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->SetSpi) {
        MmUnmapIoSpace(d->DbiRegs, d->DbiBytes);
        d->DbiRegs = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    d->Active = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS PcieRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    PCIE_DEVICE *d = PcieDev(Device);
    d->Active = FALSE;
    if (d->SetSpi) { MmUnmapIoSpace(d->SetSpi, sizeof(ULONG)); d->SetSpi = NULL; }
    if (d->CfgRegs)    { MmUnmapIoSpace(d->CfgRegs, d->CfgBytes); d->CfgRegs = NULL; }
    if (d->DbiRegs)    { MmUnmapIoSpace(d->DbiRegs, d->DbiBytes); d->DbiRegs = NULL; }
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD PcieAdd;
static EVT_WDF_DRIVER_UNLOAD PcieUnload;

static NTSTATUS PcieAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PciePrepare;
    pnp.EvtDeviceReleaseHardware = PcieRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, PCIE_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    PCIE_DEVICE *d = PcieDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeMutex(&d->CfgLock, 0);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, PcieIsr, NULL);
    icfg.EvtInterruptEnable = PcieEnable;
    icfg.EvtInterruptDisable = PcieDisable;
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = PcieIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_PCIE, NULL);
}

static VOID PcieUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, PcieAdd);
    cfg.EvtDriverUnload = PcieUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

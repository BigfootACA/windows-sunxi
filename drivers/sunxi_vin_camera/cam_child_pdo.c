/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "cam_kernel_interface.h"

/*
 * Static child PDO (SUNXI\VIN_AVSTREAM) created by sunxi_vin_camera.sys so the
 * AVStream minidriver (sunxi_cam_avstream.sys) binds cleanly underneath ACPI\RADXA930
 * and queries GUID_SUNXI_CAMERA_KERNEL_INTERFACE directly from its parent PDO.
 */

NTSTATUS CamInternalStartStream(_In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Format);
NTSTATUS CamInternalStartStreamEx(_In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps, _In_ ULONG Format);
VOID CamInternalStopStream(_In_ PVOID Context);
NTSTATUS CamInternalAcquireFrame(
    _In_ PVOID Context, _In_ ULONG TimeoutMs,
    _Out_ PULONG SlotIndexOut, _Out_ PVOID *RawPtrOut, _Out_ PULONG RawStrideBytesOut,
    _Out_ PULONG BytesUsedOut, _Out_ PULONG SequenceOut, _Out_ PULONGLONG TimestampQpcOut,
    _Out_ PULONG DroppedCountOut);
VOID CamInternalReleaseFrame(_In_ PVOID Context, _In_ ULONG SlotIndex);
NTSTATUS CamInternalDequeueFrame(
    _In_ PVOID Context, _In_ ULONG TimeoutMs,
    _Out_writes_bytes_(BufferBytes) PVOID OutBuffer, _In_ ULONG BufferBytes,
    _Out_ PULONG SequenceOut, _Out_ PULONGLONG TimestampQpcOut, _Out_ PULONG BytesUsedOut);
NTSTATUS CamInternalSetExposureGain(_In_ PVOID Context, _In_ ULONG ExposureLines, _In_ ULONG Gain16);
NTSTATUS CamInternalRegisterFrameReady(
    _In_ PVOID Context, _In_ PFN_SUNXI_CAM_FRAME_READY Notify, _In_ PVOID NotifyContext);
BOOLEAN CamInternalSetWhiteBalance(_In_ PVOID Context, _In_ ULONG Red, _In_ ULONG Green, _In_ ULONG Blue);
VOID CamInternalQueryCaps(_In_ PVOID Context, _Out_ SUNXI_CAMERA_CAPS *CapsOut);
NTSTATUS CamInternalQueryModeInfo(
    _In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps,
    _Out_ SUNXI_CAMERA_MODE_INFO *ModeOut);

static VOID CamKernelIfaceRef(_In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
}

static VOID CamKernelIfaceDeref(_In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
}

NTSTATUS CamCreateAvstreamChild(_In_ WDFDEVICE Parent, _In_ PVOID CamContext)
{
    PWDFDEVICE_INIT pdoInit = WdfPdoInitAllocate(Parent);
    if (!pdoInit) return STATUS_INSUFFICIENT_RESOURCES;

    DECLARE_CONST_UNICODE_STRING(hwId, SUNXI_CAMERA_AVSTREAM_HWID);
    DECLARE_CONST_UNICODE_STRING(instId, L"0");
    DECLARE_CONST_UNICODE_STRING(desc, L"Allwinner MIPI-CSI Camera (AVStream)");
    DECLARE_CONST_UNICODE_STRING(loc, L"Allwinner VIN CSI-2");

    NTSTATUS status = WdfPdoInitAssignDeviceID(pdoInit, &hwId);
    if (NT_SUCCESS(status)) status = WdfPdoInitAddHardwareID(pdoInit, &hwId);
    if (NT_SUCCESS(status)) status = WdfPdoInitAssignInstanceID(pdoInit, &instId);
    if (NT_SUCCESS(status)) status = WdfPdoInitAddDeviceText(pdoInit, &desc, &loc, 0x0409);
    if (NT_SUCCESS(status)) WdfPdoInitSetDefaultLocale(pdoInit, 0x0409);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(pdoInit);
        return status;
    }

    WDFDEVICE child = NULL;
    status = WdfDeviceCreate(&pdoInit, WDF_NO_OBJECT_ATTRIBUTES, &child);
    if (!NT_SUCCESS(status)) {
        if (pdoInit) WdfDeviceInitFree(pdoInit);
        return status;
    }

    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable = WdfFalse;
    pnpCaps.UniqueID = WdfTrue;
    pnpCaps.SilentInstall = WdfTrue;
    WdfDeviceSetPnpCapabilities(child, &pnpCaps);

    SUNXI_CAMERA_KERNEL_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = SUNXI_CAMERA_KERNEL_INTERFACE_VERSION;
    iface.Header.Context = CamContext;
    iface.Header.InterfaceReference = CamKernelIfaceRef;
    iface.Header.InterfaceDereference = CamKernelIfaceDeref;
    iface.StartStream = CamInternalStartStream;
    iface.StopStream = CamInternalStopStream;
    iface.DequeueFrame = CamInternalDequeueFrame;
    iface.SetExposureGain = CamInternalSetExposureGain;
    iface.QueryCaps = CamInternalQueryCaps;
    iface.StartStreamEx = CamInternalStartStreamEx;
    iface.AcquireFrame = CamInternalAcquireFrame;
    iface.ReleaseFrame = CamInternalReleaseFrame;
    iface.QueryModeInfo = CamInternalQueryModeInfo;
    iface.SetWhiteBalance = CamInternalSetWhiteBalance;
    iface.RegisterFrameReady = CamInternalRegisterFrameReady;

    WDF_QUERY_INTERFACE_CONFIG qiCfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface, &GUID_SUNXI_CAMERA_KERNEL_INTERFACE, NULL);
    status = WdfDeviceAddQueryInterface(child, &qiCfg);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(child);
        return status;
    }

    status = WdfFdoAddStaticChild(Parent, child);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(child);
        return status;
    }
    return STATUS_SUCCESS;
}

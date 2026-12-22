/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include "dp_alt.hxx"

namespace {

NTSTATUS QueryDpAltInterface(PDEVICE_OBJECT target, SUNXI_DP_ALT_INTERFACE *out)
{
    KEVENT event;
    KeInitializeEvent(&event, NotificationEvent, FALSE);

    IO_STATUS_BLOCK iosb = {};
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, target, nullptr, 0u, nullptr, &event, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_DP_ALT_INTERFACE;
    sp->Parameters.QueryInterface.Size = sizeof(*out);
    sp->Parameters.QueryInterface.Version = SUNXI_DP_ALT_INTERFACE_VERSION;
    sp->Parameters.QueryInterface.Interface = reinterpret_cast<PINTERFACE>(out);
    sp->Parameters.QueryInterface.InterfaceSpecificData = nullptr;

    NTSTATUS s = IoCallDriver(target, irp);
    if (s == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, nullptr);
        s = iosb.Status;
    }
    return s;
}

} // namespace

NTSTATUS DpAltClientConnect(
    SUNXI_DP_ALT_CLIENT *client,
    const CHAR *acpiPath,
    PFN_SUNXI_DP_ALT_CALLBACK callback,
    PVOID callbackCtx)
{
    if (!client) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(client, sizeof(*client));

    /* Find registered device interfaces exposing GUID_SUNXI_DP_ALT_INTERFACE. */
    UNREFERENCED_PARAMETER(acpiPath);
    PZZWSTR list = nullptr;
    NTSTATUS s = IoGetDeviceInterfaces(&GUID_SUNXI_DP_ALT_INTERFACE, nullptr, 0u, &list);
    if (!NT_SUCCESS(s) || !list || list[0] == L'\0') {
        if (list) ExFreePool(list);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    UNICODE_STRING sym;
    RtlInitUnicodeString(&sym, list);
    PFILE_OBJECT fileObj = nullptr;
    PDEVICE_OBJECT devObj = nullptr;
    s = IoGetDeviceObjectPointer(&sym, FILE_READ_DATA, &fileObj, &devObj);
    ExFreePool(list);
    if (!NT_SUCCESS(s)) return s;

    SUNXI_DP_ALT_INTERFACE iface = {};
    s = QueryDpAltInterface(devObj, &iface);
    if (!NT_SUCCESS(s) || !iface.GetState) {
        ObDereferenceObject(fileObj);
        return NT_SUCCESS(s) ? STATUS_NOT_SUPPORTED : s;
    }

    client->FileObj = fileObj;
    client->TargetDev = devObj;
    client->Iface = iface;
    client->Callback = callback;
    client->CallbackCtx = callbackCtx;
    client->Bound = true;

    SUNXI_DP_ALT_STATE st = {};
    st.Size = sizeof(st);
    if (NT_SUCCESS(iface.GetState(iface.Header.Context, &st))) {
        client->LastState = st;
    }
    if (callback && iface.RegisterCallback) {
        (void)iface.RegisterCallback(iface.Header.Context, callback, callbackCtx);
    }
    return STATUS_SUCCESS;
}

VOID DpAltClientDisconnect(SUNXI_DP_ALT_CLIENT *client)
{
    if (!client || !client->Bound) return;
    if (client->Callback && client->Iface.UnregisterCallback) {
        client->Iface.UnregisterCallback(client->Iface.Header.Context, client->Callback, client->CallbackCtx);
    }
    if (client->Iface.Header.InterfaceDereference) {
        client->Iface.Header.InterfaceDereference(client->Iface.Header.Context);
    }
    if (client->FileObj) {
        ObDereferenceObject(client->FileObj);
    }
    RtlZeroMemory(client, sizeof(*client));
}

NTSTATUS DpAltClientGetState(SUNXI_DP_ALT_CLIENT *client, SUNXI_DP_ALT_STATE *state)
{
    if (!client || !client->Bound || !state || !client->Iface.GetState) {
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(state, sizeof(*state));
    state->Size = sizeof(*state);
    NTSTATUS s = client->Iface.GetState(client->Iface.Header.Context, state);
    if (NT_SUCCESS(s)) client->LastState = *state;
    return s;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*++

Module Name:

    Vbus.cpp

Abstract:

    Source VBUS through the board's GPIO-gated load switch (see Vbus.h).
    UcmTcpciCx asks for VBUS with the TCPCI SourceVbusDefaultVoltage and
    DisableSourceVbus commands. The switch is driven first (on) or before the
    command (off), and the command is still written so the TCPC's own state
    machine and POWER_STATUS follow. High-voltage source is not supported.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include <gpio.h>
#include "vbus.tmh"

NTSTATUS
VbusInitialize(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    PAGED_CODE();

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    DeviceContext->VbusConnectionId.QuadPart = 0;
    for (ULONG i = 0; i < count; i++)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (d->Type == CmResourceTypeConnection &&
            d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO)
        {
            DeviceContext->VbusConnectionId.LowPart = d->u.Connection.IdLowPart;
            DeviceContext->VbusConnectionId.HighPart = d->u.Connection.IdHighPart;
            TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE,
                "VBUS switch GPIO connection id: 0x%llx", DeviceContext->VbusConnectionId.QuadPart);
            break;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS
VbusOpen(
    _In_ PDEVICE_CONTEXT DeviceContext
)
{
    PAGED_CODE();

    NTSTATUS status;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);

    if (!VbusAvailable(DeviceContext) || DeviceContext->VbusTarget) return STATUS_SUCCESS;

    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
        DeviceContext->VbusConnectionId.LowPart,
        DeviceContext->VbusConnectionId.HighPart);
    if (!NT_SUCCESS(status)) return status;

    status = WdfIoTargetCreate(DeviceContext->Device, WDF_NO_OBJECT_ATTRIBUTES, &DeviceContext->VbusTarget);
    if (!NT_SUCCESS(status))
    {
        DeviceContext->VbusTarget = nullptr;
        return status;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &path, GENERIC_WRITE);
    status = WdfIoTargetOpen(DeviceContext->VbusTarget, &openParams);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "VBUS GPIO open failed: %!STATUS!", status);
        WdfObjectDelete(DeviceContext->VbusTarget);
        DeviceContext->VbusTarget = nullptr;
        return status;
    }

    // Start from a known state: never leave a stale source on the connector.
    status = VbusSet(DeviceContext, FALSE);
    if (!NT_SUCCESS(status))
    {
        WdfIoTargetClose(DeviceContext->VbusTarget);
        WdfObjectDelete(DeviceContext->VbusTarget);
        DeviceContext->VbusTarget = nullptr;
    }
    return status;
}

NTSTATUS
VbusSet(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ BOOLEAN On
)
{
    PAGED_CODE();

    NTSTATUS status;
    UCHAR value = On ? 1 : 0;
    WDF_MEMORY_DESCRIPTOR input;
    WDF_REQUEST_SEND_OPTIONS options;

    if (!DeviceContext->VbusTarget) return STATUS_NOT_SUPPORTED;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &value, sizeof(value));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    options.Timeout = WDF_REL_TIMEOUT_IN_MS(I2C_SYNCHRONOUS_TIMEOUT);
    status = WdfIoTargetSendIoctlSynchronously(DeviceContext->VbusTarget, NULL,
        IOCTL_GPIO_WRITE_PINS, &input, NULL, &options, NULL);
    if (NT_SUCCESS(status)) InterlockedExchange(&DeviceContext->VbusSourcing, On ? 1 : 0);
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "VBUS source %s: %!STATUS!", On ? "on" : "off", status);
    return status;
}

VOID
VbusClose(
    _In_ PDEVICE_CONTEXT DeviceContext
)
{
    PAGED_CODE();

    if (DeviceContext->VbusTarget)
    {
        (VOID)VbusSet(DeviceContext, FALSE);
        WdfIoTargetClose(DeviceContext->VbusTarget);
        WdfObjectDelete(DeviceContext->VbusTarget);
        DeviceContext->VbusTarget = nullptr;
    }
    InterlockedExchange(&DeviceContext->VbusSourcing, 0);
    DeviceContext->VbusConnectionId.QuadPart = 0;
}

typedef struct _VBUS_EXEC_CONTEXT {
    PDEVICE_CONTEXT DeviceContext;
    NTSTATUS LastStatus;
} VBUS_EXEC_CONTEXT;

EXTERN_C_START

static int VbusExecSetSwitch(void *ctx, int on)
{
    VBUS_EXEC_CONTEXT *ec = static_cast<VBUS_EXEC_CONTEXT *>(ctx);
    NTSTATUS s = VbusSet(ec->DeviceContext, on ? TRUE : FALSE);
    if (!NT_SUCCESS(s) && NT_SUCCESS(ec->LastStatus))
    {
        ec->LastStatus = s;
    }
    return NT_SUCCESS(s) ? 1 : 0;
}

static int VbusExecWriteCommand(void *ctx, TYPEC_U8 command)
{
    VBUS_EXEC_CONTEXT *ec = static_cast<VBUS_EXEC_CONTEXT *>(ctx);
    UINT8 cmd = command;
    NTSTATUS s = I2CWriteSynchronously(ec->DeviceContext,
        I2CRequestSourceClient, COMMAND, &cmd, sizeof(cmd));
    if (!NT_SUCCESS(s))
    {
        ec->LastStatus = s;
    }
    return NT_SUCCESS(s) ? 1 : 0;
}

EXTERN_C_END

void
EvtWorkItemSetVbusCommand(
    _In_ WDFWORKITEM WorkItem
)
/*++

Routine Description:

    IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_COMMAND for SourceVbusDefaultVoltage
    and DisableSourceVbus, at PASSIVE_LEVEL: drive the switch, then write
    the command synchronously so an I2C failure rolls back a newly enabled
    VBUS source before completing the request.

--*/
{
    PAGED_CODE();

    PWORKITEM_CONTEXT workItemContext = WorkitemGetContext(WorkItem);
    PDEVICE_CONTEXT deviceContext = DeviceGetContext(workItemContext->Device);
    WDFREQUEST request = workItemContext->Request;
    UINT8 cmd = deviceContext->VbusCommand;
    VBUS_EXEC_CONTEXT ec = { deviceContext, STATUS_SUCCESS };
    TCPCI_VBUS_OPS ops = { VbusExecSetSwitch, VbusExecWriteCommand };
    TCPCI_VBUS_EXEC_RESULT res;
    NTSTATUS status;

    res = TcpciExecuteVbusCommand(cmd, VbusAvailable(deviceContext) ? 1 : 0, &ops, &ec);
    if (res == TcpciVbusExecOk)
    {
        status = STATUS_SUCCESS;
    }
    else if (res == TcpciVbusExecNotSupported)
    {
        status = STATUS_NOT_SUPPORTED;
    }
    else
    {
        status = NT_SUCCESS(ec.LastStatus) ? STATUS_UNSUCCESSFUL : ec.LastStatus;
    }

    deviceContext->IncomingRequest = WDF_NO_HANDLE;
    WdfRequestComplete(request, status);
}

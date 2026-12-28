/* SPDX-License-Identifier: GPL-2.0-or-later */
/*++

Module Name:

    I2CAsync.cpp

Abstract:

    This file contains the definitions for asynchronous I2C transfer functions
    and completion callbacks.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "I2CAsync.tmh"

NTSTATUS
I2CWriteAsynchronously(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ UINT8 RegisterAddress,
    _In_reads_bytes_(Length) PVOID Data,
    _In_ ULONG Length
)
/*++

Routine Description:

    Sends data to the I2C controller to write to the specified register
    on the port controller hardware.

    Before calling, DeviceContext->IncomingRequest should be set to a valid value. The IncomingRequest
    will be completed automatically when writing is finished.

Arguments:

    DeviceContext - Context information about the device.

    RegisterAddress - The I2C register address to write data to.

    Data - Pointer to the data to write.

    Length - Length of the data to write.

Return Value:

    NTSTATUS

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    NTSTATUS status;
    WDF_REQUEST_REUSE_PARAMS reuseParams;

    if (DeviceContext->I2CIoTarget == WDF_NO_HANDLE ||
        DeviceContext->I2CAsyncRequest == WDF_NO_HANDLE ||
        DeviceContext->I2CMemory == WDF_NO_HANDLE)
    {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }

    if (!TcpciValidateI2cWriteLength(Length, sizeof(DeviceContext->I2CAsyncBuffer)))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Invalid async I2C write length: %lu (buffer: %Iu).",
            Length, sizeof(DeviceContext->I2CAsyncBuffer));
        status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }

    // Reuse the preallocated WDFREQUEST for I2C.
    WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParams, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
    status = WdfRequestReuse(DeviceContext->I2CAsyncRequest, &reuseParams);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfRequestReuse failed with status %!STATUS!", status);
        goto Exit;
    }

    WdfRequestSetCompletionRoutine(DeviceContext->I2CAsyncRequest, I2COnWriteCompletion, DeviceContext);

    // Combine register address and user data to write into a single buffer.
    DeviceContext->I2CAsyncBuffer[0] = RegisterAddress;

    RtlCopyMemory(&DeviceContext->I2CAsyncBuffer[REGISTER_ADDR_SIZE], Data, Length);

    status = WdfMemoryAssignBuffer(
        DeviceContext->I2CMemory,
        static_cast<PVOID>(DeviceContext->I2CAsyncBuffer),
        REGISTER_ADDR_SIZE + Length);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfMemoryAssignBuffer failed with status %!STATUS!", status);
        goto Exit;
    }

    status = WdfIoTargetFormatRequestForWrite(
        DeviceContext->I2CIoTarget,
        DeviceContext->I2CAsyncRequest,
        DeviceContext->I2CMemory,
        NULL,
        NULL);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfIoTargetFormatRequestForWrite failed with status %!STATUS!", status);
        goto Exit;
    }

    // Send the request to the I2C I/O Target.
    if (WdfRequestSend(DeviceContext->I2CAsyncRequest, DeviceContext->I2CIoTarget, NULL) == FALSE)
    {
        status = WdfRequestGetStatus(DeviceContext->I2CAsyncRequest);
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "[WDFREQUEST: 0x%p] WdfRequestSend for I2C write failed with status %!STATUS!",
            DeviceContext->I2CAsyncRequest, status);
        goto Exit;
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

NTSTATUS
I2CReadAsynchronously(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ UINT8 RegisterAddress,
    _In_ ULONG Length
)
/*++

Routine Description:

    Asynchronously reads data from the port controller's registers over the I2C controller.

    Before calling, DeviceContext->IncomingRequest should be set to a valid value. The IncomingRequest
    will be completed automatically when reading is finished, and any data read out from the
    controller will be stored in the output buffer of IncomingRequest.

    Note: This function is not used in the sample yet. It is left here for future reference.

Arguments:

    DeviceContext - Context information for the port controller device.

    RegisterAddress - The I2C register address from which to read data.

    Length - Length of the data to read.

Return Value:

    NTSTATUS

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    NTSTATUS status;
    WDF_REQUEST_REUSE_PARAMS reuseParams;

    // Static analysis cannot figure out the SPB_TRANSFER_LIST_ENTRY
    // size but using an index variable quiets the warning.
    ULONG index = 0;

    if (DeviceContext->I2CIoTarget == WDF_NO_HANDLE ||
        DeviceContext->I2CAsyncRequest == WDF_NO_HANDLE ||
        DeviceContext->I2CMemory == WDF_NO_HANDLE)
    {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }

    if (!TcpciValidateI2cReadLength(Length, sizeof(DeviceContext->I2CAsyncBuffer)))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Invalid async I2C read length: %lu (buffer: %Iu).",
            Length, sizeof(DeviceContext->I2CAsyncBuffer));
        status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }

    // Store the address.
    DeviceContext->I2CRegisterAddress = RegisterAddress;

    // Reuse the specified WDFREQUEST
    WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParams, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
    status = WdfRequestReuse(DeviceContext->I2CAsyncRequest, &reuseParams);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfRequestReuse failed with status %!STATUS!", status);
        goto Exit;
    }

    WdfRequestSetCompletionRoutine(DeviceContext->I2CAsyncRequest, I2COnReadCompletion, DeviceContext);

    // Prepare the I2C transfer in DeviceContext so it persists for the async IOCTL lifetime.
    SPB_TRANSFER_LIST_INIT(&(DeviceContext->I2CAsyncTransferList.List), I2C_TRANSFER_COUNT);

    // Static analysis can't figure out the relationship between the transfer array size
    // and the transfer count.
    _Analysis_assume_(ARRAYSIZE(DeviceContext->I2CAsyncTransferList.List.Transfers) == I2C_TRANSFER_COUNT);

    DeviceContext->I2CAsyncTransferList.List.Transfers[index] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionToDevice,
        0,
        &DeviceContext->I2CRegisterAddress,
        REGISTER_ADDR_SIZE);

    DeviceContext->I2CAsyncTransferList.List.Transfers[index + 1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionFromDevice,
        0,
        DeviceContext->I2CAsyncBuffer,
        Length);

    status = WdfMemoryAssignBuffer(
        DeviceContext->I2CMemory,
        static_cast<PVOID>(&DeviceContext->I2CAsyncTransferList),
        sizeof(DeviceContext->I2CAsyncTransferList));
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfMemoryAssignBuffer failed with status %!STATUS!", status);
        goto Exit;
    }

    status = WdfIoTargetFormatRequestForIoctl(
        DeviceContext->I2CIoTarget,
        DeviceContext->I2CAsyncRequest,
        IOCTL_SPB_EXECUTE_SEQUENCE,
        DeviceContext->I2CMemory,
        NULL,
        NULL,
        NULL);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfIoTargetFormatRequestForIoctl failed with status %!STATUS!", status);
        goto Exit;
    }

    // Send the request to the I2C I/O Target.
    if (WdfRequestSend(DeviceContext->I2CAsyncRequest, DeviceContext->I2CIoTarget, NULL) == FALSE)
    {
        status = WdfRequestGetStatus(DeviceContext->I2CAsyncRequest);
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "[WDFREQUEST: 0x%p] WdfRequestSend for I2C read failed with status %!STATUS!",
            DeviceContext->I2CAsyncRequest, status);
        goto Exit;
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

VOID
I2COnReadCompletion(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context
)
/*++

Routine Description:

    Completion routine for hardware access after reading. Completes the WDFREQUEST from UcmTcpciCx.

Arguments:

    Request - A handle to a framework request object that represents the completed I/O request.

    Target - A handle to an I/O target object that represents the I/O target that completed the request.

    Params - A pointer to a WDF_REQUEST_COMPLETION_PARAMS structure that contains
    information about the completed request.

    Context - Driver-supplied context information,
    which the driver specified in a previous call to WdfRequestSetCompletionRoutine. In this case,
    it is of type PDEVICE_CONTEXT.

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    UNREFERENCED_PARAMETER(Target);

    NTSTATUS status;
    PDEVICE_CONTEXT deviceContext;
    PVOID outputBuffer;
    size_t readLength = 0;

    WDFREQUEST incomingRequest;

    deviceContext = (PDEVICE_CONTEXT)Context;
    incomingRequest = deviceContext->IncomingRequest;
    deviceContext->IncomingRequest = WDF_NO_HANDLE;

    status = Params->IoStatus.Status;
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "[WDFREQUEST: 0x%p] I2CTcpciRequestOnReadCompletion - WDFREQUEST completed with failure status: %!STATUS!",
            Request, status);
        I2CHandleTransferFailure(deviceContext, status, TRUE);
        goto Exit;
    }

    if (!TcpciValidateAsyncReadCompletion(
        Params->IoStatus.Information,
        sizeof(deviceContext->I2CAsyncBuffer),
        &readLength))
    {
        status = STATUS_BUFFER_TOO_SMALL;
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "[WDFREQUEST: 0x%p] Invalid output buffer length: %Ix",
            Request, Params->IoStatus.Information);
        goto Exit;
    }

    I2CHandleTransferSuccess(deviceContext);

    if (incomingRequest == WDF_NO_HANDLE)
    {
        goto Exit;
    }

    // Retrieve the output buffer of the pending UcmTcpciCx request
    status = WdfRequestRetrieveOutputBuffer(incomingRequest, readLength, &outputBuffer, NULL);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfRequestRetrieveOutputBuffer failed. Status: %!STATUS!", status);
        goto Exit;
    }

    // Copy the read bytes into the output buffer of the WDFREQUEST from UcmTcpciCx.
    RtlCopyMemory(outputBuffer, deviceContext->I2CAsyncBuffer, readLength);

    WdfRequestSetInformation(incomingRequest, readLength);

Exit:

    if (incomingRequest != WDF_NO_HANDLE)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
            "[WDFREQUEST: 0x%p] WDFREQUEST from UcmTcpciCx completed with status: %!STATUS!",
            incomingRequest, status);
        WdfRequestComplete(incomingRequest, status);
    }

    TRACE_FUNC_EXIT(TRACE_I2C);
}

VOID
I2COnWriteCompletion(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT Context
)
/*++

Routine Description:

    Completion routine for hardware access after a write. Completes the WDFREQUEST from UcmTcpciCx.

Arguments:

    Request - A handle to a framework request object that represents the completed I/O request.

    Target - A handle to an I/O target object that represents the I/O target that completed the request.

    Params - A pointer to a WDF_REQUEST_COMPLETION_PARAMS structure that contains
    information about the completed request.

    Context - Driver-supplied context information,
    which the driver specified in a previous call to WdfRequestSetCompletionRoutine. In this case,
    it is of type PDEVICE_CONTEXT.

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    UNREFERENCED_PARAMETER(Target);

    NTSTATUS status;
    PDEVICE_CONTEXT deviceContext;
    WDFREQUEST incomingRequest;
    BOOLEAN applyOrientation;
    BOOLEAN orientationCc2;

    deviceContext = (PDEVICE_CONTEXT)Context;
    incomingRequest = deviceContext->IncomingRequest;
    deviceContext->IncomingRequest = WDF_NO_HANDLE;
    applyOrientation = deviceContext->PendingPlugOrientationValid;
    orientationCc2 = deviceContext->PendingPlugOrientationCc2;
    deviceContext->PendingPlugOrientationValid = FALSE;

    status = Params->IoStatus.Status;
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "[WDFREQUEST: 0x%p] I2COnWriteCompletion - WDFREQUEST completed with failure status: %!STATUS!",
            Request, status);
        I2CHandleTransferFailure(deviceContext, status, TRUE);
        goto Exit;
    }

    I2CHandleTransferSuccess(deviceContext);
    if (applyOrientation)
    {
        // Publish DP Alt orientation only after TCPC_CONTROL write succeeded,
        // and before WdfRequestComplete releases the next sequential IOCTL.
        DpAltSetPlugOrientation(deviceContext->Device, orientationCc2);
    }

Exit:
    if (incomingRequest != WDF_NO_HANDLE)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
            "[WDFREQUEST: 0x%p] WDFREQUEST from UcmTcpciCx completed with status: %!STATUS!",
            incomingRequest, status);
        // Complete the WDFREQUEST from UcmTcpciCx.
        WdfRequestComplete(incomingRequest, status);
    }

    TRACE_FUNC_EXIT(TRACE_I2C);
}

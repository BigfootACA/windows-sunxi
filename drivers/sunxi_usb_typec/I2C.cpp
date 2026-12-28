/* SPDX-License-Identifier: GPL-2.0-or-later */
/*++

Module Name:

    I2C.c

Abstract:

    This file contains the definitions for I2C functions and callbacks.

    TODO: If your port controller hardware is not compliant with the Type-C Port Controller
    Interface Specification in the respect that it does not use I2C,
    you will need to modify this file accordingly.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "I2C.tmh"

// Driver-global PLDR attempt budget keyed by SPB I2CConnectionId so the
// 3-attempt bound survives FDO teardown and rebuild across PLDR / restart.
static KSPIN_LOCK gResetBudgetLock;
static TCPCI_RESET_BUDGET_TABLE gResetBudgetTable;

#ifdef ALLOC_PRAGMA
#pragma alloc_text (INIT, I2CResetBudgetInitialize)
#pragma alloc_text (PAGE, I2CInitialize)
#pragma alloc_text (PAGE, I2COpen)
#pragma alloc_text (PAGE, I2CFlushWorkItems)
#pragma alloc_text (PAGE, I2CClose)
#pragma alloc_text (PAGE, I2CReadSynchronously)
#pragma alloc_text (PAGE, I2CWriteSynchronously)
#pragma alloc_text (PAGE, I2CWriteSynchronouslyNoRecovery)
#pragma alloc_text (PAGE, I2CPerformDeviceReset)
#pragma alloc_text (PAGE, EvtWorkItemDeviceReset)
#pragma alloc_text (PAGE, I2CReadSynchronouslyMultiple)
#endif

void
I2CResetBudgetInitialize(
    void
)
{
    KeInitializeSpinLock(&gResetBudgetLock);
    TcpciResetBudgetInit(&gResetBudgetTable);
}

void
I2CResetBudgetSyncLoad(
    _In_ PDEVICE_CONTEXT DeviceContext
)
{
    KIRQL oldIrql;
    TYPEC_U8 attempts;

    KeAcquireSpinLock(&gResetBudgetLock, &oldIrql);
    attempts = TcpciResetBudgetLoad(
        &gResetBudgetTable,
        DeviceContext->I2CConnectionId.LowPart,
        static_cast<TYPEC_U32>(DeviceContext->I2CConnectionId.HighPart));
    KeReleaseSpinLock(&gResetBudgetLock, oldIrql);

    if (DeviceContext->I2CRecoveryLock != WDF_NO_HANDLE)
    {
        WdfSpinLockAcquire(DeviceContext->I2CRecoveryLock);
        DeviceContext->I2CRecovery.ResetAttempts = attempts;
        WdfSpinLockRelease(DeviceContext->I2CRecoveryLock);
    }
    else
    {
        DeviceContext->I2CRecovery.ResetAttempts = attempts;
    }
}

static void
I2CResetBudgetSyncStore(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ TYPEC_U8 ResetAttempts
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&gResetBudgetLock, &oldIrql);
    TcpciResetBudgetStore(
        &gResetBudgetTable,
        DeviceContext->I2CConnectionId.LowPart,
        static_cast<TYPEC_U32>(DeviceContext->I2CConnectionId.HighPart),
        ResetAttempts);
    KeReleaseSpinLock(&gResetBudgetLock, oldIrql);
}

NTSTATUS
I2CInitialize(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
)
/*++

Routine Description:

    Initialize the I2C resource that provides a communications channel to the
    port controller hardware.

Arguments:

    DeviceContext - Context for a framework device.

    ResourcesRaw - A handle to a framework resource-list object that identifies the raw hardware
    resources that the Plug and Play manager has assigned to the device.

    ResourcesTranslated - A handle to a framework resource-list object that identifies the
    translated hardware resources that the Plug and Play manager has assigned to the device.

Return Value:

    NTSTATUS

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    UNREFERENCED_PARAMETER(ResourcesRaw);
    PAGED_CODE();

    NTSTATUS status = STATUS_SUCCESS;
    WDF_INTERRUPT_CONFIG interruptConfig;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor = nullptr;
    ULONG interruptIndex = 0;
    BOOLEAN connFound = FALSE;
    BOOLEAN interruptFound = FALSE;
    ULONG resourceCount;

    // Check for I2C and Interrupt resources from the resources that PnP manager has
    // allocated to our device.
    resourceCount = WdfCmResourceListGetCount(ResourcesTranslated);

    for (ULONG i = 0; ((connFound == FALSE) || (interruptFound == FALSE)) && (i < resourceCount); i++)
    {
        descriptor = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);

        switch (descriptor->Type)
        {
        case CmResourceTypeConnection:
            // Check for I2C resource
            if (descriptor->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
                descriptor->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C)
            {
                DeviceContext->I2CConnectionId.LowPart = descriptor->u.Connection.IdLowPart;
                DeviceContext->I2CConnectionId.HighPart = descriptor->u.Connection.IdHighPart;

                connFound = TRUE;

                TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
                    "I2C resource found with connection id: 0x%llx",
                    DeviceContext->I2CConnectionId.QuadPart);
            }
            break;

        case CmResourceTypeInterrupt:
            // We've found an interrupt resource.
            interruptFound = TRUE;
            interruptIndex = i;
            TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
                "Interrupt resource found at index: %lu", interruptIndex);
            break;

        default:
            // We don't care about other descriptors.
            break;
        }
    }

    // Fail if either connection or interrupt resource was not found.
    if (!connFound)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Failed finding required I2C resource. Status: %!STATUS!", status);

        goto Exit;
    }

    if (!interruptFound)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Failed finding required interrupt resource. Status: %!STATUS!", status);

        goto Exit;
    }

    // The alerts from the port controller hardware will be handled in a passive ISR.
    // The ISR performs hardware read and write operations which block until the hardware access is complete.
    // Waiting is unacceptable at DIRQL, so we perform our ISR at PASSIVE_LEVEL.
    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, OnInterruptPassiveIsr, NULL);

    interruptConfig.PassiveHandling = TRUE;
    interruptConfig.EvtInterruptEnable = OnInterruptEnable;
    interruptConfig.EvtInterruptDisable = OnInterruptDisable;
    interruptConfig.InterruptTranslated = WdfCmResourceListGetDescriptor(ResourcesTranslated, interruptIndex);
    interruptConfig.InterruptRaw = WdfCmResourceListGetDescriptor(ResourcesRaw, interruptIndex);

    status = WdfInterruptCreate(
        DeviceContext->Device,
        &interruptConfig,
        WDF_NO_OBJECT_ATTRIBUTES,
        &DeviceContext->AlertInterrupt);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfInterruptCreate failed. status: %!STATUS!", status);
        goto Exit;
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

NTSTATUS
I2COpen(
    _In_ PDEVICE_CONTEXT DeviceContext
)
/*++

Routine Description:

    This routine opens a handle to the I2C controller.

Arguments:

    DeviceContext - a pointer to the device context

Return Value:

    NTSTATUS

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    PAGED_CODE();

    NTSTATUS status;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    WDF_OBJECT_ATTRIBUTES requestAttributes;
    WDF_OBJECT_ATTRIBUTES workitemAttributes;
    WDF_WORKITEM_CONFIG workitemConfig;

    // Create the device path using the connection ID.
    DECLARE_UNICODE_STRING_SIZE(DevicePath, RESOURCE_HUB_PATH_SIZE);

    RESOURCE_HUB_CREATE_PATH_FROM_ID(
        &DevicePath,
        DeviceContext->I2CConnectionId.LowPart,
        DeviceContext->I2CConnectionId.HighPart);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
        "Opening handle to I2C target via %wZ", &DevicePath);

    status = WdfIoTargetCreate(DeviceContext->Device, WDF_NO_OBJECT_ATTRIBUTES, &DeviceContext->I2CIoTarget);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfIoTargetCreate failed - %!STATUS!", status);
        goto Exit;
    }

    // Open a handle to the I2C controller.
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams,
        &DevicePath,
        (GENERIC_READ | GENERIC_WRITE));

    openParams.ShareAccess = 0;
    openParams.CreateDisposition = FILE_OPEN;
    openParams.FileAttributes = FILE_ATTRIBUTE_NORMAL;

    status = WdfIoTargetOpen(DeviceContext->I2CIoTarget, &openParams);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Failed to open I2C I/O target - %!STATUS!", status);
        goto Exit;
    }

    // Create a WDFMEMORY object parented to I2CIoTarget.
    WDF_OBJECT_ATTRIBUTES memoryAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&memoryAttributes);
    memoryAttributes.ParentObject = DeviceContext->I2CIoTarget;

    status = WdfMemoryCreatePreallocated(
        &memoryAttributes,
        DeviceContext->I2CAsyncBuffer,
        sizeof(DeviceContext->I2CAsyncBuffer),
        &DeviceContext->I2CMemory);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfMemoryCreatePreallocated failed with status %!STATUS!", status);
        goto Exit;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&requestAttributes);
    requestAttributes.ParentObject = DeviceContext->I2CIoTarget;

    for (ULONG i = 0; i < I2CRequestSourceMax; i++)
    {
        status = WdfRequestCreate(&requestAttributes, DeviceContext->I2CIoTarget, &DeviceContext->OutgoingRequests[i]);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                "WdfRequestCreate failed with status %!STATUS!", status);
            goto Exit;
        }
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&workitemAttributes, WORKITEM_CONTEXT);
    workitemAttributes.ParentObject = DeviceContext->I2CIoTarget;

    WDF_WORKITEM_CONFIG_INIT(&workitemConfig, EvtWorkItemGetStatus);
    status = WdfWorkItemCreate(&workitemConfig, &workitemAttributes, &DeviceContext->I2CWorkItemGetStatus);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfWorkItemCreate failed with status %!STATUS!", status);
        goto Exit;
    }

    WDF_WORKITEM_CONFIG_INIT(&workitemConfig, EvtWorkItemGetControl);
    status = WdfWorkItemCreate(&workitemConfig, &workitemAttributes, &DeviceContext->I2CWorkItemGetControl);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfWorkItemCreate failed with status %!STATUS!", status);
        goto Exit;
    }

    WDF_WORKITEM_CONFIG_INIT(&workitemConfig, EvtWorkItemSetVbusCommand);
    status = WdfWorkItemCreate(&workitemConfig, &workitemAttributes, &DeviceContext->VbusWorkItem);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "WdfWorkItemCreate failed with status %!STATUS!", status);
        goto Exit;
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

void
I2CFlushWorkItems(
    _In_ PDEVICE_CONTEXT DeviceContext
)
{
    PAGED_CODE();

    if (DeviceContext->I2CWorkItemGetStatus != WDF_NO_HANDLE)
    {
        WdfWorkItemFlush(DeviceContext->I2CWorkItemGetStatus);
    }
    if (DeviceContext->I2CWorkItemGetControl != WDF_NO_HANDLE)
    {
        WdfWorkItemFlush(DeviceContext->I2CWorkItemGetControl);
    }
    if (DeviceContext->VbusWorkItem != WDF_NO_HANDLE)
    {
        WdfWorkItemFlush(DeviceContext->VbusWorkItem);
    }
}

void
I2CClose(
    _In_ PDEVICE_CONTEXT DeviceContext
)
/*++

Routine Description:

    This routine closes a handle to the I2C controller.

Arguments:

    DeviceContext - a pointer to the device context.

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    PAGED_CODE();

    I2CFlushWorkItems(DeviceContext);

    if (DeviceContext->I2CMemory != WDF_NO_HANDLE)
    {
        WdfObjectDelete(DeviceContext->I2CMemory);
        DeviceContext->I2CMemory = nullptr;
    }

    if (DeviceContext->I2CIoTarget != WDF_NO_HANDLE)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C, "Closing handle to I2C target");
        WdfIoTargetClose(DeviceContext->I2CIoTarget);
        WdfObjectDelete(DeviceContext->I2CIoTarget);
        DeviceContext->I2CIoTarget = nullptr;
    }

    for (ULONG i = 0; i < I2CRequestSourceMax; i++)
    {
        DeviceContext->OutgoingRequests[i] = WDF_NO_HANDLE;
    }
    DeviceContext->I2CWorkItemGetStatus = WDF_NO_HANDLE;
    DeviceContext->I2CWorkItemGetControl = WDF_NO_HANDLE;
    DeviceContext->VbusWorkItem = WDF_NO_HANDLE;
    DeviceContext->IncomingRequest = WDF_NO_HANDLE;

    TRACE_FUNC_EXIT(TRACE_I2C);
}

void
I2CHandleTransferSuccess(
    _In_ PDEVICE_CONTEXT DeviceContext
)
{
    if (DeviceContext->I2CRecoveryLock != WDF_NO_HANDLE)
    {
        WdfSpinLockAcquire(DeviceContext->I2CRecoveryLock);
        TcpciRecoveryRecordSuccess(&DeviceContext->I2CRecovery);
        WdfSpinLockRelease(DeviceContext->I2CRecoveryLock);
    }
}

void
I2CHandleTransferFailure(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ NTSTATUS Status,
    _In_ BOOLEAN InIsrOrDpc
)
{
    TCPCI_RECOVERY_ACTION action = TcpciRecoveryNone;
    TYPEC_U8 persistedAttempts = 0;
    int hasReset = (DeviceContext->ResetInterface.DeviceReset != NULL) ? 1 : 0;

    if (DeviceContext->I2CRecoveryLock != WDF_NO_HANDLE)
    {
        WdfSpinLockAcquire(DeviceContext->I2CRecoveryLock);
        action = TcpciRecoveryRecordFailure(
            &DeviceContext->I2CRecovery,
            static_cast<TYPEC_I32>(Status),
            hasReset,
            InIsrOrDpc ? 1 : 0);
        persistedAttempts = DeviceContext->I2CRecovery.ResetAttempts;
        WdfSpinLockRelease(DeviceContext->I2CRecoveryLock);
    }

    if (action == TcpciRecoveryPldr)
    {
        I2CResetBudgetSyncStore(DeviceContext, persistedAttempts);
        if (DeviceContext->ResetWorkItem != WDF_NO_HANDLE)
        {
            WdfWorkItemEnqueue(DeviceContext->ResetWorkItem);
        }
        else
        {
            WdfDeviceSetFailed(DeviceContext->Device, WdfDeviceFailedAttemptRestart);
        }
    }
    else if (action == TcpciRecoveryAttemptRestart)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "[WDFDEVICE: 0x%p] Unrecoverable I2C failure (%!STATUS!); requesting device restart.",
            DeviceContext->Device, Status);
        WdfDeviceSetFailed(DeviceContext->Device, WdfDeviceFailedAttemptRestart);
    }
}

void
EvtWorkItemDeviceReset(
    _In_ WDFWORKITEM WorkItem
)
{
    PAGED_CODE();
    WDFDEVICE device = static_cast<WDFDEVICE>(WdfWorkItemGetParentObject(WorkItem));
    I2CPerformDeviceReset(DeviceGetContext(device));
}

NTSTATUS
I2CReadSynchronously(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ I2C_REQUEST_SOURCE RequestSource,
    _In_ UINT8 RegisterAddress,
    _Out_writes_bytes_(Length) PVOID Data,
    _In_ ULONG Length
)
/*++

Routine Description:

    Synchronously reads data from the port controller's registers over the I2C controller
    for a request originating from the client driver.

Arguments:

    DeviceContext - Context information for the port controller device.

    RequestSource - Identify the caller so the correct WDFREQUEST can be re-used

    RegisterAddress - The I2C register address from which to read data.

    Length - Length of the data to read.

    Data - The data read from the registers.

Return Value:

    NTSTATUS

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    PAGED_CODE();

    NTSTATUS status = STATUS_UNSUCCESSFUL;
    WDF_REQUEST_SEND_OPTIONS requestOptions;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_REUSE_PARAMS reuseParams;
    ULONG_PTR bytesTransferred = 0;
    UINT8 transferBuffer[I2C_BUFFER_SIZE];

    // Static analysis cannot figure out the SPB_TRANSFER_LIST_ENTRY
    // size but using an index variable quiets the warning.
    ULONG index = 0;

    if (DeviceContext->I2CIoTarget == WDF_NO_HANDLE ||
        static_cast<ULONG>(RequestSource) >= static_cast<ULONG>(I2CRequestSourceMax) ||
        DeviceContext->OutgoingRequests[RequestSource] == WDF_NO_HANDLE)
    {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }

    if (!TcpciValidateI2cReadLength(Length, sizeof(transferBuffer)))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Invalid I2C read length: %lu (buffer: %Iu).", Length, sizeof(transferBuffer));
        status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }

    WDFREQUEST request = DeviceContext->OutgoingRequests[RequestSource];

    for (ULONG attempt = 0; attempt < TCPCI_I2C_MAX_RETRIES; ++attempt)
    {
        // Reuse the preallocated WDFREQUEST for internal requests.
        WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParams, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
        status = WdfRequestReuse(request, &reuseParams);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                "[WDFREQUEST: 0x%p] WdfRequestReuse for I2CSyncRequest failed with status %!STATUS!",
                request, status);
            goto Exit;
        }

        // Prepare the I2C transfer.
        SPB_TRANSFER_LIST_AND_ENTRIES(I2C_TRANSFER_COUNT) transferList;
        SPB_TRANSFER_LIST_INIT(&(transferList.List), I2C_TRANSFER_COUNT);

        // Static analysis can't figure out the relationship between the transfer array size
        // and the transfer count.
        _Analysis_assume_(ARRAYSIZE(transferList.List.Transfers) == I2C_TRANSFER_COUNT);

        transferList.List.Transfers[index] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionToDevice,
            0,
            &RegisterAddress,
            REGISTER_ADDR_SIZE);

        transferList.List.Transfers[index + 1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionFromDevice,
            0,
            transferBuffer,
            Length);

        // Initialize the memory descriptor with the transfer list.
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memoryDescriptor, &transferList, sizeof(transferList));

        WDF_REQUEST_SEND_OPTIONS_INIT(&requestOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        requestOptions.Timeout = WDF_REL_TIMEOUT_IN_MS(I2C_SYNCHRONOUS_TIMEOUT);

        bytesTransferred = 0;

        // Send the request to the I2C I/O Target.
        status = WdfIoTargetSendIoctlSynchronously(DeviceContext->I2CIoTarget,
            request,
            IOCTL_SPB_EXECUTE_SEQUENCE,
            &memoryDescriptor,
            NULL,
            &requestOptions,
            &bytesTransferred);
        if (NT_SUCCESS(status))
        {
            if (bytesTransferred != REGISTER_ADDR_SIZE + Length)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                    "Unexpected number of bytes transferred. Expected %lu, transferred %Iu.",
                    REGISTER_ADDR_SIZE + Length, bytesTransferred);
                status = STATUS_INFO_LENGTH_MISMATCH;
            }
            else
            {
                I2CHandleTransferSuccess(DeviceContext);
                RtlCopyMemory(Data, transferBuffer, Length);
                goto Exit;
            }
        }
        else
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                "[WDFREQUEST: 0x%p] WdfIoTargetSendIoctlSynchronously failed (attempt %lu) with status %!STATUS!",
                request, attempt + 1, status);
        }

        if (!TcpciShouldRetryI2cStatus(static_cast<TYPEC_I32>(status), attempt))
        {
            break;
        }
    }

    I2CHandleTransferFailure(DeviceContext, status, RequestSource == I2CRequestSourceAlertIsr);
Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

NTSTATUS
I2CReadSynchronouslyMultiple(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ I2C_REQUEST_SOURCE requestSource,
    _Inout_updates_(Count) REGISTER_ITEM* Items,
    _In_ ULONG Count
)
/*++

Routine Description:

    Synchronously reads data from the port controller's registers over the I2C controller
    for a request originating from the client driver.

Arguments:

    DeviceContext - Context information for the port controller device.

    RequestSource - Identify the caller so the correct WDFREQUEST can be re-used

    Items - Array of (register, data, length) triplets

    Count - Count of elements from the Items array above

Return Value:

    NTSTATUS

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    PAGED_CODE();

    NTSTATUS status = STATUS_SUCCESS;
    PREGISTER_ITEM item;

    for (ULONG i = 0; i < Count; i++)
    {
        item = &Items[i];
        status = I2CReadSynchronously(DeviceContext,
            requestSource,
            item->RegisterAddress,
            item->Data,
            item->Length);
        if (!NT_SUCCESS(status))
        {
            goto Exit;
        }
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

static NTSTATUS
I2CWriteSynchronouslyInternal(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ I2C_REQUEST_SOURCE RequestSource,
    _In_ UINT8 RegisterAddress,
    _In_reads_(Length) PVOID Data,
    _In_ ULONG Length,
    _In_ BOOLEAN AllowRecovery
)
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    PAGED_CODE();

    NTSTATUS status = STATUS_UNSUCCESSFUL;
    WDF_REQUEST_SEND_OPTIONS requestOptions;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_REUSE_PARAMS reuseParams;
    ULONG_PTR bytesTransferred = 0;
    UINT8 transferBuffer[I2C_BUFFER_SIZE];

    if (DeviceContext->I2CIoTarget == WDF_NO_HANDLE ||
        static_cast<ULONG>(RequestSource) >= static_cast<ULONG>(I2CRequestSourceMax) ||
        DeviceContext->OutgoingRequests[RequestSource] == WDF_NO_HANDLE)
    {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }

    if (!TcpciValidateI2cWriteLength(Length, sizeof(transferBuffer)))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
            "Invalid I2C write length: %lu (buffer: %Iu).", Length, sizeof(transferBuffer));
        status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }

    WDFREQUEST request = DeviceContext->OutgoingRequests[RequestSource];
    transferBuffer[0] = RegisterAddress;
    RtlCopyMemory(&transferBuffer[REGISTER_ADDR_SIZE], Data, Length);

    ULONG maxAttempts = AllowRecovery ? TCPCI_I2C_MAX_RETRIES : 1u;
    for (ULONG attempt = 0; attempt < maxAttempts; ++attempt)
    {
        // Reuse the preallocated WDFREQUEST for internal requests.
        WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParams, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
        status = WdfRequestReuse(request, &reuseParams);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                "[WDFREQUEST: 0x%p] WdfRequestReuse failed with status %!STATUS!",
                request, status);
            goto Exit;
        }

        // Initialize the memory descriptor with the write buffer.
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memoryDescriptor, &transferBuffer, REGISTER_ADDR_SIZE + Length);

        WDF_REQUEST_SEND_OPTIONS_INIT(&requestOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        requestOptions.Timeout = WDF_REL_TIMEOUT_IN_MS(I2C_SYNCHRONOUS_TIMEOUT);

        bytesTransferred = 0;

        // Send the write request to the I2C I/O Target.
        status = WdfIoTargetSendWriteSynchronously(
            DeviceContext->I2CIoTarget,
            request,
            &memoryDescriptor,
            NULL,
            &requestOptions,
            &bytesTransferred);
        if (NT_SUCCESS(status))
        {
            if (bytesTransferred != REGISTER_ADDR_SIZE + Length)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                    "Unexpected number of bytes transferred. Expected %lu, transferred %Iu.",
                    REGISTER_ADDR_SIZE + Length, bytesTransferred);
                status = STATUS_INFO_LENGTH_MISMATCH;
            }
            else
            {
                if (AllowRecovery)
                {
                    I2CHandleTransferSuccess(DeviceContext);
                }
                goto Exit;
            }
        }
        else
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                "[WDFREQUEST: 0x%p] WdfIoTargetSendWriteSynchronously failed (attempt %lu) with status %!STATUS!",
                request, attempt + 1, status);
        }

        if (!AllowRecovery || !TcpciShouldRetryI2cStatus(static_cast<TYPEC_I32>(status), attempt))
        {
            break;
        }
    }

    if (AllowRecovery)
    {
        I2CHandleTransferFailure(DeviceContext, status, RequestSource == I2CRequestSourceAlertIsr);
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_I2C);
    return status;
}

NTSTATUS
I2CWriteSynchronously(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ I2C_REQUEST_SOURCE RequestSource,
    _In_ UINT8 RegisterAddress,
    _In_reads_(Length) PVOID Data,
    _In_ ULONG Length
)
{
    PAGED_CODE();
    return I2CWriteSynchronouslyInternal(
        DeviceContext, RequestSource, RegisterAddress, Data, Length, TRUE);
}

NTSTATUS
I2CWriteSynchronouslyNoRecovery(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_ I2C_REQUEST_SOURCE RequestSource,
    _In_ UINT8 RegisterAddress,
    _In_reads_(Length) PVOID Data,
    _In_ ULONG Length
)
{
    PAGED_CODE();
    return I2CWriteSynchronouslyInternal(
        DeviceContext, RequestSource, RegisterAddress, Data, Length, FALSE);
}

void
I2CPerformDeviceReset(
    _In_ PDEVICE_CONTEXT DeviceContext
)
/*++

Routine Description:

    Recovery mechanism for a malfunctioning I2C bus.
    Attempt a platform-level device reset.
    If unsuccessful, call WdfDeviceSetFailed with WdfDeviceFailedAttemptRestart.

Arguments:

    DeviceContext - Context information for the port controller device.

--*/
{
    TRACE_FUNC_ENTRY(TRACE_I2C);

    PAGED_CODE();

    NTSTATUS status;

    if (DeviceContext->ResetInterface.DeviceReset != NULL)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
            "[WDFDEVICE: 0x%p] Performing PlatformLevelDeviceReset", DeviceContext->Device);
        status = DeviceContext->ResetInterface.DeviceReset(
            DeviceContext->ResetInterface.Context, PlatformLevelDeviceReset, 0, NULL);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_I2C,
                "[WDFDEVICE: 0x%p] PlatformLevelDeviceReset failed with status: %!STATUS!",
                DeviceContext->Device, status);

            WdfDeviceSetFailed(DeviceContext->Device, WdfDeviceFailedAttemptRestart);
        }
    }
    else
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_I2C,
            "[WDFDEVICE: 0x%p] Performing WdfDeviceSetFailed with WdfDeviceFailedAttemptRestart",
            DeviceContext->Device);

        WdfDeviceSetFailed(DeviceContext->Device, WdfDeviceFailedAttemptRestart);
    }

    TRACE_FUNC_EXIT(TRACE_I2C);
}

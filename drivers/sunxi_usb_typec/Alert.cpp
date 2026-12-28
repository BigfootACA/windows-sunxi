/* SPDX-License-Identifier: GPL-2.0-or-later */
/*++

Module Name:

    Alert.c

Abstract:

    This file contains functions that handle alerts from the port controller hardware.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "alert.tmh"

#ifdef ALLOC_PRAGMA
#pragma alloc_text (PAGE, OnInterruptPassiveIsr)
#pragma alloc_text (PAGE, OnInterruptEnable)
#pragma alloc_text (PAGE, OnInterruptDisable)
#pragma alloc_text (PAGE, ProcessAndSendAlerts)
#endif

NTSTATUS
OnInterruptEnable(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFDEVICE AssociatedDevice
)
{
    TRACE_FUNC_ENTRY(TRACE_ALERT);
    PAGED_CODE();
    UNREFERENCED_PARAMETER(Interrupt);

    PDEVICE_CONTEXT deviceContext = DeviceGetContext(AssociatedDevice);
    if (deviceContext->Passive || deviceContext->PortController == WDF_NO_HANDLE)
    {
        TRACE_FUNC_EXIT(TRACE_ALERT);
        return STATUS_SUCCESS;
    }

    deviceContext->PortControllerReady = TRUE;

    UINT16 alertMask = TCPCI_ALERT_VALID_MASK;
    NTSTATUS status = I2CWriteSynchronously(
        deviceContext,
        I2CRequestSourceAlertIsr,
        ALERT_MASK,
        &alertMask,
        sizeof(alertMask));
    if (!NT_SUCCESS(status))
    {
        deviceContext->PortControllerReady = FALSE;
    }

    TRACE_FUNC_EXIT(TRACE_ALERT);
    return status;
}

NTSTATUS
OnInterruptDisable(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFDEVICE AssociatedDevice
)
{
    TRACE_FUNC_ENTRY(TRACE_ALERT);
    PAGED_CODE();
    UNREFERENCED_PARAMETER(Interrupt);

    PDEVICE_CONTEXT deviceContext = DeviceGetContext(AssociatedDevice);
    deviceContext->PortControllerReady = FALSE;

    if (!deviceContext->Passive && deviceContext->I2CIoTarget != WDF_NO_HANDLE)
    {
        UINT16 alertMask = 0;
        (VOID)I2CWriteSynchronouslyNoRecovery(
            deviceContext,
            I2CRequestSourceAlertIsr,
            ALERT_MASK,
            &alertMask,
            sizeof(alertMask));
    }

    TRACE_FUNC_EXIT(TRACE_ALERT);
    return STATUS_SUCCESS;
}

BOOLEAN
OnInterruptPassiveIsr(
    _In_ WDFINTERRUPT PortControllerInterrupt,
    _In_ ULONG MessageID
)
/*++

Routine Description:

    Per the TCPCI spec, the port controller hardware will drive the Alert pin high
    when a hardware event occurs. This routine services such a hardware interrupt at PASSIVE_LEVEL.
    The routine determines if an interrupt is an alert from the port controller hardware;
    if so, it completes processing of the alert.

Arguments:

    Interrupt: A handle to a framework interrupt object.

    MessageID: If the device is using message-signaled interrupts (MSIs), this parameter
    is the message number that identifies the device's hardware interrupt message.
    Otherwise, this value is 0.

Return Value:

    TRUE if the function services the hardware interrupt.
    Otherwise, this function must return FALSE.

--*/
{
    TRACE_FUNC_ENTRY(TRACE_ALERT);

    UNREFERENCED_PARAMETER(MessageID);
    PAGED_CODE();

    NTSTATUS status;
    PDEVICE_CONTEXT deviceContext;
    ALERT_REGISTER alertRegister;
    BOOLEAN interruptRecognized = FALSE;
    int numAlertsProcessed = 0;
    deviceContext = DeviceGetContext(WdfInterruptGetDevice(PortControllerInterrupt));

    if (!deviceContext->PortControllerReady || deviceContext->PortController == WDF_NO_HANDLE)
    {
        goto Exit;
    }

    // Process the alerts as long as there are bits set in the alert register.
    // Set a maximum number of alerts to process in this loop. If the hardware is messed up and we're unable
    // to quiesce the interrupt by writing to the alert register, then we don't want to be stuck in an
    // infinite loop.
    while (numAlertsProcessed < MAX_ALERTS_TO_PROCESS)
    {
        status = I2CReadSynchronously(deviceContext,
            I2CRequestSourceAlertIsr,
            ALERT,
            &alertRegister,
            sizeof(alertRegister));
        if (!NT_SUCCESS(status))
        {
            goto Exit;
        }
        // If there are no handled alert bits set, we should not service this interrupt.
        if (!TcpciHasValidAlerts(alertRegister.AsUInt16))
        {
            goto Exit;
        }

        // Since there are bits set in the alert register, we can safely assume that the
        // interrupt is ours to process.
        interruptRecognized = TRUE;

        status = ProcessAndSendAlerts(&alertRegister, deviceContext);
        if (!NT_SUCCESS(status))
        {
            goto Exit;
        }
        ++numAlertsProcessed;
    }

Exit:
    TRACE_FUNC_EXIT(TRACE_ALERT);
    return interruptRecognized;
}

NTSTATUS
ProcessAndSendAlerts(
    _In_ PALERT_REGISTER AlertRegister,
    _In_ PDEVICE_CONTEXT DeviceContext
)
/*++

Routine Description:

    Processes the set of hardware alerts that were reported and notifies UcmTcpciCx of the alerts
    along with the contents of relevant registers.

Arguments:

    AlertRegister: Pointer to alert register contents.

    DeviceContext: Device's context space.

--*/
{
    TRACE_FUNC_ENTRY(TRACE_ALERT);
    PAGED_CODE();

    NTSTATUS status;
    size_t numAlerts = 0;
    UCMTCPCI_PORT_CONTROLLER_ALERT_DATA alertData;
    UCMTCPCI_PORT_CONTROLLER_CC_STATUS ccStatus;
    UCMTCPCI_PORT_CONTROLLER_POWER_STATUS powerStatus;
    UCMTCPCI_PORT_CONTROLLER_FAULT_STATUS faultStatus;
    UCMTCPCI_PORT_CONTROLLER_RECEIVE_BUFFER receiveBuffer;

    // UcmTcpciCx expects the information on all of the alerts firing presently.
    UCMTCPCI_PORT_CONTROLLER_ALERT_DATA hardwareAlerts[MAX_ALERTS];
    TCPCI_ALERT_KIND decodedAlerts[MAX_ALERTS];
    TYPEC_SIZE decodedCount;
    BOOLEAN faultNeedsReinit = FALSE;

    RtlZeroMemory(&receiveBuffer, sizeof(receiveBuffer));
    status = STATUS_SUCCESS;

    decodedCount = TcpciDecodeAlertTypes(AlertRegister->AsUInt16, decodedAlerts, MAX_ALERTS);
    for (TYPEC_SIZE i = 0; i < decodedCount; ++i)
    {
        UCMTCPCI_PORT_CONTROLLER_ALERT_DATA_INIT(&alertData);

        switch (decodedAlerts[i])
        {
        case TcpciAlertCCStatus:
            alertData.AlertType = UcmTcpciPortControllerAlertCCStatus;

            // We must read the CC status register and send the contents to
            // UcmTcpciCx along with the CC status alert.
            status = I2CReadSynchronously(DeviceContext,
                I2CRequestSourceAlertIsr,
                CC_STATUS,
                &ccStatus,
                sizeof(ccStatus));
            if (!NT_SUCCESS(status))
            {
                goto Exit;
            }

            alertData.CCStatus = ccStatus;
            break;

        case TcpciAlertPowerStatus:
            alertData.AlertType = UcmTcpciPortControllerAlertPowerStatus;

            // We must read the power status register and send the contents to
            // UcmTcpciCx along with the power status alert.
            status = I2CReadSynchronously(DeviceContext,
                I2CRequestSourceAlertIsr,
                POWER_STATUS,
                &powerStatus,
                sizeof(powerStatus));
            if (!NT_SUCCESS(status))
            {
                goto Exit;
            }

            // The TCPC cannot see the board VBUS switch: patch SourcingVbus to match Vbus.cpp.
            if (VbusAvailable(DeviceContext))
            {
                UINT8 rawPower = 0;
                RtlCopyMemory(&rawPower, &powerStatus, sizeof(rawPower));
                rawPower = TcpciPatchPowerStatus(rawPower, 1, VbusIsSourcing(DeviceContext) ? 1 : 0);
                RtlCopyMemory(&powerStatus, &rawPower, sizeof(rawPower));
            }

            alertData.PowerStatus = powerStatus;
            break;

        case TcpciAlertFault:
        {
            alertData.AlertType = UcmTcpciPortControllerAlertFault;

            // We must read the fault status register and send the contents to
            // UcmTcpciCx along with the fault alert.
            status = I2CReadSynchronously(DeviceContext,
                I2CRequestSourceAlertIsr,
                FAULT_STATUS,
                &faultStatus,
                sizeof(faultStatus));
            if (!NT_SUCCESS(status))
            {
                goto Exit;
            }

            UINT8 rawFault = faultStatus.AsUInt8;
            if (TcpciFaultNeedsReinit(rawFault))
            {
                faultNeedsReinit = TRUE;
            }

            // Clear all latched FAULT_STATUS bits that were read so no W1C bit remains asserted.
            UINT8 clearFault = TcpciFaultClearMask(rawFault);
            if (clearFault != 0)
            {
                status = I2CWriteSynchronously(DeviceContext,
                    I2CRequestSourceAlertIsr,
                    FAULT_STATUS,
                    &clearFault,
                    sizeof(clearFault));
                if (!NT_SUCCESS(status))
                {
                    goto Exit;
                }
            }

            // Report TCPCI 1.0 bits (0..6) to UcmTcpciCx.
            faultStatus.AsUInt8 = TcpciFaultUcmMask(rawFault);
            alertData.FaultStatus = faultStatus;
            break;
        }

        case TcpciAlertReceiveSOPMessageStatus:
            alertData.AlertType = UcmTcpciPortControllerAlertReceiveSOPMessageStatus;

            // We must read the receive buffer register and send the contents to
            // UcmTcpciCx along with the receive SOP alert.
            status = I2CReadSynchronously(DeviceContext,
                I2CRequestSourceAlertIsr,
                RECEIVE_BUFFER,
                &receiveBuffer,
                sizeof(receiveBuffer));
            if (!NT_SUCCESS(status))
            {
                goto Exit;
            }

            alertData.ReceiveBuffer = &receiveBuffer;
            break;

        case TcpciAlertReceivedHardReset:
            alertData.AlertType = UcmTcpciPortControllerAlertReceivedHardReset;
            break;

        case TcpciAlertRxBufferOverflow:
            alertData.AlertType = UcmTcpciPortControllerAlertRxBufferOverflow;
            break;

        case TcpciAlertTransmitSOPMessageDiscarded:
            alertData.AlertType = UcmTcpciPortControllerAlertTransmitSOPMessageDiscarded;
            break;

        case TcpciAlertTransmitSOPMessageFailed:
            alertData.AlertType = UcmTcpciPortControllerAlertTransmitSOPMessageFailed;
            break;

        case TcpciAlertTransmitSOPMessageSuccessful:
            alertData.AlertType = UcmTcpciPortControllerAlertTransmitSOPMessageSuccessful;
            break;

        case TcpciAlertVbusSinkDisconnectDetected:
            alertData.AlertType = UcmTcpciPortControllerAlertVbusSinkDisconnectDetected;
            break;

        case TcpciAlertVbusVoltageAlarmHi:
            alertData.AlertType = UcmTcpciPortControllerAlertVbusVoltageAlarmHi;
            break;

        case TcpciAlertVbusVoltageAlarmLo:
            alertData.AlertType = UcmTcpciPortControllerAlertVbusVoltageAlarmLo;
            break;
        }

        hardwareAlerts[numAlerts] = alertData;
        ++numAlerts;
    }

    // Only write back non-reserved bits see spec section 4.4.2
    AlertRegister->AsUInt16 = TcpciAlertClearMask(AlertRegister->AsUInt16);

    // Quiesce the interrupt by writing back the alert register.
    // Per TCPCI spec 4.4.2, the alert is cleared by writing a 1 back to the bit position it is to clear.
    status = I2CWriteSynchronously(DeviceContext,
        I2CRequestSourceAlertIsr,
        ALERT,
        AlertRegister,
        sizeof(*AlertRegister));
    if (!NT_SUCCESS(status))
    {
        goto Exit;
    }

Exit:
    if (NT_SUCCESS(status) && faultNeedsReinit)
    {
        // TCPC self-reset (FAULT_STATUS.AllRegistersResetToDefault): vendor
        // registers, ALERT_MASK (0x7FFF), and UcmTcpciCx-owned control
        // registers were reset. Mute ALERT_MASK immediately and request a
        // clean restart so D0Entry re-initializes the chip and PortController.
        UINT16 muteMask = 0;
        DeviceContext->PortControllerReady = FALSE;
        (VOID)I2CWriteSynchronouslyNoRecovery(DeviceContext,
            I2CRequestSourceAlertIsr,
            ALERT_MASK,
            &muteMask,
            sizeof(muteMask));
        WdfDeviceSetFailed(DeviceContext->Device, WdfDeviceFailedAttemptRestart);
        TRACE_FUNC_EXIT(TRACE_ALERT);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    if (NT_SUCCESS(status) && numAlerts > 0 && DeviceContext->PortController != WDF_NO_HANDLE)
    {
        // Send the list of hardware alerts to UcmTcpciCx.
        UcmTcpciPortControllerAlert(DeviceContext->PortController, hardwareAlerts, numAlerts);
    }

    TRACE_FUNC_EXIT(TRACE_ALERT);
    return status;
}
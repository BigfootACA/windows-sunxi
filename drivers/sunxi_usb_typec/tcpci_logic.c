/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Portable TCPCI state, alert decoding, VBUS command policy, and I2C error
 * recovery helpers.
 */
#include "tcpci_logic.h"

int TcpciValidateEt7304Id(TYPEC_U16 vendorId, TYPEC_U16 productId)
{
    return (vendorId == ET7304_VENDOR_ID && productId == ET7304_PRODUCT_ID) ? 1 : 0;
}

int TcpciHasValidAlerts(TYPEC_U16 rawAlert)
{
    return ((rawAlert & TCPCI_ALERT_VALID_MASK) != 0u) ? 1 : 0;
}

TYPEC_U16 TcpciAlertClearMask(TYPEC_U16 rawAlert)
{
    return (TYPEC_U16)(rawAlert & TCPCI_ALERT_VALID_MASK);
}

TYPEC_U8 TcpciFaultClearMask(TYPEC_U8 rawFault)
{
    /*
     * Write back every set fault bit that was read. On TCPCI 2.0 (ET7304),
     * bit 7 is W1C AllRegistersResetToDefault; clearing all read bits avoids
     * leaving a latched bit asserting ALERT.Fault.
     */
    return rawFault;
}

TYPEC_U8 TcpciFaultUcmMask(TYPEC_U8 rawFault)
{
    return (TYPEC_U8)(rawFault & TCPCI_FAULT_STATUS_MASK_ENABLED);
}

int TcpciFaultNeedsReinit(TYPEC_U8 rawFault)
{
    return ((rawFault & TCPCI_FAULT_ALL_REGISTERS_RESET_BIT) != 0u) ? 1 : 0;
}

TYPEC_SIZE TcpciDecodeAlertTypes(
    TYPEC_U16 rawAlert,
    TCPCI_ALERT_KIND *outAlerts,
    TYPEC_SIZE maxAlerts)
{
    static const struct {
        TYPEC_U16        Bit;
        TCPCI_ALERT_KIND Kind;
    } kTable[TCPCI_ALERT_MAX_COUNT] = {
        { TCPCI_ALERT_CC_STATUS,            TcpciAlertCCStatus },
        { TCPCI_ALERT_POWER_STATUS,         TcpciAlertPowerStatus },
        { TCPCI_ALERT_FAULT,                TcpciAlertFault },
        { TCPCI_ALERT_RECEIVE_SOP,          TcpciAlertReceiveSOPMessageStatus },
        { TCPCI_ALERT_RECEIVED_HARD_RESET,  TcpciAlertReceivedHardReset },
        { TCPCI_ALERT_RX_OVERFLOW,          TcpciAlertRxBufferOverflow },
        { TCPCI_ALERT_TX_DISCARDED,         TcpciAlertTransmitSOPMessageDiscarded },
        { TCPCI_ALERT_TX_FAILED,            TcpciAlertTransmitSOPMessageFailed },
        { TCPCI_ALERT_TX_SUCCESSFUL,        TcpciAlertTransmitSOPMessageSuccessful },
        { TCPCI_ALERT_VBUS_SINK_DISCONNECT, TcpciAlertVbusSinkDisconnectDetected },
        { TCPCI_ALERT_VBUS_ALARM_HI,        TcpciAlertVbusVoltageAlarmHi },
        { TCPCI_ALERT_VBUS_ALARM_LO,        TcpciAlertVbusVoltageAlarmLo },
    };

    TYPEC_SIZE count = 0u;
    TYPEC_SIZE i;

    if (!outAlerts || maxAlerts == 0u) {
        return 0u;
    }

    for (i = 0u; i < TCPCI_ALERT_MAX_COUNT; ++i) {
        if ((rawAlert & kTable[i].Bit) != 0u) {
            if (count >= maxAlerts) {
                break;
            }
            outAlerts[count++] = kTable[i].Kind;
        }
    }
    return count;
}

TYPEC_U8 TcpciPatchPowerStatus(
    TYPEC_U8 rawPowerStatus,
    int vbusSwitchAvailable,
    int vbusSourcing)
{
    if (!vbusSwitchAvailable) {
        return rawPowerStatus;
    }
    if (vbusSourcing) {
        return (TYPEC_U8)(rawPowerStatus | TCPCI_POWER_STATUS_SOURCING_VBUS_BIT);
    }
    return (TYPEC_U8)(rawPowerStatus & ~(unsigned)TCPCI_POWER_STATUS_SOURCING_VBUS_BIT);
}

TCPCI_CMD_ACTION TcpciClassifyCommand(TYPEC_U8 command, int vbusSwitchAvailable)
{
    if (command == TCPCI_CMD_SOURCE_VBUS_HIGH_VOLTAGE) {
        return TcpciCmdRejectNotSupported;
    }
    if (command == TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE) {
        return vbusSwitchAvailable ? TcpciCmdVbusSourceOn : TcpciCmdRejectNotSupported;
    }
    if (command == TCPCI_CMD_DISABLE_SOURCE_VBUS && vbusSwitchAvailable) {
        return TcpciCmdVbusSourceOff;
    }
    return TcpciCmdPassThrough;
}

TCPCI_VBUS_EXEC_RESULT TcpciExecuteVbusCommand(
    TYPEC_U8 command,
    int vbusSwitchAvailable,
    const TCPCI_VBUS_OPS *ops,
    void *ctx)
{
    TCPCI_CMD_ACTION action;
    int turnOn;

    if (!ops || !ops->SetSwitch || !ops->WriteCommand) {
        return TcpciVbusExecNotSupported;
    }

    action = TcpciClassifyCommand(command, vbusSwitchAvailable);
    if (action != TcpciCmdVbusSourceOn && action != TcpciCmdVbusSourceOff) {
        return TcpciVbusExecNotSupported;
    }

    turnOn = (action == TcpciCmdVbusSourceOn) ? 1 : 0;
    if (!ops->SetSwitch(ctx, turnOn)) {
        return TcpciVbusExecSwitchFailed;
    }

    if (!ops->WriteCommand(ctx, command)) {
        if (turnOn) {
            /* Never leave 5 V VBUS stranded on the connector if TCPCI rejects the command. */
            if (ops->SetSwitch(ctx, 0)) {
                return TcpciVbusExecI2cFailedRolledBack;
            }
            return TcpciVbusExecI2cFailedRollbackFailed;
        }
        return TcpciVbusExecI2cFailedSwitchOff;
    }

    return TcpciVbusExecOk;
}

int TcpciValidateI2cReadLength(TYPEC_U32 length, TYPEC_U32 bufferSize)
{
    return (length > 0u && length <= bufferSize) ? 1 : 0;
}

int TcpciValidateI2cWriteLength(TYPEC_U32 length, TYPEC_U32 bufferSize)
{
    if (length == 0u || bufferSize <= TCPCI_REGISTER_ADDR_SIZE) {
        return 0;
    }
    return (length <= (bufferSize - TCPCI_REGISTER_ADDR_SIZE)) ? 1 : 0;
}

int TcpciValidateTransmitByteCount(TYPEC_U8 transmitByteCount, TYPEC_SIZE bufferStructSize)
{
    if (bufferStructSize <= 1u) {
        return 0;
    }
    return ((TYPEC_SIZE)transmitByteCount < bufferStructSize) ? 1 : 0;
}

int TcpciValidateAsyncReadCompletion(
    TYPEC_SIZE bytesTransferred,
    TYPEC_SIZE bufferSize,
    TYPEC_SIZE *outReadLength)
{
    TYPEC_SIZE payload;

    if (!outReadLength) {
        return 0;
    }
    *outReadLength = 0u;
    if (bytesTransferred <= TCPCI_REGISTER_ADDR_SIZE) {
        return 0;
    }
    payload = bytesTransferred - TCPCI_REGISTER_ADDR_SIZE;
    if (payload > bufferSize) {
        return 0;
    }
    *outReadLength = payload;
    return 1;
}

int TcpciIsTeardownStatus(TYPEC_I32 status)
{
    return (status == TCPCI_NTSTATUS_CANCELLED ||
            status == TCPCI_NTSTATUS_DELETE_PENDING ||
            status == TCPCI_NTSTATUS_DEVICE_REMOVED ||
            status == TCPCI_NTSTATUS_INVALID_DEVICE_STATE) ? 1 : 0;
}

int TcpciShouldRetryI2cStatus(TYPEC_I32 status, TYPEC_U32 attemptIndex)
{
    if (status >= 0) {
        return 0;
    }
    if (TcpciIsTeardownStatus(status)) {
        return 0;
    }
    return ((attemptIndex + 1u) < TCPCI_I2C_MAX_RETRIES) ? 1 : 0;
}

void TcpciRecoveryInit(TCPCI_I2C_RECOVERY_STATE *state)
{
    if (!state) {
        return;
    }
    state->ConsecutiveErrors = 0u;
    state->ResetAttempts = 0u;
}

void TcpciRecoveryRecordSuccess(TCPCI_I2C_RECOVERY_STATE *state)
{
    if (!state) {
        return;
    }
    state->ConsecutiveErrors = 0u;
}

TCPCI_RECOVERY_ACTION TcpciRecoveryRecordFailure(
    TCPCI_I2C_RECOVERY_STATE *state,
    TYPEC_I32 status,
    int hasResetInterface,
    int inIsrContext)
{
    if (!state || status >= 0 || TcpciIsTeardownStatus(status)) {
        return TcpciRecoveryNone;
    }

    if (state->ConsecutiveErrors < 0xFFFFFFFFu) {
        state->ConsecutiveErrors++;
    }

    if (state->ConsecutiveErrors < TCPCI_I2C_ERROR_RECOVERY_THRESHOLD) {
        return TcpciRecoveryNone;
    }

    /* Reset consecutive error counter once recovery is triggered. */
    state->ConsecutiveErrors = 0u;

    /*
     * Never perform a synchronous PlatformLevelDeviceReset from inside the
     * passive ISR where the WDFINTERRUPT passive lock is held (doing so can
     * deadlock with EvtInterruptDisable during reset/D0Exit).
     */
    if (!inIsrContext && hasResetInterface && state->ResetAttempts < TCPCI_MAX_DEVICE_RESET_ATTEMPTS) {
        state->ResetAttempts++;
        return TcpciRecoveryPldr;
    }

    return TcpciRecoveryAttemptRestart;
}

void TcpciResetBudgetInit(TCPCI_RESET_BUDGET_TABLE *table)
{
    TYPEC_SIZE i;

    if (!table) {
        return;
    }
    for (i = 0u; i < TCPCI_RESET_BUDGET_SLOTS; ++i) {
        table->Entries[i].KeyLo = 0u;
        table->Entries[i].KeyHi = 0u;
        table->Entries[i].InUse = 0u;
        table->Entries[i].ResetAttempts = 0u;
    }
}

TYPEC_U8 TcpciResetBudgetLoad(
    const TCPCI_RESET_BUDGET_TABLE *table,
    TYPEC_U32 keyLo,
    TYPEC_U32 keyHi)
{
    TYPEC_SIZE i;

    if (!table || (keyLo == 0u && keyHi == 0u)) {
        return 0u;
    }
    for (i = 0u; i < TCPCI_RESET_BUDGET_SLOTS; ++i) {
        if (table->Entries[i].InUse &&
            table->Entries[i].KeyLo == keyLo &&
            table->Entries[i].KeyHi == keyHi) {
            return table->Entries[i].ResetAttempts;
        }
    }
    return 0u;
}

void TcpciResetBudgetStore(
    TCPCI_RESET_BUDGET_TABLE *table,
    TYPEC_U32 keyLo,
    TYPEC_U32 keyHi,
    TYPEC_U8 resetAttempts)
{
    TYPEC_SIZE i;
    TYPEC_SIZE freeIdx = TCPCI_RESET_BUDGET_SLOTS;

    if (!table || (keyLo == 0u && keyHi == 0u)) {
        return;
    }
    for (i = 0u; i < TCPCI_RESET_BUDGET_SLOTS; ++i) {
        if (table->Entries[i].InUse &&
            table->Entries[i].KeyLo == keyLo &&
            table->Entries[i].KeyHi == keyHi) {
            table->Entries[i].ResetAttempts = resetAttempts;
            return;
        }
        if (!table->Entries[i].InUse && freeIdx == TCPCI_RESET_BUDGET_SLOTS) {
            freeIdx = i;
        }
    }
    if (freeIdx < TCPCI_RESET_BUDGET_SLOTS) {
        table->Entries[freeIdx].KeyLo = keyLo;
        table->Entries[freeIdx].KeyHi = keyHi;
        table->Entries[freeIdx].InUse = 1u;
        table->Entries[freeIdx].ResetAttempts = resetAttempts;
    }
}

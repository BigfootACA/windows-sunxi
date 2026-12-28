/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Portable host unit tests for sunxi_usb_typec:
 *   - ET7304 identification & TCPCI alert decoding / W1C clear hygiene
 *   - External GPIO VBUS command classification, execution, and failure rollback
 *   - POWER_STATUS.SourcingVbus patching
 *   - I2C length / overflow validation, retries, and error recovery state machine
 *   - DP Alt Mode state machine (CC orientation, pin assignments, HPD, replug, reset)
 *   - DP Alt Mode callback registration / deduplication / unregistration
 */
#include "tcpci_logic.h"
#include "dp_alt_logic.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int  switch_state;
    int  switch_calls;
    int  cmd_calls;
    uint8_t last_cmd;
    int  fail_switch_on;
    int  fail_switch_off;
    int  fail_i2c;
    int  order[8];
    int  order_len;
} vbus_mock;

static int mock_set_switch(void *ctx, int on)
{
    vbus_mock *m = (vbus_mock *)ctx;
    m->switch_calls++;
    if (m->order_len < 8) {
        m->order[m->order_len++] = on ? 1 : 2;
    }
    if (on && m->fail_switch_on) {
        return 0;
    }
    if (!on && m->fail_switch_off) {
        return 0;
    }
    m->switch_state = on ? 1 : 0;
    return 1;
}

static int mock_write_cmd(void *ctx, uint8_t cmd)
{
    vbus_mock *m = (vbus_mock *)ctx;
    m->cmd_calls++;
    m->last_cmd = cmd;
    if (m->order_len < 8) {
        m->order[m->order_len++] = 3;
    }
    return m->fail_i2c ? 0 : 1;
}

static void test_et7304_id(void)
{
    assert(TcpciValidateEt7304Id(0x6DCFu, 0x1711u) == 1);
    assert(TcpciValidateEt7304Id(0x6DCEu, 0x1711u) == 0);
    assert(TcpciValidateEt7304Id(0x6DCFu, 0x1710u) == 0);
    assert(TcpciValidateEt7304Id(0x1711u, 0x6DCFu) == 0);
    assert(TcpciValidateEt7304Id(0x0000u, 0x0000u) == 0);
    assert(TcpciValidateEt7304Id(0xFFFFu, 0xFFFFu) == 0);
}

static void test_tcpci_alerts_and_faults(void)
{
    TCPCI_ALERT_KIND out[TCPCI_ALERT_MAX_COUNT];
    size_t n;

    /* Zero and reserved/upper bits only: must not be treated as valid alerts. */
    assert(TcpciHasValidAlerts(0x0000u) == 0);
    assert(TcpciHasValidAlerts(0xF000u) == 0);
    assert(TcpciHasValidAlerts(0x7000u) == 0);
    assert(TcpciAlertClearMask(0xF000u) == 0x0000u);

    /* Single alerts and upper-bit masking. */
    assert(TcpciHasValidAlerts(TCPCI_ALERT_CC_STATUS) == 1);
    assert(TcpciAlertClearMask((uint16_t)(TCPCI_ALERT_CC_STATUS | 0x8000u)) == TCPCI_ALERT_CC_STATUS);

    n = TcpciDecodeAlertTypes(TCPCI_ALERT_CC_STATUS | TCPCI_ALERT_POWER_STATUS, out, TCPCI_ALERT_MAX_COUNT);
    assert(n == 2u);
    assert(out[0] == TcpciAlertCCStatus);
    assert(out[1] == TcpciAlertPowerStatus);

    /* All 12 valid alerts plus reserved upper bits: decode exactly 12. */
    n = TcpciDecodeAlertTypes(0xFFFFu, out, TCPCI_ALERT_MAX_COUNT);
    assert(n == TCPCI_ALERT_MAX_COUNT);
    assert(out[0] == TcpciAlertCCStatus);
    assert(out[1] == TcpciAlertPowerStatus);
    assert(out[2] == TcpciAlertFault);
    assert(out[3] == TcpciAlertReceiveSOPMessageStatus);
    assert(out[4] == TcpciAlertReceivedHardReset);
    assert(out[5] == TcpciAlertRxBufferOverflow);
    assert(out[6] == TcpciAlertTransmitSOPMessageDiscarded);
    assert(out[7] == TcpciAlertTransmitSOPMessageFailed);
    assert(out[8] == TcpciAlertTransmitSOPMessageSuccessful);
    assert(out[9] == TcpciAlertVbusSinkDisconnectDetected);
    assert(out[10] == TcpciAlertVbusVoltageAlarmHi);
    assert(out[11] == TcpciAlertVbusVoltageAlarmLo);
    assert(TcpciAlertClearMask(0xFFFFu) == TCPCI_ALERT_VALID_MASK);

    /* Buffer bounds and NULL handling. */
    assert(TcpciDecodeAlertTypes(0x0FFFu, NULL, 4u) == 0u);
    assert(TcpciDecodeAlertTypes(0x0FFFu, out, 0u) == 0u);
    assert(TcpciDecodeAlertTypes(0x0FFFu, out, 3u) == 3u);

    /* FAULT_STATUS clear writes back all set bits including TCPCI 2.0 bit 7. */
    assert(TcpciFaultClearMask(0x00u) == 0x00u);
    assert(TcpciFaultClearMask(0x7Fu) == 0x7Fu);
    assert(TcpciFaultClearMask(0x80u) == 0x80u);
    assert(TcpciFaultClearMask(0xFFu) == 0xFFu);

    /* FAULT_STATUS TCPCI 1.0 UCM mask & bit 7 self-reset detection. */
    assert(TcpciFaultUcmMask(0x00u) == 0x00u);
    assert(TcpciFaultUcmMask(0x7Fu) == 0x7Fu);
    assert(TcpciFaultUcmMask(0x80u) == 0x00u);
    assert(TcpciFaultUcmMask(0x85u) == 0x05u);
    assert(TcpciFaultNeedsReinit(0x00u) == 0);
    assert(TcpciFaultNeedsReinit(0x7Fu) == 0);
    assert(TcpciFaultNeedsReinit(0x80u) == 1);
    assert(TcpciFaultNeedsReinit(0xFFu) == 1);
}

static void test_power_status_patch(void)
{
    uint8_t base = TCPCI_POWER_STATUS_VBUS_PRESENT_BIT | TCPCI_POWER_STATUS_VCONN_PRESENT_BIT;

    /* Sink-only port (no external VBUS switch): unchanged. */
    assert(TcpciPatchPowerStatus(base, 0, 1) == base);
    assert(TcpciPatchPowerStatus((uint8_t)(base | TCPCI_POWER_STATUS_SOURCING_VBUS_BIT), 0, 0) ==
           (uint8_t)(base | TCPCI_POWER_STATUS_SOURCING_VBUS_BIT));

    /* External VBUS switch present: bit 4 tracks software switch state. */
    assert(TcpciPatchPowerStatus(base, 1, 1) == (uint8_t)(base | TCPCI_POWER_STATUS_SOURCING_VBUS_BIT));
    assert(TcpciPatchPowerStatus((uint8_t)(base | TCPCI_POWER_STATUS_SOURCING_VBUS_BIT), 1, 0) == base);
    assert(TcpciPatchPowerStatus(0xFFu, 1, 0) == (uint8_t)(0xFFu & ~TCPCI_POWER_STATUS_SOURCING_VBUS_BIT));
}

static void test_vbus_commands_and_rollback(void)
{
    TCPCI_VBUS_OPS ops = { mock_set_switch, mock_write_cmd };
    vbus_mock m;

    /* Command classification. */
    assert(TcpciClassifyCommand(TCPCI_CMD_SOURCE_VBUS_HIGH_VOLTAGE, 0) == TcpciCmdRejectNotSupported);
    assert(TcpciClassifyCommand(TCPCI_CMD_SOURCE_VBUS_HIGH_VOLTAGE, 1) == TcpciCmdRejectNotSupported);
    assert(TcpciClassifyCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 0) == TcpciCmdRejectNotSupported);
    assert(TcpciClassifyCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 1) == TcpciCmdVbusSourceOn);
    assert(TcpciClassifyCommand(TCPCI_CMD_DISABLE_SOURCE_VBUS, 0) == TcpciCmdPassThrough);
    assert(TcpciClassifyCommand(TCPCI_CMD_DISABLE_SOURCE_VBUS, 1) == TcpciCmdVbusSourceOff);
    assert(TcpciClassifyCommand(TCPCI_CMD_LOOK_4_CONNECTION, 1) == TcpciCmdPassThrough);
    assert(TcpciClassifyCommand(TCPCI_CMD_SINK_VBUS, 1) == TcpciCmdPassThrough);
    assert(TcpciClassifyCommand(TCPCI_CMD_DISABLE_SINK_VBUS, 1) == TcpciCmdPassThrough);

    /* Happy path: Source VBUS default 5V ON -> switch ON, then TCPCI command 0x77. */
    memset(&m, 0, sizeof(m));
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 1, &ops, &m) == TcpciVbusExecOk);
    assert(m.switch_state == 1);
    assert(m.switch_calls == 1 && m.cmd_calls == 1);
    assert(m.last_cmd == TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE);
    assert(m.order_len == 2 && m.order[0] == 1 && m.order[1] == 3);

    /* Happy path: Disable Source VBUS -> switch OFF, then TCPCI command 0x66. */
    m.order_len = 0;
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_DISABLE_SOURCE_VBUS, 1, &ops, &m) == TcpciVbusExecOk);
    assert(m.switch_state == 0);
    assert(m.last_cmd == TCPCI_CMD_DISABLE_SOURCE_VBUS);
    assert(m.order_len == 2 && m.order[0] == 2 && m.order[1] == 3);

    /* Switch enable fails -> I2C write must not be attempted. */
    memset(&m, 0, sizeof(m));
    m.fail_switch_on = 1;
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 1, &ops, &m) == TcpciVbusExecSwitchFailed);
    assert(m.switch_state == 0 && m.cmd_calls == 0);

    /* Switch enables 5V, then I2C fails -> MUST roll back switch to OFF! */
    memset(&m, 0, sizeof(m));
    m.fail_i2c = 1;
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 1, &ops, &m) ==
           TcpciVbusExecI2cFailedRolledBack);
    assert(m.switch_state == 0);
    assert(m.switch_calls == 2 && m.cmd_calls == 1);
    assert(m.order_len == 3 && m.order[0] == 1 && m.order[1] == 3 && m.order[2] == 2);

    /* Switch enables 5V, I2C fails, AND rollback fails -> distinct error reported. */
    memset(&m, 0, sizeof(m));
    m.fail_i2c = 1;
    m.fail_switch_off = 1;
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 1, &ops, &m) ==
           TcpciVbusExecI2cFailedRollbackFailed);
    assert(m.switch_calls == 2 && m.cmd_calls == 1);

    /* Disable Source VBUS: switch turns OFF, then I2C fails -> switch remains OFF, no extra toggle. */
    memset(&m, 0, sizeof(m));
    m.switch_state = 1;
    m.fail_i2c = 1;
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_DISABLE_SOURCE_VBUS, 1, &ops, &m) == TcpciVbusExecI2cFailedSwitchOff);
    assert(m.switch_state == 0 && m.switch_calls == 1 && m.cmd_calls == 1);

    /* Unsupported command / NULL ops. */
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_HIGH_VOLTAGE, 1, &ops, &m) == TcpciVbusExecNotSupported);
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 0, &ops, &m) == TcpciVbusExecNotSupported);
    assert(TcpciExecuteVbusCommand(TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE, 1, NULL, &m) == TcpciVbusExecNotSupported);
}

static void test_i2c_bounds_and_recovery(void)
{
    size_t readLen = 99u;
    TCPCI_I2C_RECOVERY_STATE rec;
    const int32_t kIoErr = (int32_t)0xC0000185; /* STATUS_IO_DEVICE_ERROR */

    /* Read bounds. */
    assert(TcpciValidateI2cReadLength(0u, TCPCI_I2C_BUFFER_SIZE) == 0);
    assert(TcpciValidateI2cReadLength(1u, TCPCI_I2C_BUFFER_SIZE) == 1);
    assert(TcpciValidateI2cReadLength(TCPCI_I2C_BUFFER_SIZE, TCPCI_I2C_BUFFER_SIZE) == 1);
    assert(TcpciValidateI2cReadLength(TCPCI_I2C_BUFFER_SIZE + 1u, TCPCI_I2C_BUFFER_SIZE) == 0);
    assert(TcpciValidateI2cReadLength(0xFFFFFFFFu, TCPCI_I2C_BUFFER_SIZE) == 0);

    /* Write bounds (including UINT32_MAX overflow regression!). */
    assert(TcpciValidateI2cWriteLength(0u, TCPCI_I2C_BUFFER_SIZE) == 0);
    assert(TcpciValidateI2cWriteLength(1u, TCPCI_I2C_BUFFER_SIZE) == 1);
    assert(TcpciValidateI2cWriteLength(TCPCI_I2C_BUFFER_SIZE - 1u, TCPCI_I2C_BUFFER_SIZE) == 1);
    assert(TcpciValidateI2cWriteLength(TCPCI_I2C_BUFFER_SIZE, TCPCI_I2C_BUFFER_SIZE) == 0);
    assert(TcpciValidateI2cWriteLength(0xFFFFFFFFu, TCPCI_I2C_BUFFER_SIZE) == 0);
    assert(TcpciValidateI2cWriteLength(1u, 1u) == 0);
    assert(TcpciValidateI2cWriteLength(1u, 0u) == 0);

    /* Transmit buffer byte count bounds (31-byte TCPCI transmit buffer struct). */
    assert(TcpciValidateTransmitByteCount(0u, TCPCI_TRANSMIT_BUFFER_STRUCT_SIZE) == 1);
    assert(TcpciValidateTransmitByteCount(30u, TCPCI_TRANSMIT_BUFFER_STRUCT_SIZE) == 1);
    assert(TcpciValidateTransmitByteCount(31u, TCPCI_TRANSMIT_BUFFER_STRUCT_SIZE) == 0);
    assert(TcpciValidateTransmitByteCount(255u, TCPCI_TRANSMIT_BUFFER_STRUCT_SIZE) == 0);

    /* Async read completion bounds (prevents OOB read on bogus SPB Information). */
    assert(TcpciValidateAsyncReadCompletion(0u, TCPCI_I2C_BUFFER_SIZE, &readLen) == 0 && readLen == 0u);
    assert(TcpciValidateAsyncReadCompletion(1u, TCPCI_I2C_BUFFER_SIZE, &readLen) == 0 && readLen == 0u);
    assert(TcpciValidateAsyncReadCompletion(2u, TCPCI_I2C_BUFFER_SIZE, &readLen) == 1 && readLen == 1u);
    assert(TcpciValidateAsyncReadCompletion(51u, TCPCI_I2C_BUFFER_SIZE, &readLen) == 1 && readLen == 50u);
    assert(TcpciValidateAsyncReadCompletion(52u, TCPCI_I2C_BUFFER_SIZE, &readLen) == 0 && readLen == 0u);
    assert(TcpciValidateAsyncReadCompletion(10u, TCPCI_I2C_BUFFER_SIZE, NULL) == 0);

    /* Retry policy. */
    assert(TcpciShouldRetryI2cStatus(TCPCI_NTSTATUS_SUCCESS, 0u) == 0);
    assert(TcpciShouldRetryI2cStatus(TCPCI_NTSTATUS_CANCELLED, 0u) == 0);
    assert(TcpciShouldRetryI2cStatus(TCPCI_NTSTATUS_DELETE_PENDING, 0u) == 0);
    assert(TcpciShouldRetryI2cStatus(TCPCI_NTSTATUS_DEVICE_REMOVED, 0u) == 0);
    assert(TcpciShouldRetryI2cStatus(TCPCI_NTSTATUS_INVALID_DEVICE_STATE, 0u) == 0);
    assert(TcpciShouldRetryI2cStatus(kIoErr, 0u) == 1);
    assert(TcpciShouldRetryI2cStatus(kIoErr, 1u) == 1);
    assert(TcpciShouldRetryI2cStatus(kIoErr, 2u) == 0);

    /* Error recovery: transient errors cleared by success must not fail device. */
    TcpciRecoveryInit(&rec);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
    TcpciRecoveryRecordSuccess(&rec);
    assert(rec.ConsecutiveErrors == 0u);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);

    /* Teardown statuses must never trigger recovery. */
    assert(TcpciRecoveryRecordFailure(&rec, TCPCI_NTSTATUS_CANCELLED, 1, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, TCPCI_NTSTATUS_DEVICE_REMOVED, 1, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, TCPCI_NTSTATUS_DELETE_PENDING, 1, 0) == TcpciRecoveryNone);

    /* PLDR attempted exactly MAX_DEVICE_RESET_ATTEMPTS (3) times, then AttemptRestart. */
    TcpciRecoveryInit(&rec);
    for (int reset = 1; reset <= 3; ++reset) {
        assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
        assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
        assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryPldr);
        assert(rec.ResetAttempts == (uint8_t)reset);
    }
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryAttemptRestart);
    assert(rec.ResetAttempts == 3u);

    /* Inside ISR/DPC context: never synchronous PLDR (avoids interrupt-lock deadlock). */
    TcpciRecoveryInit(&rec);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 1) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 1) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 1) == TcpciRecoveryAttemptRestart);
    assert(rec.ResetAttempts == 0u);

    /* Without PLDR interface: falls back directly to AttemptRestart. */
    TcpciRecoveryInit(&rec);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 0, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 0, 0) == TcpciRecoveryNone);
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 0, 0) == TcpciRecoveryAttemptRestart);

    /* ConsecutiveErrors saturation guard (no uint32_t wrap). */
    TcpciRecoveryInit(&rec);
    rec.ConsecutiveErrors = 0xFFFFFFFFu;
    assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 0, 0) == TcpciRecoveryAttemptRestart);
    assert(rec.ConsecutiveErrors == 0u);

    /* Driver-global PLDR reset budget persists across simulated FDO rebuilds. */
    {
        TCPCI_RESET_BUDGET_TABLE budget;
        TcpciResetBudgetInit(&budget);
        assert(TcpciResetBudgetLoad(&budget, 0u, 0u) == 0u);
        assert(TcpciResetBudgetLoad(&budget, 0x1001u, 0u) == 0u);

        for (int cycle = 1; cycle <= 3; ++cycle) {
            /* Fresh DEVICE_CONTEXT after PLDR rebuild loads persisted attempts. */
            TcpciRecoveryInit(&rec);
            rec.ResetAttempts = TcpciResetBudgetLoad(&budget, 0x1001u, 0u);
            assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
            assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
            assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryPldr);
            assert(rec.ResetAttempts == (uint8_t)cycle);
            TcpciResetBudgetStore(&budget, 0x1001u, 0u, rec.ResetAttempts);
        }

        /* 4th rebuild sees budget exhausted and falls back to AttemptRestart. */
        TcpciRecoveryInit(&rec);
        rec.ResetAttempts = TcpciResetBudgetLoad(&budget, 0x1001u, 0u);
        assert(rec.ResetAttempts == 3u);
        assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
        assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryNone);
        assert(TcpciRecoveryRecordFailure(&rec, kIoErr, 1, 0) == TcpciRecoveryAttemptRestart);

        /* Second device key is tracked independently. */
        assert(TcpciResetBudgetLoad(&budget, 0x2002u, 0u) == 0u);
        TcpciResetBudgetStore(&budget, 0x2002u, 0u, 1u);
        assert(TcpciResetBudgetLoad(&budget, 0x2002u, 0u) == 1u);
        assert(TcpciResetBudgetLoad(&budget, 0x1001u, 0u) == 3u);
    }
}

static int is_display_connected(const DPALT_LOGIC_STATE *state)
{
    return (state->Orientation != DpAltOrientationNone &&
            state->PinAssignment != DpAltPinNone &&
            state->HpdHigh != 0u) ? 1 : 0;
}

static void test_dp_alt_state_machine_and_replug(void)
{
    DPALT_STATE_MACHINE sm;

    DpAltSmInit(&sm);
    assert(sm.State.Orientation == DpAltOrientationNone);
    assert(sm.State.PinAssignment == DpAltPinNone);
    assert(sm.State.HpdHigh == 0u);
    assert(sm.State.HpdIrq == 0u);
    assert(sm.State.MultiFunction == 0u);
    assert(is_display_connected(&sm.State) == 0);

    /* Orientation before Enter Mode is latched silently. */
    assert(DpAltSmSetPlugOrientation(&sm, 0) == 0);
    assert(DpAltSmSetPlugOrientation(&sm, 1) == 0);
    assert(DpAltSmSetPlugOrientation(&sm, 0) == 0);

    /* Non-DP SVIDs are ignored. */
    assert(DpAltSmAltModeEntered(&sm, 0x8087u) == 0);
    assert(DpAltSmAltModeExited(&sm, 0x8087u) == 0);
    assert(sm.Entered == 0u);

    /* Plug-in 1: Normal (CC1), Pin C (4-lane DP), HPD High. */
    assert(DpAltSmAltModeEntered(&sm, DPALT_SVID_DISPLAYPORT) == 1);
    assert(sm.Entered == 1u);
    assert(sm.State.Orientation == DpAltOrientationNormal);
    assert(sm.State.PinAssignment == DpAltPinNone);
    assert(is_display_connected(&sm.State) == 0);

    /* Duplicate Enter Mode is a no-op. */
    assert(DpAltSmAltModeEntered(&sm, DPALT_SVID_DISPLAYPORT) == 0);

    assert(DpAltSmDisplayPortConfigured(&sm, DpAltPinC) == 1);
    assert(sm.State.PinAssignment == DpAltPinC);
    assert(sm.State.MultiFunction == 0u);
    assert(is_display_connected(&sm.State) == 0); /* HPD still low */

    /* Identical reconfigure does not spam callbacks. */
    assert(DpAltSmDisplayPortConfigured(&sm, DpAltPinC) == 0);

    assert(DpAltSmHpdStatusChanged(&sm, 1) == 1);
    assert(sm.State.HpdHigh == 1u);
    assert(is_display_connected(&sm.State) == 1);

    /* Duplicate HPD High does not spam callbacks. */
    assert(DpAltSmHpdStatusChanged(&sm, 1) == 0);

    /* HPD drop and re-assert (sink sleep/wake or EDID change). */
    assert(DpAltSmHpdStatusChanged(&sm, 0) == 1);
    assert(is_display_connected(&sm.State) == 0);
    assert(DpAltSmHpdStatusChanged(&sm, 1) == 1);
    assert(is_display_connected(&sm.State) == 1);

    /* Unplug: Exit DP Alt Mode -> full safe state. */
    assert(DpAltSmAltModeExited(&sm, DPALT_SVID_DISPLAYPORT) == 1);
    assert(sm.Entered == 0u);
    assert(sm.State.Orientation == DpAltOrientationNone);
    assert(sm.State.PinAssignment == DpAltPinNone);
    assert(sm.State.HpdHigh == 0u);
    assert(sm.State.MultiFunction == 0u);
    assert(is_display_connected(&sm.State) == 0);
    assert(DpAltSmAltModeExited(&sm, DPALT_SVID_DISPLAYPORT) == 0);

    /* Plug-in 2 (replug flipped to CC2): Pin D (2-lane DP + USB3 concurrency). */
    assert(DpAltSmSetPlugOrientation(&sm, 1) == 0);
    assert(DpAltSmAltModeEntered(&sm, DPALT_SVID_DISPLAYPORT) == 1);
    assert(sm.State.Orientation == DpAltOrientationReverse);
    assert(DpAltSmDisplayPortConfigured(&sm, DpAltPinD) == 1);
    assert(sm.State.PinAssignment == DpAltPinD);
    assert(sm.State.MultiFunction == 1u);
    assert(DpAltSmHpdStatusChanged(&sm, 1) == 1);
    assert(is_display_connected(&sm.State) == 1);

    /* DisplayOut Off clears pin, multi-function, and HPD; repeated Off is a no-op. */
    assert(DpAltSmDisplayOutStatusChanged(&sm, 0, DpAltPinNone) == 1);
    assert(sm.State.PinAssignment == DpAltPinNone);
    assert(sm.State.MultiFunction == 0u);
    assert(sm.State.HpdHigh == 0u);
    assert(is_display_connected(&sm.State) == 0);
    assert(DpAltSmDisplayOutStatusChanged(&sm, 0, DpAltPinNone) == 0);

    /* DisplayOut On with Pin F (multi-function) and Pin E (4-lane). */
    assert(DpAltSmDisplayOutStatusChanged(&sm, 1, DpAltPinF) == 1);
    assert(sm.State.PinAssignment == DpAltPinF && sm.State.MultiFunction == 1u);
    assert(DpAltSmDisplayOutStatusChanged(&sm, 1, DpAltPinE) == 1);
    assert(sm.State.PinAssignment == DpAltPinE && sm.State.MultiFunction == 0u);

    /* Live orientation change while entered notifies consumers. */
    assert(DpAltSmSetPlugOrientation(&sm, 0) == 1);
    assert(sm.State.Orientation == DpAltOrientationNormal);

    /* D0Exit / stop reset returns to safe state and is idempotent. */
    assert(DpAltSmReset(&sm) == 1);
    assert(sm.Entered == 0u);
    assert(sm.State.Orientation == DpAltOrientationNone);
    assert(sm.State.PinAssignment == DpAltPinNone);
    assert(sm.State.HpdHigh == 0u);
    assert(DpAltSmReset(&sm) == 0);

    /* Reset also catches non-safe state even if Entered was 0 (e.g. stray HPD). */
    assert(DpAltSmHpdStatusChanged(&sm, 1) == 1);
    assert(DpAltSmReset(&sm) == 1);
    assert(sm.State.HpdHigh == 0u);

    /* DisplayOut On without prior EnterMode implicitly enters DP Alt Mode. */
    DpAltSmInit(&sm);
    assert(DpAltSmSetPlugOrientation(&sm, 1) == 0);
    assert(DpAltSmDisplayOutStatusChanged(&sm, 1, DpAltPinC) == 1);
    assert(sm.Entered == 1u);
    assert(sm.State.Orientation == DpAltOrientationReverse);
    assert(sm.State.PinAssignment == DpAltPinC);
    assert(DpAltSmDisplayOutStatusChanged(&sm, 1, DpAltPinC) == 0);

    /* HPD High before EnterMode then DisplayPortConfigured becomes connected. */
    DpAltSmInit(&sm);
    assert(DpAltSmHpdStatusChanged(&sm, 1) == 1);
    assert(is_display_connected(&sm.State) == 0);
    assert(DpAltSmDisplayPortConfigured(&sm, DpAltPinD) == 1);
    assert(sm.Entered == 1u);
    assert(sm.State.HpdHigh == 1u);
    assert(is_display_connected(&sm.State) == 1);
}

static void test_dp_alt_callbacks(void)
{
    DPALT_CB_TABLE tbl;
    int cb1 = 1, cb2 = 2, cb3 = 3;
    int ctx1 = 10, ctx2 = 20;

    DpAltCbInit(&tbl);

    /* NULL callback rejected. */
    assert(DpAltCbRegister(&tbl, NULL, &ctx1) == DpAltCbInvalid);
    assert(DpAltCbRegister(NULL, &cb1, &ctx1) == DpAltCbInvalid);

    /* Register first callback, reject exact duplicate. */
    assert(DpAltCbRegister(&tbl, &cb1, &ctx1) == DpAltCbOk);
    assert(DpAltCbRegister(&tbl, &cb1, &ctx1) == DpAltCbDuplicate);

    /* Same callback with different context allowed in slot 2; 3rd rejected as full. */
    assert(DpAltCbRegister(&tbl, &cb1, &ctx2) == DpAltCbOk);
    assert(DpAltCbRegister(&tbl, &cb2, &ctx1) == DpAltCbFull);

    /* Unregister non-matching pair removes 0. */
    assert(DpAltCbUnregister(&tbl, &cb3, &ctx1) == 0);
    assert(DpAltCbUnregister(&tbl, &cb1, &ctx1) == 1);

    /* Freed slot can now be reused. */
    assert(DpAltCbRegister(&tbl, &cb2, &ctx1) == DpAltCbOk);
    assert(DpAltCbUnregister(&tbl, &cb1, &ctx2) == 1);
    assert(DpAltCbUnregister(&tbl, &cb2, &ctx1) == 1);
}

int main(void)
{
    test_et7304_id();
    test_tcpci_alerts_and_faults();
    test_power_status_patch();
    test_vbus_commands_and_rollback();
    test_i2c_bounds_and_recovery();
    test_dp_alt_state_machine_and_replug();
    test_dp_alt_callbacks();
    printf("PASS: sunxi_usb_typec host unit tests.\n");
    return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Portable TCPCI state, alert decoding, VBUS command policy, and I2C error
 * recovery helpers shared between the KMDF sunxi_usb_typec driver and host
 * unit tests.
 */
#pragma once

#ifndef SUNXI_TYPEC_PORTABLE_TYPES_DEFINED
#define SUNXI_TYPEC_PORTABLE_TYPES_DEFINED
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  TYPEC_U8;
typedef UINT16 TYPEC_U16;
typedef UINT32 TYPEC_U32;
typedef INT32  TYPEC_I32;
typedef SIZE_T TYPEC_SIZE;
#else
#include <stddef.h>
#include <stdint.h>
typedef uint8_t  TYPEC_U8;
typedef uint16_t TYPEC_U16;
typedef uint32_t TYPEC_U32;
typedef int32_t  TYPEC_I32;
typedef size_t   TYPEC_SIZE;
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ET7304 identification registers (VENDOR_ID / PRODUCT_ID). */
#define ET7304_VENDOR_ID                        0x6DCFu
#define ET7304_PRODUCT_ID                       0x1711u

/* TCPCI ALERT bit positions (TCPCI Rev 1.0 Table 4-4). */
#define TCPCI_ALERT_CC_STATUS                   0x0001u
#define TCPCI_ALERT_POWER_STATUS                0x0002u
#define TCPCI_ALERT_RECEIVE_SOP                 0x0004u
#define TCPCI_ALERT_RECEIVED_HARD_RESET         0x0008u
#define TCPCI_ALERT_TX_FAILED                   0x0010u
#define TCPCI_ALERT_TX_DISCARDED                0x0020u
#define TCPCI_ALERT_TX_SUCCESSFUL               0x0040u
#define TCPCI_ALERT_VBUS_ALARM_HI               0x0080u
#define TCPCI_ALERT_VBUS_ALARM_LO               0x0100u
#define TCPCI_ALERT_FAULT                       0x0200u
#define TCPCI_ALERT_RX_OVERFLOW                 0x0400u
#define TCPCI_ALERT_VBUS_SINK_DISCONNECT        0x0800u

/*
 * Only unmask and dispatch the 12 alerts supported by UcmTcpciCx 1.0.
 * Leaving bits 12..14 unmasked while clearing only 0x0FFF would cause an
 * unacknowledged level-triggered interrupt storm on TCPCI 2.0 parts (ET7304).
 * Stale latched event bits (excluding live CCStatus/PowerStatus) are cleared
 * during D0 initialization before unmasking ALERT_MASK.
 */
#define TCPCI_ALERT_VALID_MASK                  0x0FFFu
#define TCPCI_ALERT_STALE_CLEAR_MASK            0x0FFCu
#define TCPCI_ALERT_MAX_COUNT                   12u
#define TCPCI_ALERT_MAX_LOOP                    10u

/*
 * POWER_STATUS_MASK and FAULT_STATUS_MASK:
 * UcmTcpciCx 1.0 models FAULT_STATUS bits 0..6 (0x7F). In TCPCI 2.0,
 * FAULT_STATUS bit 7 (AllRegistersResetToDefault) is W1C and cannot be masked
 * via FAULT_STATUS_MASK (whose bit 7 is reserved); when bit 7 is observed,
 * the driver W1Cs all read fault bits, mutes ALERT_MASK, and requests restart
 * so both ET7304 vendor registers and UcmTcpciCx state re-synchronize.
 */
#define TCPCI_POWER_STATUS_MASK_ENABLED         0xFFu
#define TCPCI_FAULT_STATUS_MASK_ENABLED         0x7Fu
#define TCPCI_FAULT_ALL_REGISTERS_RESET_BIT     0x80u

/* POWER_STATUS bit 4: Sourcing VBUS (TCPCI Rev 1.0 Table 4-15). */
#define TCPCI_POWER_STATUS_SINKING_VBUS_BIT     0x01u
#define TCPCI_POWER_STATUS_VCONN_PRESENT_BIT    0x02u
#define TCPCI_POWER_STATUS_VBUS_PRESENT_BIT     0x04u
#define TCPCI_POWER_STATUS_SOURCING_VBUS_BIT    0x10u
#define TCPCI_POWER_STATUS_SOURCING_HV_BIT      0x20u

/* TCPCI COMMAND register values (TCPCI Rev 1.0 Table 4-19). */
#define TCPCI_CMD_WAKE_I2C                      0x11u
#define TCPCI_CMD_DISABLE_VBUS_DETECT           0x22u
#define TCPCI_CMD_ENABLE_VBUS_DETECT            0x33u
#define TCPCI_CMD_DISABLE_SINK_VBUS             0x44u
#define TCPCI_CMD_SINK_VBUS                     0x55u
#define TCPCI_CMD_DISABLE_SOURCE_VBUS           0x66u
#define TCPCI_CMD_SOURCE_VBUS_DEFAULT_VOLTAGE   0x77u
#define TCPCI_CMD_SOURCE_VBUS_HIGH_VOLTAGE      0x88u
#define TCPCI_CMD_LOOK_4_CONNECTION             0x99u
#define TCPCI_CMD_RX_ONE_MORE                   0xAAu
#define TCPCI_CMD_I2C_IDLE                      0xFFu

/* I2C transfer & recovery bounds. */
#define TCPCI_I2C_BUFFER_SIZE                   50u
#define TCPCI_REGISTER_ADDR_SIZE                1u
#define TCPCI_TRANSMIT_BUFFER_STRUCT_SIZE       31u
#define TCPCI_I2C_MAX_RETRIES                   3u
#define TCPCI_I2C_ERROR_RECOVERY_THRESHOLD      3u
#define TCPCI_MAX_DEVICE_RESET_ATTEMPTS         3u
#define TCPCI_RESET_BUDGET_SLOTS                8u

/* NTSTATUS values used by the portable recovery policy. */
#define TCPCI_NTSTATUS_SUCCESS                  ((TYPEC_I32)0x00000000)
#define TCPCI_NTSTATUS_CANCELLED                ((TYPEC_I32)0xC0000120)
#define TCPCI_NTSTATUS_DELETE_PENDING           ((TYPEC_I32)0xC0000056)
#define TCPCI_NTSTATUS_DEVICE_REMOVED           ((TYPEC_I32)0xC00002B6)
#define TCPCI_NTSTATUS_INVALID_DEVICE_STATE     ((TYPEC_I32)0xC0000184)

typedef enum _TCPCI_ALERT_KIND {
    TcpciAlertCCStatus = 0,
    TcpciAlertPowerStatus,
    TcpciAlertFault,
    TcpciAlertReceiveSOPMessageStatus,
    TcpciAlertReceivedHardReset,
    TcpciAlertRxBufferOverflow,
    TcpciAlertTransmitSOPMessageDiscarded,
    TcpciAlertTransmitSOPMessageFailed,
    TcpciAlertTransmitSOPMessageSuccessful,
    TcpciAlertVbusSinkDisconnectDetected,
    TcpciAlertVbusVoltageAlarmHi,
    TcpciAlertVbusVoltageAlarmLo,
} TCPCI_ALERT_KIND;

typedef enum _TCPCI_CMD_ACTION {
    TcpciCmdPassThrough = 0,
    TcpciCmdRejectNotSupported,
    TcpciCmdVbusSourceOn,
    TcpciCmdVbusSourceOff,
} TCPCI_CMD_ACTION;

typedef enum _TCPCI_VBUS_EXEC_RESULT {
    TcpciVbusExecOk = 0,
    TcpciVbusExecNotSupported,
    TcpciVbusExecSwitchFailed,
    TcpciVbusExecI2cFailedRolledBack,
    TcpciVbusExecI2cFailedRollbackFailed,
    TcpciVbusExecI2cFailedSwitchOff,
} TCPCI_VBUS_EXEC_RESULT;

typedef struct _TCPCI_VBUS_OPS {
    int (*SetSwitch)(void *ctx, int on);
    int (*WriteCommand)(void *ctx, TYPEC_U8 command);
} TCPCI_VBUS_OPS;

typedef enum _TCPCI_RECOVERY_ACTION {
    TcpciRecoveryNone = 0,
    TcpciRecoveryPldr,
    TcpciRecoveryAttemptRestart,
} TCPCI_RECOVERY_ACTION;

typedef struct _TCPCI_I2C_RECOVERY_STATE {
    TYPEC_U32 ConsecutiveErrors;
    TYPEC_U8  ResetAttempts;
} TCPCI_I2C_RECOVERY_STATE;

typedef struct _TCPCI_RESET_BUDGET_ENTRY {
    TYPEC_U32 KeyLo;
    TYPEC_U32 KeyHi;
    TYPEC_U8  InUse;
    TYPEC_U8  ResetAttempts;
} TCPCI_RESET_BUDGET_ENTRY;

typedef struct _TCPCI_RESET_BUDGET_TABLE {
    TCPCI_RESET_BUDGET_ENTRY Entries[TCPCI_RESET_BUDGET_SLOTS];
} TCPCI_RESET_BUDGET_TABLE;

int TcpciValidateEt7304Id(TYPEC_U16 vendorId, TYPEC_U16 productId);

int TcpciHasValidAlerts(TYPEC_U16 rawAlert);
TYPEC_U16 TcpciAlertClearMask(TYPEC_U16 rawAlert);
TYPEC_U8 TcpciFaultClearMask(TYPEC_U8 rawFault);
TYPEC_U8 TcpciFaultUcmMask(TYPEC_U8 rawFault);
int TcpciFaultNeedsReinit(TYPEC_U8 rawFault);
TYPEC_SIZE TcpciDecodeAlertTypes(
    TYPEC_U16 rawAlert,
    TCPCI_ALERT_KIND *outAlerts,
    TYPEC_SIZE maxAlerts);

TYPEC_U8 TcpciPatchPowerStatus(
    TYPEC_U8 rawPowerStatus,
    int vbusSwitchAvailable,
    int vbusSourcing);

TCPCI_CMD_ACTION TcpciClassifyCommand(TYPEC_U8 command, int vbusSwitchAvailable);

TCPCI_VBUS_EXEC_RESULT TcpciExecuteVbusCommand(
    TYPEC_U8 command,
    int vbusSwitchAvailable,
    const TCPCI_VBUS_OPS *ops,
    void *ctx);

int TcpciValidateI2cReadLength(TYPEC_U32 length, TYPEC_U32 bufferSize);
int TcpciValidateI2cWriteLength(TYPEC_U32 length, TYPEC_U32 bufferSize);
int TcpciValidateTransmitByteCount(TYPEC_U8 transmitByteCount, TYPEC_SIZE bufferStructSize);
int TcpciValidateAsyncReadCompletion(
    TYPEC_SIZE bytesTransferred,
    TYPEC_SIZE bufferSize,
    TYPEC_SIZE *outReadLength);

int TcpciIsTeardownStatus(TYPEC_I32 status);
int TcpciShouldRetryI2cStatus(TYPEC_I32 status, TYPEC_U32 attemptIndex);

void TcpciRecoveryInit(TCPCI_I2C_RECOVERY_STATE *state);
void TcpciRecoveryRecordSuccess(TCPCI_I2C_RECOVERY_STATE *state);
TCPCI_RECOVERY_ACTION TcpciRecoveryRecordFailure(
    TCPCI_I2C_RECOVERY_STATE *state,
    TYPEC_I32 status,
    int hasResetInterface,
    int inIsrContext);

void TcpciResetBudgetInit(TCPCI_RESET_BUDGET_TABLE *table);
TYPEC_U8 TcpciResetBudgetLoad(
    const TCPCI_RESET_BUDGET_TABLE *table,
    TYPEC_U32 keyLo,
    TYPEC_U32 keyHi);
void TcpciResetBudgetStore(
    TCPCI_RESET_BUDGET_TABLE *table,
    TYPEC_U32 keyLo,
    TYPEC_U32 keyHi,
    TYPEC_U8 resetAttempts);

#ifdef __cplusplus
}
#endif

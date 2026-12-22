/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <wdf.h>
#include <spbcx.h>
#include "sunxi_common.h"

typedef struct {
    ULONG MaxBusHz;
    ULONG RegisterLength;
} TWI_VARIANT;

typedef struct {
    USHORT Address;
    ULONG BusHz;
} TWI_TARGET;

typedef struct {
    SUNXI_MMIO Registers;
    const TWI_VARIANT *Variant;
    ULONG NominalBusHz;
    ULONG InputClockHz;
    ULONG NominalCcr;
    ULONG ControlBase;
    BOOLEAN FirmwareCaptured;
    WDFINTERRUPT Interrupt;
    KEVENT InterruptEvent;
    WDFWORKITEM WorkItem;
    SPBREQUEST Request;
    TWI_TARGET Target;
    ULONG TransferCount;
} TWI_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TWI_DEVICE, TwiGetDevice)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TWI_TARGET, TwiGetTarget)

EVT_WDF_INTERRUPT_ISR TwiInterrupt;
NTSTATUS TwiEnable(_Inout_ TWI_DEVICE *Device, BOOLEAN CaptureFirmware);
VOID TwiDisable(_In_ TWI_DEVICE *Device);
NTSTATUS TwiCalculateCcr(ULONG InputHz, ULONG BusHz, ULONG *Ccr);
NTSTATUS TwiSetSpeed(_In_ TWI_DEVICE *Device, ULONG BusHz);
NTSTATUS TwiEnsureIdle(_In_ TWI_DEVICE *Device);
NTSTATUS TwiBegin(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request,
    USHORT Address, BOOLEAN Read, BOOLEAN Repeated, ULONGLONG Deadline);
NTSTATUS TwiWriteByte(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request,
    UCHAR Value, ULONGLONG Deadline);
NTSTATUS TwiReadByte(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request,
    _Out_ PUCHAR Value, BOOLEAN Last, ULONGLONG Deadline);
NTSTATUS TwiFinish(_In_ TWI_DEVICE *Device, NTSTATUS TransferStatus);

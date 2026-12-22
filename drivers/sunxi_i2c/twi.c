/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "twi.h"

// Legacy byte engine, confirmed in the BSP and SunxiTwiDxe.
enum {
    TwiData = 0x08,
    TwiControl = 0x0c,
    TwiStatus = 0x10,
    TwiClock = 0x14,
    TwiReset = 0x18,
    TwiFeatures = 0x1c,
    TwiLines = 0x20,
    TwiDriverControl = 0x200,
    DriverFifoEnable = 0x01,
    ControlCountMode = 0x01,
    ControlAck = 0x04,
    ControlFlag = 0x08,
    ControlStop = 0x10,
    ControlStart = 0x20,
    ControlEnable = 0x40,
    ControlInterrupt = 0x80,
    LineSdaOverride = 0x01,
    LineSdaHigh = 0x02,
    LineSclOverride = 0x04,
    LineSclHigh = 0x08,
    LineSdaInput = 0x10,
    LineSclInput = 0x20,
    StatusStart = 0x08,
    StatusRestart = 0x10,
    StatusWriteAddressAck = 0x18,
    StatusWriteAddressNack = 0x20,
    StatusWriteAck = 0x28,
    StatusWriteNack = 0x30,
    StatusArbitrationLost = 0x38,
    StatusReadAddressAck = 0x40,
    StatusReadAddressNack = 0x48,
    StatusReadAck = 0x50,
    StatusReadNack = 0x58,
    StatusIdle = 0xf8,
    ClockDivisorMask = 0x7f
};

static
ULONG
ReadRegister(_In_ const TWI_DEVICE *Device, ULONG Offset)
{
    // PrepareHardware bounds-checks the mapping against the last register.
    return READ_REGISTER_ULONG((PULONG)(Device->Registers.Base + Offset));
}

static
VOID
WriteRegister(_In_ const TWI_DEVICE *Device, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((PULONG)(Device->Registers.Base + Offset), Value);
}

BOOLEAN
TwiInterrupt(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageId)
{
    TWI_DEVICE *device = TwiGetDevice(WdfInterruptGetDevice(Interrupt));
    ULONG control = ReadRegister(device, TwiControl);

    UNREFERENCED_PARAMETER(MessageId);
    if ((control & (ControlInterrupt | ControlFlag)) != (ControlInterrupt | ControlFlag)) {
        return FALSE;
    }

    // Mask the level interrupt without releasing the completed byte's INT_FLAG.
    // This is a passive KMDF interrupt, so signalling the event is permitted here.
    WriteRegister(device, TwiControl, control & ~(ControlInterrupt | ControlFlag));
    KeSetEvent(&device->InterruptEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

NTSTATUS
TwiEnable(_Inout_ TWI_DEVICE *Device, BOOLEAN CaptureFirmware)
{
    if ((ReadRegister(Device, TwiDriverControl) & DriverFifoEnable) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (CaptureFirmware) {
        Device->ControlBase = ControlEnable |
            (ReadRegister(Device, TwiControl) & ControlCountMode);
    }

    WriteRegister(Device, TwiReset, 1);
    if (!NT_SUCCESS(SunxiPoll32(&Device->Registers, TwiReset, 1, 0, 100))) {
        return STATUS_IO_TIMEOUT;
    }
    WriteRegister(Device, TwiClock, Device->NominalCcr);
    WriteRegister(Device, TwiFeatures, 0);
    WriteRegister(Device, TwiControl, Device->ControlBase | ControlFlag);
    return STATUS_SUCCESS;
}

VOID
TwiDisable(_In_ TWI_DEVICE *Device)
{
    WriteRegister(Device, TwiControl, Device->ControlBase | ControlFlag);
    WriteRegister(Device, TwiClock, Device->NominalCcr);
}

NTSTATUS
TwiSetSpeed(_In_ TWI_DEVICE *Device, ULONG BusHz)
{
    ULONG ccr;
    NTSTATUS status = TwiCalculateCcr(Device->InputClockHz, min(BusHz, Device->NominalBusHz), &ccr);
    if (NT_SUCCESS(status)) WriteRegister(Device, TwiClock, ccr);
    return status;
}

static
NTSTATUS
TwiRecover(_In_ TWI_DEVICE *Device)
{
    ULONG release = LineSdaHigh | LineSclHigh;
    NTSTATUS status = STATUS_SUCCESS;

    // Pull SCL low through its override and hand it back to the idle
    // engine for the high phase. Leave SDA released during the pulses.
    for (ULONG pulse = 0; pulse < 9; ++pulse) {
        if ((ReadRegister(Device, TwiLines) & LineSdaInput) != 0) {
            break;
        }
        WriteRegister(Device, TwiLines, LineSclOverride | LineSdaHigh);
        KeStallExecutionProcessor(5);
        WriteRegister(Device, TwiLines, release);
        status = SunxiPoll32(&Device->Registers, TwiLines, LineSclInput, LineSclInput, 50);
        if (!NT_SUCCESS(status)) {
            goto releaseLines;
        }
        KeStallExecutionProcessor(5);
    }

    // Release SDA only after SCL is high to emit a STOP.
    WriteRegister(Device, TwiLines, LineSclOverride | LineSdaOverride);
    KeStallExecutionProcessor(5);
    WriteRegister(Device, TwiLines, LineSdaOverride | LineSclHigh);
    status = SunxiPoll32(&Device->Registers, TwiLines, LineSclInput, LineSclInput, 50);
    if (NT_SUCCESS(status)) {
        KeStallExecutionProcessor(5);
        WriteRegister(Device, TwiLines, release);
        KeStallExecutionProcessor(5);
        status = SunxiPoll32(&Device->Registers, TwiLines, LineSdaInput, LineSdaInput, 50);
    }

releaseLines:
    WriteRegister(Device, TwiLines, release);
    return NT_SUCCESS(status) ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
}

NTSTATUS
TwiEnsureIdle(_In_ TWI_DEVICE *Device)
{
    ULONG lines = ReadRegister(Device, TwiLines);
    if ((ReadRegister(Device, TwiStatus) & 0xff) != StatusIdle || (lines & LineSclInput) == 0) {
        return STATUS_DEVICE_BUSY;
    }
    if ((lines & LineSdaInput) == 0) {
        NTSTATUS status = TwiRecover(Device);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static
NTSTATUS
TwiStep(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request, ULONG Command,
    BOOLEAN ClearFlag, ULONG Expected, ULONGLONG Deadline)
{
    LARGE_INTEGER timeout;
    ULONGLONG now = KeQueryInterruptTime();
    ULONG state;
    NTSTATUS status;

    if (WdfRequestIsCanceled((WDFREQUEST)Request)) {
        return STATUS_CANCELLED;
    }
    if (now >= Deadline) {
        return STATUS_IO_TIMEOUT;
    }
    timeout.QuadPart = -(LONGLONG)min(Deadline - now, 500000ULL);
    KeClearEvent(&Device->InterruptEvent);

    WdfInterruptAcquireLock(Device->Interrupt);
    ULONG control = Device->ControlBase | ControlInterrupt;
    if (Command == ControlStart) {
        WriteRegister(Device, TwiControl, control | ControlStart);
        if (ClearFlag) {
            WriteRegister(Device, TwiControl, control | ControlFlag);
        }
    } else {
        WriteRegister(Device, TwiControl, control | ControlFlag | Command);
    }
    WdfInterruptReleaseLock(Device->Interrupt);

    status = KeWaitForSingleObject(&Device->InterruptEvent, Executive, KernelMode, FALSE, &timeout);
    if (status != STATUS_SUCCESS) {
        return STATUS_IO_TIMEOUT;
    }

    state = ReadRegister(Device, TwiStatus) & 0xff;
    if (state == Expected) {
        return STATUS_SUCCESS;
    }
    if (state == StatusArbitrationLost) {
        return STATUS_RETRY;
    }
    if (state == StatusWriteAddressNack || state == StatusReadAddressNack) {
        return STATUS_NO_SUCH_DEVICE;
    }
    return state == StatusWriteNack ? STATUS_DEVICE_DATA_ERROR : STATUS_IO_DEVICE_ERROR;
}

NTSTATUS
TwiBegin(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request,
    USHORT Address, BOOLEAN Read, BOOLEAN Repeated, ULONGLONG Deadline)
{
    NTSTATUS status = TwiStep(Device, Request, ControlStart, Repeated,
        Repeated ? StatusRestart : StatusStart, Deadline);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WriteRegister(Device, TwiData, ((ULONG)Address << 1) | (Read ? 1UL : 0UL));
    return TwiStep(Device, Request, 0, TRUE,
        Read ? StatusReadAddressAck : StatusWriteAddressAck, Deadline);
}

NTSTATUS
TwiWriteByte(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request, UCHAR Value, ULONGLONG Deadline)
{
    WriteRegister(Device, TwiData, Value);
    return TwiStep(Device, Request, 0, TRUE, StatusWriteAck, Deadline);
}

NTSTATUS
TwiReadByte(_In_ TWI_DEVICE *Device, _In_ SPBREQUEST Request,
    _Out_ PUCHAR Value, BOOLEAN Last, ULONGLONG Deadline)
{
    NTSTATUS status = TwiStep(Device, Request, Last ? 0 : ControlAck, TRUE,
        Last ? StatusReadNack : StatusReadAck, Deadline);
    *Value = NT_SUCCESS(status) ? (UCHAR)ReadRegister(Device, TwiData) : 0;
    return status;
}

NTSTATUS
TwiFinish(_In_ TWI_DEVICE *Device, NTSTATUS TransferStatus)
{
    NTSTATUS status;

    WdfInterruptAcquireLock(Device->Interrupt);
    if (TransferStatus == STATUS_RETRY) {
        // Arbitration was lost. Release our state without issuing a STOP on
        // the bus another master now owns.
        WriteRegister(Device, TwiControl, Device->ControlBase | ControlFlag);
        WdfInterruptReleaseLock(Device->Interrupt);
        return TransferStatus;
    }
    WriteRegister(Device, TwiControl, Device->ControlBase | ControlStop);
    WriteRegister(Device, TwiControl, Device->ControlBase | ControlFlag);
    WdfInterruptReleaseLock(Device->Interrupt);

    status = SunxiPoll32(&Device->Registers, TwiControl, ControlStop, 0, 1000);
    if (NT_SUCCESS(status)) {
        status = SunxiPoll32(&Device->Registers, TwiStatus, 0xff, StatusIdle, 1000);
    }
    if (!NT_SUCCESS(status)) {
        NTSTATUS resetStatus = TwiEnable(Device, FALSE);
        if (!NT_SUCCESS(resetStatus)) {
            return resetStatus;
        }
        return NT_SUCCESS(TransferStatus) ? STATUS_IO_TIMEOUT : TransferStatus;
    }
    return TransferStatus;
}

// Legacy v101: SCL = input / (10 * (M+1) * 2^N).
NTSTATUS
TwiCalculateCcr(ULONG InputHz, ULONG BusHz, ULONG *Ccr)
{
    ULONG best = MAXULONG;
    ULONG bits = 0;
    if (!InputHz || BusHz < 100000 || BusHz > 400000) return STATUS_INVALID_PARAMETER;
    for (ULONG n = 0; n <= 7; n++) {
        for (ULONG m = 0; m <= 15; m++) {
            ULONG divisor = (10 * (m + 1)) << n;
            if (divisor < best && (ULONGLONG)BusHz * divisor >= InputHz) {
                best = divisor;
                bits = (m << 3) | n;
            }
        }
    }
    if (best == MAXULONG) return STATUS_NOT_SUPPORTED;
    // 50% duty through standard mode, 40% in fast mode, 30% at 400 kHz.
    if ((ULONGLONG)400000 * best <= InputHz) bits |= 1u << 8;
    else if ((ULONGLONG)100000 * best < InputHz) bits |= 1u << 7;
    *Ccr = bits;
    return STATUS_SUCCESS;
}

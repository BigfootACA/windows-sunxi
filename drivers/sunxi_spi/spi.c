/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "spi.h"

enum { Global=4, Transfer=8, Enable=0x10, Status=0x14, Fifo=0x18,
    Counts=0x1c, Burst=0x30, TxCount=0x34, Single=0x38, Tx=0x200, Rx=0x300 };
#define DONE (1u << 12)
#define ERRORS 0xf00u   /* TX/RX underrun and overflow */
#define IRQ_MASK (DONE | ERRORS)
#define XCH (1u << 31)
#define SOFT_RESET (1u << 31)
#define FIFO_CLEAR 0x80008000u
#define FIFO_TRIGGERS 0x00200001u
#define FIFO_COUNTS 0x00ff00ffu
#define FIFO_BYTES 64u
#define WAIT_SLICE 100000ull    /* 10 ms in interrupt time units */
#define BURST_TIMEOUT 1000000ull
#define REQUEST_TIMEOUT 100000000ull

static ULONG Read(SPI_DEVICE *s, ULONG o) { return READ_REGISTER_ULONG((PULONG)(s->Registers.Base+o)); }
static VOID Write(SPI_DEVICE *s, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((PULONG)(s->Registers.Base+o),v); }

static ULONGLONG Now(void)
{
    ULONGLONG counter;
    return KeQueryInterruptTimePrecise(&counter);
}

/* A733 v0.91 PDF pp. 1430-1431, 1435-1436, 1450. The normal SPI SCLK
 * equals the fixed module rate supplied by firmware. No legacy CCR at
 * 0x24 is defined for this handoff. BA_CCR is for bit-aligned transfers. */
NTSTATUS SpiConfigureTarget(const SPI_DEVICE *s, SPI_TARGET *target, ULONG speed, UCHAR bits,
                            UCHAR phase, UCHAR polarity, USHORT select, BOOLEAN high)
{
    if (speed != s->Clock || speed < SPI_MIN_CLOCK || speed > SPI_MAX_CLOCK ||
        bits != 8 || phase > 1 || polarity > 1 || select > 3 || !(s->Mask & (1u << select)))
        return STATUS_NOT_SUPPORTED;
    target->High = high;
    target->Tcr = ((ULONG)select << 4) | 0x40u | (high ? 0u : 4u) | ((ULONG)polarity << 1) | phase;
    if (speed <= 24000000u) target->Tcr |= 1u << 13;     /* normal sample */
    else if (speed > 48000000u) target->Tcr |= 1u << 11; /* delayed sample */
    return STATUS_SUCCESS;
}

static ULONG SelectValue(const SPI_DEVICE *s, BOOLEAN selected)
{
    return s->Target.Tcr | ((selected == s->Target.High) ? 0x80u : 0u);
}

/* Interrupts not yet enabled, or the passive interrupt lock held. Do not
 * change SS_LEVEL during XCH. Only SRST can abort an unfinished exchange. */
static NTSTATUS ResetController(SPI_DEVICE *s)
{
    NTSTATUS status;
    s->Fault = TRUE;
    Write(s, Enable, 0);
    Write(s, Global, Read(s, Global) | SOFT_RESET);
    status = SunxiPoll32(&s->Registers, Global, SOFT_RESET, 0, 1000);
    if (!NT_SUCCESS(status)) return status;
    if (Read(s, Transfer) & XCH) return STATUS_DEVICE_BUSY;
    Write(s, Enable, 0);
    Write(s, Fifo, FIFO_CLEAR | FIFO_TRIGGERS);
    status = SunxiPoll32(&s->Registers, Fifo, FIFO_CLEAR, 0, 1000);
    if (!NT_SUCCESS(status)) return status;
    if (Read(s, Counts) & FIFO_COUNTS) return STATUS_DEVICE_DATA_ERROR;
    Write(s, Status, IRQ_MASK);
    KeClearEvent(&s->InterruptEvent);
    InterlockedExchange(&s->Pending, 0);
    if (s->Target.Tcr) Write(s, Transfer, SelectValue(s, FALSE));
    Write(s, Global, 0x83u); /* pause on RX full, old sample mode, master, enable */
    s->Fault = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS SpiPower(SPI_DEVICE *s, BOOLEAN on)
{
    NTSTATUS status = STATUS_SUCCESS;
    InterlockedExchange(&s->Online, 0);
    if (!s->Registers.Base) return STATUS_DEVICE_NOT_READY;
    if (on) {
        status = ResetController(s);
        if (NT_SUCCESS(status)) InterlockedExchange(&s->Online, 1);
    } else {
        WdfInterruptAcquireLock(s->Interrupt);
        Write(s, Enable, 0);
        if (Read(s, Transfer) & XCH) status = ResetController(s);
        if (NT_SUCCESS(status)) {
            if (s->Target.Tcr) Write(s, Transfer, SelectValue(s, FALSE));
            Write(s, Global, Read(s, Global) & ~1u);
        }
        Write(s, Status, IRQ_MASK);
        KeClearEvent(&s->InterruptEvent);
        InterlockedExchange(&s->Pending, 0);
        WdfInterruptReleaseLock(s->Interrupt);
    }
    return status;
}

BOOLEAN SpiInterrupt(WDFINTERRUPT interrupt, ULONG message)
{
    SPI_DEVICE *s = SpiGetDevice(WdfInterruptGetDevice(interrupt));
    UNREFERENCED_PARAMETER(message);
    if (!s->Registers.Base) return FALSE;
    ULONG bits = Read(s, Status) & Read(s, Enable) & IRQ_MASK;
    if (!bits) return FALSE;
    Write(s, Enable, 0);
    Write(s, Status, bits);
    InterlockedOr(&s->Pending, (LONG)bits);
    KeSetEvent(&s->InterruptEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

static NTSTATUS CheckRequest(SPI_DEVICE *s, ULONGLONG deadline)
{
    if (!InterlockedCompareExchange(&s->Online, 0, 0)) return STATUS_DEVICE_NOT_READY;
    if (WdfRequestIsCanceled((WDFREQUEST)s->Request)) return STATUS_CANCELLED;
    return Now() >= deadline ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
}

static NTSTATUS Exchange(SPI_DEVICE *s, UCHAR *data, ULONG count, ULONGLONG deadline)
{
    NTSTATUS status = CheckRequest(s, deadline);
    if (!NT_SUCCESS(status)) return status;
    if (!count || count > FIFO_BYTES) return STATUS_INVALID_PARAMETER;
    WdfInterruptAcquireLock(s->Interrupt);
    if ((Read(s, Transfer) & XCH) || (Read(s, Counts) & FIFO_COUNTS)) {
        WdfInterruptReleaseLock(s->Interrupt);
        return STATUS_DEVICE_DATA_ERROR;
    }
    Write(s, Status, IRQ_MASK);
    KeClearEvent(&s->InterruptEvent);
    InterlockedExchange(&s->Pending, 0);
    Write(s, Burst, count);
    Write(s, TxCount, count);
    Write(s, Single, count);
    for (ULONG i = 0; i < count; ++i) WRITE_REGISTER_UCHAR(s->Registers.Base + Tx, data[i]);
    Write(s, Enable, IRQ_MASK);
    Write(s, Transfer, SelectValue(s, TRUE) | XCH);
    WdfInterruptReleaseLock(s->Interrupt);

    ULONGLONG limit = Now() + BURST_TIMEOUT;
    if (limit > deadline) limit = deadline;
    for (;;) {
        LARGE_INTEGER delta;
        status = CheckRequest(s, limit);
        if (!NT_SUCCESS(status)) return status;
        ULONGLONG now = Now();
        if (now >= limit) return STATUS_IO_TIMEOUT;
        delta.QuadPart = -(LONGLONG)min(limit - now, WAIT_SLICE);
        status = KeWaitForSingleObject(&s->InterruptEvent, Executive, KernelMode, FALSE, &delta);
        if (status == STATUS_TIMEOUT) continue;
        if (status != STATUS_SUCCESS) return STATUS_IO_DEVICE_ERROR;
        break;
    }
    if (s->Pending != DONE || (Read(s, Status) & ERRORS)) return STATUS_DEVICE_DATA_ERROR;
    status = SunxiPoll32(&s->Registers, Transfer, XCH, 0, 100);
    if (!NT_SUCCESS(status)) return status;
    if ((Read(s, Counts) & FIFO_COUNTS) != count) return STATUS_DEVICE_DATA_ERROR;
    for (ULONG i = 0; i < count; ++i) data[i] = READ_REGISTER_UCHAR(s->Registers.Base + Rx);
    if ((Read(s, Counts) & FIFO_COUNTS) || (Read(s, Status) & ERRORS)) return STATUS_DEVICE_DATA_ERROR;
    return CheckRequest(s, deadline);
}

typedef struct {
    PMDL Mdl;
    SIZE_T Remaining;
    SIZE_T Offset;
} SPI_CURSOR;

static BOOLEAN LoadCursor(SPBREQUEST request, ULONG index, SPI_CURSOR *cursor)
{
    SPB_TRANSFER_DESCRIPTOR desc;
    SPB_TRANSFER_DESCRIPTOR_INIT(&desc);
    SpbRequestGetTransferParameters(request, index, &desc, &cursor->Mdl);
    cursor->Remaining = desc.TransferLength;
    cursor->Offset = 0;
    return desc.Direction == SpbTransferDirectionFromDevice;
}

static NTSTATUS CopyCursor(SPI_CURSOR *cursor, UCHAR *data, SIZE_T length, BOOLEAN toMdl)
{
    while (length) {
        if (!cursor->Mdl) return STATUS_INVALID_BUFFER_SIZE;
        SIZE_T size = MmGetMdlByteCount(cursor->Mdl);
        if (cursor->Offset == size) {
            cursor->Mdl = cursor->Mdl->Next;
            cursor->Offset = 0;
            continue;
        }
        SIZE_T n = min(length, size - cursor->Offset);
        PUCHAR bytes = MmGetSystemAddressForMdlSafe(cursor->Mdl, NormalPagePriority | MdlMappingNoExecute);
        if (!bytes) return STATUS_INSUFFICIENT_RESOURCES;
        if (toMdl) RtlCopyMemory(bytes + cursor->Offset, data, n);
        else RtlCopyMemory(data, bytes + cursor->Offset, n);
        cursor->Offset += n;
        cursor->Remaining -= n;
        data += n;
        length -= n;
    }
    return STATUS_SUCCESS;
}

/* Single-lane SPI shifts in both directions. FULL_DUPLEX clocks the longer
 * side, zero-pads a short write and counts only bytes in caller buffers.
 * A normal read keeps the established 0xff dummy pattern. */
static NTSTATUS TransferPair(SPI_DEVICE *s, ULONG index, ULONGLONG deadline, SIZE_T *completed)
{
    SPI_CURSOR tx = {0}, rx = {0};
    UCHAR data[FIFO_BYTES];
    if (LoadCursor(s->Request, index, &tx)) { rx = tx; tx.Remaining = 0; }
    if (s->Duplex) (void)LoadCursor(s->Request, 1, &rx);
    while (tx.Remaining || rx.Remaining) {
        SIZE_T send = min(tx.Remaining, FIFO_BYTES);
        SIZE_T receive = min(rx.Remaining, FIFO_BYTES);
        ULONG count = (ULONG)max(send, receive);
        RtlFillMemory(data, count, s->Duplex ? 0 : 0xff);
        NTSTATUS status = CopyCursor(&tx, data, send, FALSE);
        if (!NT_SUCCESS(status)) return status;
        status = Exchange(s, data, count, deadline);
        if (!NT_SUCCESS(status)) return status;
        status = CopyCursor(&rx, data, receive, TRUE);
        if (!NT_SUCCESS(status)) return status;
        *completed += send + receive;
    }
    return STATUS_SUCCESS;
}

VOID SpiWorkItem(WDFWORKITEM item)
{
    SPI_DEVICE *s = SpiGetDevice(WdfWorkItemGetParentObject(item));
    SPBREQUEST request = s->Request;
    SIZE_T completed = 0;
    ULONGLONG deadline = Now() + REQUEST_TIMEOUT;
    NTSTATUS status = SpiValidateRequest(request, s->TransferCount, s->Duplex);
    if (NT_SUCCESS(status)) status = CheckRequest(s, deadline);
    if (NT_SUCCESS(status)) {
        WdfInterruptAcquireLock(s->Interrupt);
        if (s->Fault || (Read(s, Transfer) & XCH) || (Read(s, Counts) & FIFO_COUNTS))
            status = ResetController(s);
        if (NT_SUCCESS(status)) {
            Write(s, Transfer, SelectValue(s, FALSE));
            Write(s, Transfer, SelectValue(s, TRUE));
        }
        WdfInterruptReleaseLock(s->Interrupt);
        if (NT_SUCCESS(status)) {
            ULONG pairs = s->Duplex ? 1u : s->TransferCount;
            for (ULONG i = 0; i < pairs && NT_SUCCESS(status); ++i)
                status = TransferPair(s, i, deadline, &completed);

            WdfInterruptAcquireLock(s->Interrupt);
            Write(s, Enable, 0);
            if (NT_SUCCESS(status)) Write(s, Transfer, SelectValue(s, FALSE));
            else (void)ResetController(s);
            WdfInterruptReleaseLock(s->Interrupt);
        }
    }
    s->Request = NULL;
    WdfRequestSetInformation((WDFREQUEST)request, completed);
    SpbRequestComplete(request, status);
}

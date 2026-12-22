/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "spi.h"

enum { Global=4, Transfer=8, Enable=0x10, Status=0x14, Fifo=0x18,
    Counts=0x1c, Burst=0x30, TxCount=0x34, Single=0x38, Tx=0x200, Rx=0x300 };
#define DONE (1u<<12)
#define ERRORS 0x700u
#define IRQ_MASK (DONE|ERRORS)
#define XCH (1u<<31)
#define FIFO_CLEAR 0x80008000u
static ULONG Read(SPI_DEVICE *s, ULONG o) { return READ_REGISTER_ULONG((PULONG)(s->Registers.Base+o)); }
static VOID Write(SPI_DEVICE *s, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((PULONG)(s->Registers.Base+o),v); }

NTSTATUS SpiPower(SPI_DEVICE *s, BOOLEAN on)
{
    Write(s, Enable, 0);
    if (!on) { Write(s, Global, Read(s, Global) & ~1u); return STATUS_SUCCESS; }
    if (Read(s, Transfer) & XCH) return STATUS_DEVICE_BUSY;
    Write(s, Status, IRQ_MASK);
    Write(s, Fifo, FIFO_CLEAR);
    NTSTATUS status = SunxiPoll32(&s->Registers,Fifo,FIFO_CLEAR,0,100);
    if (!NT_SUCCESS(status)) return status;
    Write(s, Global, (Read(s,Global) & ~0x18u) | 0x83);
    s->Fault = FALSE;
    return STATUS_SUCCESS;
}

BOOLEAN SpiInterrupt(WDFINTERRUPT interrupt, ULONG message)
{
    SPI_DEVICE *s = SpiGetDevice(WdfInterruptGetDevice(interrupt));
    UNREFERENCED_PARAMETER(message);
    ULONG bits = Read(s,Status) & Read(s,Enable) & IRQ_MASK;
    if (!bits) return FALSE;
    Write(s,Enable,0);
    Write(s,Status,bits);
    InterlockedOr(&s->Pending,(LONG)bits);
    KeSetEvent(&s->InterruptEvent,IO_NO_INCREMENT,FALSE);
    return TRUE;
}

static ULONG SelectValue(SPI_DEVICE *s, BOOLEAN selected)
{
    return s->Target.Tcr | ((selected == s->Target.High) ? 0x80u : 0);
}

static NTSTATUS Exchange(SPI_DEVICE *s, PUCHAR bytes, ULONG count, BOOLEAN read, ULONGLONG deadline)
{
    WdfInterruptAcquireLock(s->Interrupt);
    Write(s,Status,IRQ_MASK);
    KeClearEvent(&s->InterruptEvent);
    InterlockedExchange(&s->Pending,0);
    Write(s,Burst,count); Write(s,TxCount,count); Write(s,Single,count);
    for (ULONG i=0;i<count;++i) WRITE_REGISTER_UCHAR(s->Registers.Base+Tx,read ? 0xff : bytes[i]);
    Write(s,Enable,IRQ_MASK);
    Write(s,Transfer,SelectValue(s,TRUE)|XCH);
    WdfInterruptReleaseLock(s->Interrupt);
    ULONGLONG now=KeQueryInterruptTime();
    if (now>=deadline) return STATUS_IO_TIMEOUT;
    LARGE_INTEGER delta;
    delta.QuadPart=-(LONGLONG)min(deadline-now,1000000ull);
    NTSTATUS status=KeWaitForSingleObject(&s->InterruptEvent,Executive,KernelMode,FALSE,&delta);
    if (status!=STATUS_SUCCESS) return status==STATUS_TIMEOUT ? STATUS_IO_TIMEOUT : status;
    if (s->Pending!=DONE || (Read(s,Counts)&0xff)!=count) return STATUS_DEVICE_DATA_ERROR;
    for (ULONG i=0;i<count;++i) {
        UCHAR v=READ_REGISTER_UCHAR(s->Registers.Base+Rx);
        if(read) bytes[i]=v;
    }
    return STATUS_SUCCESS;
}

VOID SpiWorkItem(WDFWORKITEM item)
{
    SPI_DEVICE *s=SpiGetDevice(WdfWorkItemGetParentObject(item));
    SPBREQUEST request=s->Request;
    NTSTATUS status=SpiValidateRequest(request,s->TransferCount);
    SIZE_T completed=0;
    BOOLEAN started=FALSE;
    ULONGLONG deadline=KeQueryInterruptTime()+100000000ull;
    if (s->Fault) status=STATUS_DEVICE_NOT_READY;
    if (NT_SUCCESS(status)) {
        Write(s,Transfer,SelectValue(s,FALSE));
        Write(s,Transfer,SelectValue(s,TRUE));
        started=TRUE;
    }
    for (ULONG index=0; NT_SUCCESS(status) && index<s->TransferCount; ++index) {
        SPB_TRANSFER_DESCRIPTOR desc;
        PMDL mdl;
        SPB_TRANSFER_DESCRIPTOR_INIT(&desc);
        SpbRequestGetTransferParameters(request,index,&desc,&mdl);
        SIZE_T remaining=desc.TransferLength;
        for (;mdl && remaining && NT_SUCCESS(status);mdl=mdl->Next) {
            SIZE_T part=min(remaining,MmGetMdlByteCount(mdl));
            if (!part) continue;
            PUCHAR bytes=MmGetSystemAddressForMdlSafe(mdl,NormalPagePriority|MdlMappingNoExecute);
            if (!bytes) { status=STATUS_INSUFFICIENT_RESOURCES; break; }
            for (SIZE_T off=0;off<part && NT_SUCCESS(status);) {
                ULONG n=(ULONG)min(64,part-off);
                if (WdfRequestIsCanceled((WDFREQUEST)request)) { status=STATUS_CANCELLED; break; }
                status=Exchange(s,bytes+off,n,desc.Direction==SpbTransferDirectionFromDevice,deadline);
                if (NT_SUCCESS(status)) {off+=n;remaining-=n;completed+=n;}
            }
        }
    }
    if(started) {
        WdfInterruptAcquireLock(s->Interrupt);
        Write(s,Enable,0);
        Write(s,Transfer,SelectValue(s,FALSE));
        if(!NT_SUCCESS(status)) {
            Write(s,Global,Read(s,Global)&~1u);
            Write(s,Fifo,FIFO_CLEAR);
            s->Fault=TRUE;
        }
        WdfInterruptReleaseLock(s->Interrupt);
    }
    WdfRequestSetInformation((WDFREQUEST)request,completed);
    SpbRequestComplete(request,status);
}

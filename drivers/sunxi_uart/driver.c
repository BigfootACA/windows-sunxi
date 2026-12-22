/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include <sercx.h>
#include <ntddser.h>
#include <reshub.h>
#include "resources.h"
typedef struct {
    UART_RESOURCES Io;
    WDFINTERRUPT Irq;
    WDFSPINLOCK WaitLock;
    SERCX2PIORECEIVE Rx;
    SERCX2PIOTRANSMIT Tx;
    ULONG Armed, Pending, Baud, Line, Modem;
    BOOLEAN Online;
} UART;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(UART,Uart)
typedef struct { UART *U; } CHANNEL;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHANNEL,Channel)
static ULONG Get(UART *u,ULONG reg){return READ_REGISTER_ULONG(u->Io.Base+reg);}
static VOID Put(UART *u,ULONG reg,ULONG value){WRITE_REGISTER_ULONG(u->Io.Base+reg,value);}
static NTSTATUS Program(UART *u,ULONG baud,ULONG line,ULONG modem)
{
    ULONGLONG denom=(ULONGLONG)baud*16, div,desired,delta;
    if (!denom) return STATUS_INVALID_PARAMETER;
    div=(u->Io.Clock+denom/2)/denom;
    if (!div || div>65535) return STATUS_INVALID_PARAMETER;
    desired=div*denom;
    delta=desired>u->Io.Clock?desired-u->Io.Clock:u->Io.Clock-desired;
    if (delta*100>desired*3) return STATUS_INVALID_PARAMETER;
    if (Get(u,31)&1) return STATUS_DEVICE_BUSY;
    Put(u,3,line|0x80);
    if ((Get(u,3)&0xff)!=(line|0x80)) return STATUS_DEVICE_BUSY;
    Put(u,0,(ULONG)div&255);Put(u,1,(ULONG)div>>8);Put(u,3,line);
    if ((Get(u,3)&255)!=line) return STATUS_DEVICE_HARDWARE_ERROR;
    Put(u,4,modem);
    u->Baud=baud;u->Line=line;u->Modem=modem;
    return STATUS_SUCCESS;
}
static NTSTATUS SetControl(WDFDEVICE d,WDFREQUEST req,size_t out,size_t in,ULONG code)
{
    UART *u=Uart(d);VOID *p;ULONG baud,line,modem;NTSTATUS s;
    UNREFERENCED_PARAMETER(out);UNREFERENCED_PARAMETER(in);
    if (code!=IOCTL_SERIAL_SET_BAUD_RATE && code!=IOCTL_SERIAL_SET_LINE_CONTROL &&
        code!=IOCTL_SERIAL_SET_HANDFLOW) return STATUS_NOT_SUPPORTED;
    s=WdfRequestRetrieveInputBuffer(req,code==IOCTL_SERIAL_SET_BAUD_RATE?sizeof(SERIAL_BAUD_RATE):
        code==IOCTL_SERIAL_SET_LINE_CONTROL?sizeof(SERIAL_LINE_CONTROL):sizeof(SERIAL_HANDFLOW),&p,NULL);
    if (!NT_SUCCESS(s)) return s;
    WdfInterruptAcquireLock(u->Irq);
    baud=u->Baud;line=u->Line;modem=u->Modem;
    if (code==IOCTL_SERIAL_SET_BAUD_RATE) baud=((SERIAL_BAUD_RATE*)p)->BaudRate;
    else if (code==IOCTL_SERIAL_SET_LINE_CONTROL) {
        SERIAL_LINE_CONTROL *l=p;
        if (l->WordLength<5 || l->WordLength>8 || l->Parity>EVEN_PARITY ||
            l->StopBits>STOP_BITS_2 || (l->StopBits==STOP_BITS_1_5 && l->WordLength!=5) ||
            (l->StopBits==STOP_BITS_2 && l->WordLength==5)) s=STATUS_INVALID_PARAMETER;
        else line=(l->WordLength-5)|(l->StopBits?4:0)|(l->Parity?8:0)|(l->Parity==EVEN_PARITY?16:0);
    } else {
        SERIAL_HANDFLOW *f=p;
        if (!f->ControlHandShake && !f->FlowReplace) modem=0;
        else if (u->Io.Flow && f->ControlHandShake==SERIAL_CTS_HANDSHAKE &&
            f->FlowReplace==SERIAL_RTS_HANDSHAKE) modem=0x22;
        else s=STATUS_INVALID_PARAMETER;
    }
    if (NT_SUCCESS(s)) s=u->Online?Program(u,baud,line,modem):STATUS_DEVICE_NOT_READY;
    WdfInterruptReleaseLock(u->Irq);
    return s;
}
EVT_SERCX2_CONTROL Control;
NTSTATUS Control(WDFDEVICE d,WDFREQUEST req,size_t out,size_t in,ULONG code)
{
    NTSTATUS s=SetControl(d,req,out,in,code);
    WdfRequestComplete(req,s);
    return s;
}
EVT_SERCX2_APPLY_CONFIG Apply;
NTSTATUS Apply(WDFDEVICE d,PVOID params)
{
    PRH_QUERY_CONNECTION_PROPERTIES_OUTPUT_BUFFER properties=params;
    PNP_SERIAL_BUS_DESCRIPTOR h;
    UART *u=Uart(d);
    ULONG baud,line,flow,data,stop,parity;
    NTSTATUS status;
    const UCHAR *fields;
    if (!properties || properties->PropertiesLength<sizeof(h)+10) return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(&h,properties->ConnectionProperties,sizeof(h));
    if (h.SerialBusType!=3 || h.Tag!=0x8e || h.TypeDataLength<10 ||
        (ULONG)h.Length+3>properties->PropertiesLength ||
        (ULONG)h.Length+3<sizeof(h)+h.TypeDataLength) return STATUS_INVALID_PARAMETER;
    fields=properties->ConnectionProperties+sizeof(h);
    RtlCopyMemory(&baud,fields,4);
    parity=fields[8];flow=h.TypeSpecificFlags&3;stop=(h.TypeSpecificFlags>>2)&3;
    data=(h.TypeSpecificFlags>>4)&7;
    if ((h.TypeSpecificFlags&~0x7f) || data>3 || stop==0 || (stop==2 && data!=0) ||
        (stop==3 && data==0) || parity>2 || flow>1 || (flow && !u->Io.Flow))
        return STATUS_NOT_SUPPORTED;
    // ACPI encodes even parity as 1 and odd parity as 2.
    line=data|(stop>1?4:0)|(parity?8:0)|(parity==1?16:0);
    WdfInterruptAcquireLock(u->Irq);
    status=u->Online?Program(u,baud,line,flow?0x22:0):STATUS_DEVICE_NOT_READY;
    WdfInterruptReleaseLock(u->Irq);
    return status;
}
EVT_SERCX2_PURGE_FIFOS Purge;
VOID Purge(WDFDEVICE d,BOOLEAN rx,BOOLEAN tx)
{
    UART *u=Uart(d);
    WdfInterruptAcquireLock(u->Irq);
    if (u->Online) Put(u,2,1|(rx?2:0)|(tx?4:0));
    WdfInterruptReleaseLock(u->Irq);
}
EVT_SERCX2_PIO_TRANSMIT_WRITE_BUFFER Write;
ULONG Write(SERCX2PIOTRANSMIT h,PUCHAR buf,ULONG len)
{
    UART *u=Channel(h)->U;ULONG n=0;
    WdfInterruptAcquireLock(u->Irq);
    while (u->Online && n<len && n<u->Io.Depth && (Get(u,31)&2)) Put(u,0,buf[n++]);
    WdfInterruptReleaseLock(u->Irq);return n;
}
EVT_SERCX2_PIO_RECEIVE_READ_BUFFER Read;
ULONG Read(SERCX2PIORECEIVE h,PUCHAR buf,ULONG len)
{
    UART *u=Channel(h)->U;ULONG n=0;
    RtlZeroMemory(buf,len);
    WdfInterruptAcquireLock(u->Irq);
    while (u->Online && n<len && n<u->Io.Depth && (Get(u,31)&8)) buf[n++]=(UCHAR)Get(u,0);
    WdfInterruptReleaseLock(u->Irq);return n;
}
static BOOLEAN Arm(UART *u,ULONG bit,BOOLEAN enable)
{
    BOOLEAN old;
    WdfInterruptAcquireLock(u->Irq);
    old=((u->Armed|u->Pending)&bit)!=0;
    if (enable) u->Armed|=bit;
    else {u->Armed&=~bit;u->Pending&=~bit;}
    if (u->Online) Put(u,1,u->Armed);
    WdfInterruptReleaseLock(u->Irq);return old;
}
EVT_SERCX2_PIO_TRANSMIT_ENABLE_READY_NOTIFICATION TxEnable;
EVT_SERCX2_PIO_RECEIVE_ENABLE_READY_NOTIFICATION RxEnable;
EVT_SERCX2_PIO_TRANSMIT_CANCEL_READY_NOTIFICATION TxCancel;
EVT_SERCX2_PIO_RECEIVE_CANCEL_READY_NOTIFICATION RxCancel;
VOID TxEnable(SERCX2PIOTRANSMIT h){(void)Arm(Channel(h)->U,2,TRUE);}
VOID RxEnable(SERCX2PIORECEIVE h){(void)Arm(Channel(h)->U,1,TRUE);}
BOOLEAN TxCancel(SERCX2PIOTRANSMIT h){return Arm(Channel(h)->U,2,FALSE);}
BOOLEAN RxCancel(SERCX2PIORECEIVE h){return Arm(Channel(h)->U,1,FALSE);}
EVT_SERCX2_SET_WAIT_MASK SetWait;
VOID SetWait(WDFDEVICE d,WDFREQUEST request,ULONG mask)
{
    UART *u=Uart(d);
    NTSTATUS s=STATUS_SUCCESS;
    WdfSpinLockAcquire(u->WaitLock);
    WdfInterruptAcquireLock(u->Irq);
    if (mask && (mask!=SERIAL_EV_CTS || !u->Io.Flow)) s=STATUS_INVALID_PARAMETER;
    else {
        u->Pending&=~8u;u->Armed&=~8u;
        if (u->Online) {
            (void)Get(u,6);
            if (mask) u->Armed|=8;
            Put(u,1,u->Armed);
        }
    }
    WdfInterruptReleaseLock(u->Irq);
    WdfSpinLockRelease(u->WaitLock);
    WdfRequestComplete(request,s);
}
EVT_WDF_INTERRUPT_ISR Isr;
BOOLEAN Isr(WDFINTERRUPT irq,ULONG msg)
{
    UART *u=Uart(WdfInterruptGetDevice(irq));ULONG id,bit;
    UNREFERENCED_PARAMETER(msg);
    if (!u->Online) return FALSE;
    id=Get(u,2)&15;
    if (id==7){(void)Get(u,31);return TRUE;}
    if (id==0 && (u->Armed&8)) {if (Get(u,6)&1) {u->Pending|=8;WdfInterruptQueueDpcForIsr(irq);}return TRUE;}
    bit=(id==4||id==12)?1:id==2?2:0;
    if (!(u->Armed&bit)) return FALSE;
    u->Armed&=~bit;Put(u,1,u->Armed);u->Pending|=bit;
    WdfInterruptQueueDpcForIsr(irq);return TRUE;
}
EVT_WDF_INTERRUPT_DPC Dpc;
VOID Dpc(WDFINTERRUPT irq,WDFOBJECT obj)
{
    UART *u=Uart(WdfInterruptGetDevice(irq));ULONG bits;
    UNREFERENCED_PARAMETER(obj);
    WdfSpinLockAcquire(u->WaitLock);
    WdfInterruptAcquireLock(irq);bits=u->Pending;u->Pending=0;WdfInterruptReleaseLock(irq);
    if (bits&8) SerCx2CompleteWait(WdfInterruptGetDevice(irq),SERIAL_EV_CTS);
    WdfSpinLockRelease(u->WaitLock);
    if (bits&1) SerCx2PioReceiveReady(u->Rx);
    if (bits&2) SerCx2PioTransmitReady(u->Tx);
}
EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE d,WDFCMRESLIST r,WDFCMRESLIST t){return UartPrepareResources(d,r,t,&Uart(d)->Io);}
EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
NTSTATUS Release(WDFDEVICE d,WDFCMRESLIST t){UART *u=Uart(d);UNREFERENCED_PARAMETER(t);if(u->Io.Base){MmUnmapIoSpace(u->Io.Base,u->Io.Length);u->Io.Base=NULL;}return STATUS_SUCCESS;}
EVT_WDF_DEVICE_D0_ENTRY Enter;
NTSTATUS Enter(WDFDEVICE d,WDF_POWER_DEVICE_STATE prev){
    UART *u=Uart(d);NTSTATUS s;UNREFERENCED_PARAMETER(prev);
    s=Program(u,u->Baud?u->Baud:115200,u->Baud?u->Line:3,u->Modem);
    if (NT_SUCCESS(s)){Put(u,1,0);Put(u,2,7);u->Online=TRUE;}return s;}
EVT_WDF_DEVICE_D0_EXIT Leave;
NTSTATUS Leave(WDFDEVICE d,WDF_POWER_DEVICE_STATE next){
    UART *u=Uart(d);UNREFERENCED_PARAMETER(next);Put(u,1,0);u->Online=FALSE;u->Pending=u->Armed=0;return STATUS_SUCCESS;}
EVT_WDF_DRIVER_DEVICE_ADD Add;
NTSTATUS Add(WDFDRIVER driver,PWDFDEVICE_INIT init){
    WDFDEVICE d;UART *u;NTSTATUS s;WDF_OBJECT_ATTRIBUTES a;WDF_INTERRUPT_CONFIG irq;
    WDF_PNPPOWER_EVENT_CALLBACKS p;SERCX2_CONFIG cfg;SERCX2_PIO_RECEIVE_CONFIG rx;SERCX2_PIO_TRANSMIT_CONFIG tx;
    UNREFERENCED_PARAMETER(driver);
    s=SerCx2InitializeDeviceInit(init);if(!NT_SUCCESS(s))return s;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&p);p.EvtDevicePrepareHardware=Prepare;p.EvtDeviceReleaseHardware=Release;
    p.EvtDeviceD0Entry=Enter;p.EvtDeviceD0Exit=Leave;WdfDeviceInitSetPnpPowerEventCallbacks(init,&p);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,UART);s=WdfDeviceCreate(&init,&a,&d);if(!NT_SUCCESS(s))return s;
    u=Uart(d);SERCX2_CONFIG_INIT(&cfg,Apply,Control,Purge);cfg.EvtSerCx2SetWaitMask=SetWait;s=SerCx2InitializeDevice(d,&cfg);if(!NT_SUCCESS(s))return s;
    {
        // Runtime D3 while no handle is open (SerCx2 holds the device in D0 for
        // an open file). Enter() reprograms the line from Baud/Line/Modem, so
        // nothing is lost if sunxi_pep gates the bus clock in Dx.
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle,IdleCannotWakeFromS0);
        idle.IdleTimeoutType=SystemManagedIdleTimeoutWithHint; /* PoFx registration: PEP sees Dx */
        idle.IdleTimeout=2000;idle.UserControlOfIdleSettings=IdleDoNotAllowUserControl;
        s=WdfDeviceAssignS0IdleSettings(d,&idle);if(!NT_SUCCESS(s))return s;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=d;s=WdfSpinLockCreate(&a,&u->WaitLock);if(!NT_SUCCESS(s))return s;
    WDF_INTERRUPT_CONFIG_INIT(&irq,Isr,Dpc);s=WdfInterruptCreate(d,&irq,WDF_NO_OBJECT_ATTRIBUTES,&u->Irq);if(!NT_SUCCESS(s))return s;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,CHANNEL);SERCX2_PIO_RECEIVE_CONFIG_INIT(&rx,Read,RxEnable,RxCancel);
    s=SerCx2PioReceiveCreate(d,&rx,&a,&u->Rx);if(!NT_SUCCESS(s))return s;
    Channel(u->Rx)->U=u;SERCX2_PIO_TRANSMIT_CONFIG_INIT(&tx,Write,TxEnable,TxCancel);
    s=SerCx2PioTransmitCreate(d,&tx,&a,&u->Tx);if(NT_SUCCESS(s))Channel(u->Tx)->U=u;return s;
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT o,PUNICODE_STRING path){WDF_DRIVER_CONFIG c;WDF_DRIVER_CONFIG_INIT(&c,Add);return WdfDriverCreate(o,path,WDF_NO_OBJECT_ATTRIBUTES,&c,WDF_NO_HANDLE);}

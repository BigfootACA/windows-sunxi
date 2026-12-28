/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include <irclass_ioctl.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ir_decode.h"
#include "ir_tx.h"
#include "sunxi_ir_tx.h"

C_ASSERT(FIELD_OFFSET(IR_TRANSMIT_CHUNK,Data) == 24);
C_ASSERT(sizeof(IR_SEGMENT) == 8);

enum {
    TxGlr=0x00, TxMcr=0x04, TxCr=0x08, TxIdcH=0x0c, TxIdcL=0x10,
    TxIcrH=0x14, TxIcrL=0x18, TxInt=0x24, TxAvailable=0x28,
    TxStatus=0x2c, TxThreshold=0x30, TxFifo=0x80
};

typedef struct {
    PUCHAR Base;
    IR_TX_PACKET Packet;
    IR_SEGMENT Runs[IR_TX_MAX_RUNS];
    UCHAR Snapshot[IR_TX_MAX_DIRECT];
} IR_TX_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IR_TX_DEVICE,IrTxDev)

static ULONG ReadReg(IR_TX_DEVICE *d, ULONG off)
{
    return READ_REGISTER_ULONG((PULONG)(d->Base + off)) & 0xffu;
}

static VOID WriteReg(IR_TX_DEVICE *d, ULONG off, ULONG v)
{
    WRITE_REGISTER_ULONG((PULONG)(d->Base + off),v);
}

static VOID Stop(IR_TX_DEVICE *d)
{
    WriteReg(d,TxInt,0);
    WriteReg(d,TxGlr,0);
    WriteReg(d,TxStatus,3);
    (void)ReadReg(d,TxGlr);
}

static ULONG IdleCount(IR_TX_DEVICE *d)
{
    ULONG hi = ReadReg(d,TxIcrH);
    ULONG lo = ReadReg(d,TxIcrL);
    return hi == ReadReg(d,TxIcrH) ? (hi << 8) | lo : 0;
}

/* Sequential passive power-managed queue. The entire waveform fits in
 * one FIFO, with no scheduling-dependent refill gaps on the output. */
static NTSTATUS Send(IR_TX_DEVICE *d, WDFREQUEST request)
{
    IR_TX_PACKET *p = &d->Packet;
    if (!p->Length || p->Length > IR_TX_DEPTH) return STATUS_INVALID_BUFFER_SIZE;
    if (WdfRequestIsCanceled(request)) return STATUS_CANCELLED;
    Stop(d);
    WriteReg(d,TxMcr,p->Mcr);
    WriteReg(d,TxCr,p->Cr);
    WriteReg(d,TxIdcH,IR_TX_IDLE >> 8);
    WriteReg(d,TxIdcL,IR_TX_IDLE & 0xff);
    WriteReg(d,TxGlr,p->Glr | 2u);
    for (unsigned i = 0; i < 50 && (ReadReg(d,TxGlr) & 2u); ++i)
        KeStallExecutionProcessor(1);
    if (ReadReg(d,TxGlr) != p->Glr || ReadReg(d,TxAvailable) != IR_TX_DEPTH ||
        ReadReg(d,TxCr) != p->Cr || ReadReg(d,TxMcr) != p->Mcr) {
        Stop(d);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    WriteReg(d,TxStatus,3);
    /* BSP NCTT encoding is count minus one. Byte writes to the FIFO. */
    WriteReg(d,TxThreshold,p->Length - 1u);
    /* Confirm the idle threshold and the non-cyclic start threshold before
     * any FIFO byte can reach the emitter (A733 v0.91 PDF pp. 1934, 1938). */
    if (ReadReg(d,TxThreshold) != p->Length - 1u ||
        (ReadReg(d,TxIdcH) & 0xfu) != (IR_TX_IDLE >> 8) ||
        ReadReg(d,TxIdcL) != (IR_TX_IDLE & 0xffu)) {
        Stop(d);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (WdfRequestIsCanceled(request)) {
        Stop(d);
        return STATUS_CANCELLED;
    }
    for (ULONG i = 0; i < p->Length; ++i)
        WRITE_REGISTER_UCHAR(d->Base + TxFifo,p->Fifo[i]);

    ULONGLONG qpc;
    ULONGLONG earliest = KeQueryInterruptTimePrecise(&qpc) + 10ull * p->DurationUs;
    ULONGLONG deadline = earliest + 1000000ull;
    NTSTATUS status = STATUS_IO_TIMEOUT;
    for (;;) {
        ULONGLONG now = KeQueryInterruptTimePrecise(&qpc);
        if (WdfRequestIsCanceled(request)) {
            status = STATUS_CANCELLED;
            break;
        }
        if (now >= deadline) break;
        if (now >= earliest) {
            ULONG available = ReadReg(d,TxAvailable);
            ULONG state = ReadReg(d,TxStatus);
            /* STAR bit 0 is underrun in non-cyclic mode. It cannot
             * complete a request. Observe the idle counter as well. */
            if (IrTxIdle(available,state,IdleCount(d))) {
                status = STATUS_SUCCESS;
                break;
            }
        }
        LARGE_INTEGER pause;
        pause.QuadPart = now < earliest && earliest-now >= 50000 ? -50000LL : -10000LL;
        KeDelayExecutionThread(KernelMode,FALSE,&pause);
    }
    Stop(d);
    return status;
}

static NTSTATUS DecodeStatus(IR_TX_RESULT result)
{
    switch (result) {
    case IrTxOk: return STATUS_SUCCESS;
    case IrTxTooLong: return STATUS_INVALID_BUFFER_SIZE;
    case IrTxUnsupported: return STATUS_NOT_SUPPORTED;
    default: return STATUS_INVALID_PARAMETER;
    }
}

static NTSTATUS PreparePacket(IR_TX_DEVICE *d, WDFREQUEST request, ULONG code,
                              size_t inBytes, size_t outBytes)
{
    void *input = NULL;
    ULONG hz = 38000, duty = 333;
    uint32_t count = 0;
    const IR_SEGMENT *runs = d->Runs;
    NTSTATUS s = WdfRequestRetrieveInputBuffer(request,1,&input,NULL);
    if (!NT_SUCCESS(s)) return s;
    if (code == IOCTL_SUNXI_IR_TX_SEND_NEC) {
        const SUNXI_IR_TX_NEC_REQ *q = input;
        if (inBytes != sizeof(*q) || q->Reserved) return STATUS_INVALID_PARAMETER;
        count = SunxiIrEncodeNec(q->Address,q->Command,d->Runs,IR_TX_MAX_RUNS);
    } else if (code == IOCTL_SUNXI_IR_TX_SEND) {
        const SUNXI_IR_TX_REQ *q = input;
        if (inBytes < sizeof(*q) || q->SegmentCount > IR_TX_MAX_RUNS ||
            inBytes != sizeof(*q) + q->SegmentCount * sizeof(IR_SEGMENT))
            return STATUS_INVALID_PARAMETER;
        count = q->SegmentCount;
        hz = q->CarrierHz;
        duty = q->DutyPermille;
        runs = (const IR_SEGMENT *)(q + 1);
    } else {
        const IR_TRANSMIT_PARAMS *q = input;
        if (inBytes != sizeof(*q) || q->TransmitPortMask != 1 ||
            !outBytes || outBytes > sizeof(d->Snapshot)) return STATUS_INVALID_PARAMETER;
        if (q->Flags || q->PulseSize || q->CarrierPeriod < 17 || q->CarrierPeriod > 50)
            return STATUS_NOT_SUPPORTED;
        hz = (ULONG)((1000000u + q->CarrierPeriod / 2) / q->CarrierPeriod);
        PMDL mdl = NULL;
        s = WdfRequestRetrieveOutputWdmMdl(request,&mdl);
        if (!NT_SUCCESS(s)) return s;
        if (MmGetMdlByteCount(mdl) < outBytes) return STATUS_INVALID_BUFFER_SIZE;
        void *data = MmGetSystemAddressForMdlSafe(mdl,NormalPagePriority | MdlMappingNoExecute);
        if (!data) return STATUS_INSUFFICIENT_RESOURCES;
        /* METHOD_IN_DIRECT pages remain caller-writable. Parse a snapshot. */
        RtlCopyMemory(d->Snapshot,data,outBytes);
        s = DecodeStatus(IrTxDecodeChunks(d->Snapshot,outBytes,d->Runs,&count));
        if (!NT_SUCCESS(s)) return s;
    }
    return DecodeStatus(IrTxEncode(hz,duty,runs,count,&d->Packet));
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL Control;
static EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
static EVT_WDF_DEVICE_D0_EXIT ExitD0;

static VOID Control(WDFQUEUE queue, WDFREQUEST request, size_t outBytes,
                    size_t inBytes, ULONG code)
{
    IR_TX_DEVICE *d = IrTxDev(WdfIoQueueGetDevice(queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR bytes = 0;
    if (!d->Base) {
        s = STATUS_DEVICE_NOT_READY;
    } else if (code == IOCTL_IR_GET_DEV_CAPS) {
        IR_DEV_CAPS_V2 *caps;
        size_t size = outBytes >= sizeof(*caps) ? sizeof(*caps) : sizeof(IR_DEV_CAPS_V1);
        s = WdfRequestRetrieveOutputBuffer(request,size,(void **)&caps,NULL);
        if (NT_SUCCESS(s)) {
            RtlZeroMemory(caps,size);
            caps->ProtocolVersion = size == sizeof(*caps) ?
                DEV_CAPS_PROTOCOL_VERSION_V2 : DEV_CAPS_PROTOCOL_VERSION_V1;
            caps->NumTransmitPorts = 1;
            bytes = size;
        }
    } else if (code == IOCTL_IR_GET_EMITTERS) {
        ULONG *mask;
        s = WdfRequestRetrieveOutputBuffer(request,sizeof(*mask),(void **)&mask,NULL);
        if (NT_SUCCESS(s)) {
            *mask = 1;
            bytes = sizeof(*mask);
        }
    } else if (code == IOCTL_IR_TRANSMIT || code == IOCTL_SUNXI_IR_TX_SEND ||
               code == IOCTL_SUNXI_IR_TX_SEND_NEC) {
        s = PreparePacket(d,request,code,inBytes,outBytes);
        if (NT_SUCCESS(s)) s = Send(d,request);
    }
    WdfRequestCompleteWithInformation(request,s,bytes);
}

static NTSTATUS CheckConfig(SUNXI_DSD dsd)
{
    static const SUNXI_VARIANT variants[] = {{"allwinner,irtx",NULL}};
    const SUNXI_VARIANT *match;
    SUNXI_ARG arg = NULL;
    ULONGLONG value = 0;
    NTSTATUS s = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(s)) s = SunxiMatchCompatible(dsd,variants,RTL_NUMBER_OF(variants),&match);
    if (NT_SUCCESS(s)) s = SunxiProperty(dsd,"clock-frequency",&arg);
    if (NT_SUCCESS(s)) s = SunxiInteger(arg,&value);
    if (!NT_SUCCESS(s) || value != IR_TX_CLOCK) return STATUS_ACPI_INVALID_DATA;
    s = SunxiProperty(dsd,"sunxi,emitter-mask",&arg);
    if (NT_SUCCESS(s)) s = SunxiInteger(arg,&value);
    if (!NT_SUCCESS(s) || value != 1) return STATUS_ACPI_INVALID_DATA;
    return STATUS_SUCCESS;
}

static NTSTATUS Prepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(raw);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(resources,CmResourceTypeMemory,0,0);
    if (!mem || mem->u.Memory.Length != 0x400 || (mem->u.Memory.Start.LowPart & 3u) ||
        (mem->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) ||
        SunxiResource(resources,CmResourceTypeMemory,0,1) ||
        SunxiResource(resources,CmResourceTypeInterrupt,0,0))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    SUNXI_DSD dsd = NULL;
    NTSTATUS s = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device),&dsd);
    if (!NT_SUCCESS(s)) return s;
    s = CheckConfig(dsd);
    ExFreePool(dsd);
    if (!NT_SUCCESS(s)) return s;
    IR_TX_DEVICE *d = IrTxDev(device);
    d->Base = MmMapIoSpaceEx(mem->u.Memory.Start,mem->u.Memory.Length,PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Base) return STATUS_INSUFFICIENT_RESOURCES;
    Stop(d);
    return STATUS_SUCCESS;
}

static NTSTATUS ExitD0(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    IR_TX_DEVICE *d = IrTxDev(device);
    if (d->Base) Stop(d);
    return STATUS_SUCCESS;
}

static NTSTATUS Release(WDFDEVICE device, WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(resources);
    IR_TX_DEVICE *d = IrTxDev(device);
    if (d->Base) {
        MmUnmapIoSpace(d->Base,0x400);
        d->Base = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS SunxiIrTxAdd(_In_ WDFDRIVER driver, _Inout_ PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = Prepare;
    pnp.EvtDeviceReleaseHardware = Release;
    pnp.EvtDeviceD0Exit = ExitD0;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs,IR_TX_DEVICE);
    WDFDEVICE device;
    NTSTATUS s = WdfDeviceCreate(&init,&attrs,&device);
    if (!NT_SUCCESS(s)) return s;
    WDF_IO_QUEUE_CONFIG cfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&cfg,WdfIoQueueDispatchSequential);
    cfg.PowerManaged = WdfTrue;
    cfg.EvtIoDeviceControl = Control;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    s = WdfIoQueueCreate(device,&cfg,&attrs,WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) return s;
    return WdfDeviceCreateDeviceInterface(device,&GUID_DEVINTERFACE_SUNXI_IR_TX,NULL);
}

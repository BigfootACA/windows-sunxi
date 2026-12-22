/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ir_rx.h"
#include "ir_decode.h"

/* {A610C101-6100-4E12-8B10-557200000610} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_IR_RX,
    0xa610c101, 0x6100, 0x4e12, 0x8b, 0x10, 0x55, 0x72, 0x00, 0x00, 0x06, 0x10);

#define FILE_DEVICE_SUNXI_IR_RX      0x8027u
#define IOCTL_SUNXI_IR_RX_READ_RUNS  CTL_CODE(FILE_DEVICE_SUNXI_IR_RX, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_IR_RX_RESET      CTL_CODE(FILE_DEVICE_SUNXI_IR_RX, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_IR_RX_READ_KEY   CTL_CODE(FILE_DEVICE_SUNXI_IR_RX, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Allwinner CIR-RX register offsets */
#define CIR_CTL                      0x00u
#define CIR_RXCTL                    0x10u
#define CIR_RXFIFO                   0x20u
#define CIR_RXINT                    0x2Cu
#define CIR_RXSTA                    0x30u
#define CIR_CONFIG                   0x34u
#define IR_KEY_RING_SIZE             32u

typedef struct _IR_RX_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    PUCHAR Regs;
    SIZE_T RegBytes;
    KSPIN_LOCK Lock;
    SUNXI_IR_RX_PROFILE Profile;
    SUNXI_IR_RX_STATE State;
    UCHAR ScratchFifo[SUNXI_IR_RX_FIFO_MAX];
    SUNXI_IR_KEY_EVENT KeyRing[IR_KEY_RING_SIZE];
    ULONG KeyHead;
    ULONG KeyTail;
    SUNXI_IR_KEY_EVENT LastKey;
} IR_RX_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IR_RX_DEVICE, IrRxDev)

static ULONG IrRxRead32(IR_RX_DEVICE *d, ULONG off)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static VOID IrRxWrite32(IR_RX_DEVICE *d, ULONG off, ULONG val)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

static EVT_WDF_INTERRUPT_ISR IrRxIsr;
static EVT_WDF_INTERRUPT_DPC IrRxDpc;

static BOOLEAN IrRxIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    IR_RX_DEVICE *d = IrRxDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;
    ULONG sta = IrRxRead32(d, CIR_RXSTA);
    if ((sta & 0x13u) == 0u) return FALSE;

    IrRxWrite32(d, CIR_RXSTA, sta & 0x13u);
    ULONG count = (sta >> 8) & 0x7Fu;
    if (count > SUNXI_IR_RX_FIFO_MAX) count = SUNXI_IR_RX_FIFO_MAX;

    KeAcquireSpinLockAtDpcLevel(&d->Lock);
    for (ULONG i = 0; i < count; ++i) {
        d->ScratchFifo[i] = (UCHAR)(IrRxRead32(d, CIR_RXFIFO) & 0xFFu);
    }

    SUNXI_IR_RX_FIFO_SNAPSHOT snap;
    snap.Data = d->ScratchFifo;
    snap.Count = count;
    snap.PacketEnd = (sta & 0x02u) ? 1u : 0u;
    snap.Overflow = (sta & 0x01u) ? 1u : 0u;
    (void)SunxiIrRxPush(&d->Profile, &d->State, &snap);

    /* On packet end, attempt NEC/RC5 protocol decode into key ring */
    if (snap.PacketEnd && d->State.Count >= 2u) {
        SUNXI_IR_KEY_EVENT ev;
        RtlZeroMemory(&ev, sizeof(ev));
        if (SunxiIrDecodeRuns(&d->Profile, d->State.Runs, (uint32_t)d->State.Count, &ev)) {
            if (ev.Repeat && d->LastKey.Protocol == SunxiIrProtoNec) {
                ev.Address = d->LastKey.Address;
                ev.Command = d->LastKey.Command;
                ev.Scancode = d->LastKey.Scancode;
            } else {
                d->LastKey = ev;
            }
            ULONG next = (d->KeyHead + 1u) & (IR_KEY_RING_SIZE - 1u);
            if (next != d->KeyTail) {
                d->KeyRing[d->KeyHead] = ev;
                d->KeyHead = next;
            }
        }
    }
    KeReleaseSpinLockFromDpcLevel(&d->Lock);
    return TRUE;
}

static VOID IrRxDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    UNREFERENCED_PARAMETER(AssociatedObject);
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL IrRxIoControl;

static VOID IrRxIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(InputBufferLength);
    IR_RX_DEVICE *d = IrRxDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Regs) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    if (IoControlCode == IOCTL_SUNXI_IR_RX_RESET) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&d->Lock, &oldIrql);
        SunxiIrRxReset(&d->State);
        d->KeyHead = 0u;
        d->KeyTail = 0u;
        KeReleaseSpinLock(&d->Lock, oldIrql);
        status = STATUS_SUCCESS;
    } else if (IoControlCode == IOCTL_SUNXI_IR_RX_READ_RUNS) {
        PVOID out = NULL;
        SIZE_T copyBytes = 0u;
        if (OutputBufferLength > 0u) {
            status = WdfRequestRetrieveOutputBuffer(Request, OutputBufferLength, &out, NULL);
            if (NT_SUCCESS(status)) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&d->Lock, &oldIrql);
                SIZE_T availBytes = d->State.Count * sizeof(SUNXI_IR_RX_RUN);
                copyBytes = (availBytes < OutputBufferLength) ? availBytes : OutputBufferLength;
                if (copyBytes > 0u) {
                    RtlCopyMemory(out, d->State.Runs, copyBytes);
                    SunxiIrRxReset(&d->State);
                }
                KeReleaseSpinLock(&d->Lock, oldIrql);
                info = copyBytes;
            }
        } else {
            status = STATUS_SUCCESS;
        }
    } else if (IoControlCode == IOCTL_SUNXI_IR_RX_READ_KEY) {
        SUNXI_IR_KEY_EVENT *out = NULL;
        SIZE_T maxKeys = OutputBufferLength / sizeof(SUNXI_IR_KEY_EVENT);
        if (maxKeys == 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
            if (NT_SUCCESS(status)) {
                SIZE_T got = 0u;
                KIRQL oldIrql;
                KeAcquireSpinLock(&d->Lock, &oldIrql);
                while (got < maxKeys && d->KeyTail != d->KeyHead) {
                    out[got++] = d->KeyRing[d->KeyTail];
                    d->KeyTail = (d->KeyTail + 1u) & (IR_KEY_RING_SIZE - 1u);
                }
                KeReleaseSpinLock(&d->Lock, oldIrql);
                info = got * sizeof(SUNXI_IR_KEY_EVENT);
                status = STATUS_SUCCESS;
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE IrRxPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE IrRxRelease;
static EVT_WDF_DEVICE_D0_EXIT IrRxD0Exit;

static NTSTATUS IrRxPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    IR_RX_DEVICE *d = IrRxDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < 0x40u) return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    d->Profile.SampleClockHz = 3000000u;
    d->Profile.SampleDivider = 64u;
    d->Profile.FifoCapacityBytes = 64u;
    d->Profile.CaptureLimitBytes = 256u;
    d->Profile.MinimumRunMicroseconds = 20u;
    d->Profile.MaximumRunMicroseconds = 100000u;
    SunxiIrRxReset(&d->State);

    IrRxWrite32(d, CIR_CTL, 0x33u);          /* CIR mode + global enable + RX enable */
    IrRxWrite32(d, CIR_CONFIG, (1u << 2) | (8u << 8) | (11u << 16));
    IrRxWrite32(d, CIR_RXCTL, 0x04u);        /* active low polarity */
    IrRxWrite32(d, CIR_RXSTA, 0x13u);        /* clear status */
    IrRxWrite32(d, CIR_RXINT, 0x13u | (20u << 8)); /* enable RX/ROI/RPEI */
    return STATUS_SUCCESS;
}

static NTSTATUS IrRxD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    IR_RX_DEVICE *d = IrRxDev(Device);
    if (d->Regs) {
        IrRxWrite32(d, CIR_RXINT, 0u);
        IrRxWrite32(d, CIR_CTL, 0u);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IrRxRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    IR_RX_DEVICE *d = IrRxDev(Device);
    if (d->Regs) {
        IrRxWrite32(d, CIR_RXINT, 0u);
        IrRxWrite32(d, CIR_CTL, 0u);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS SunxiIrRxAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = IrRxPrepare;
    pnp.EvtDeviceReleaseHardware = IrRxRelease;
    pnp.EvtDeviceD0Exit = IrRxD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IR_RX_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    IR_RX_DEVICE *d = IrRxDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeSpinLock(&d->Lock);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, IrRxIsr, IrRxDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = IrRxIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_IR_RX, NULL);
}

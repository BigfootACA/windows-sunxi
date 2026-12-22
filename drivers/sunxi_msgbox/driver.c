/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "msgbox_hw.h"

/* {D010A101-0100-4E12-8B01-557200000010} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_COPROCESSOR,
    0xd010a101, 0x0100, 0x4e12, 0x8b, 0x01, 0x55, 0x72, 0x00, 0x00, 0x00, 0x10);

#define FILE_DEVICE_SUNXI_COPROC     0x802Cu
#define IOCTL_SUNXI_MSGBOX_SEND      CTL_CODE(FILE_DEVICE_SUNXI_COPROC, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_MSGBOX_RECV      CTL_CODE(FILE_DEVICE_SUNXI_COPROC, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_MSGBOX_QUERY     CTL_CODE(FILE_DEVICE_SUNXI_COPROC, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

#define MSGBOX_RING_WORDS            64u

typedef struct _SUNXI_MSGBOX_MSG {
    ULONG Channel;
    ULONG Word;
} SUNXI_MSGBOX_MSG;

typedef struct _SUNXI_MSGBOX_RECV_REQ {
    ULONG Channel;
    ULONG TimeoutMs; /* 0 = non-blocking */
} SUNXI_MSGBOX_RECV_REQ;

typedef struct _SUNXI_MSGBOX_QUERY_OUT {
    ULONG NumChannels;
    ULONG QueuedRx[SUNXI_MSGBOX_CHANNELS];
    ULONG TotalRx[SUNXI_MSGBOX_CHANNELS];
    ULONG TotalTx[SUNXI_MSGBOX_CHANNELS];
    ULONG RxOverflows[SUNXI_MSGBOX_CHANNELS];
} SUNXI_MSGBOX_QUERY_OUT;

typedef struct _MSGBOX_CHAN_RING {
    ULONG Words[MSGBOX_RING_WORDS];
    ULONG Head;
    ULONG Tail;
    ULONG TotalRx;
    ULONG TotalTx;
    ULONG Overflows;
} MSGBOX_CHAN_RING;

typedef struct _COPROC_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    PUCHAR LocalRegs;
    SIZE_T LocalBytes;
    PUCHAR RemoteRegs;
    SIZE_T RemoteBytes;
    KMUTEX TxLock;
    KSPIN_LOCK RxLock;
    KEVENT ChanRxEvents[SUNXI_MSGBOX_CHANNELS];
    MSGBOX_CHAN_RING Chans[SUNXI_MSGBOX_CHANNELS];
    volatile LONG PendingSignalMask;
} COPROC_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(COPROC_DEVICE, CoprocDev)

static uint32_t LocalRead32(void *ctx, uint32_t off)
{
    COPROC_DEVICE *d = (COPROC_DEVICE *)ctx;
    if (!d || !d->LocalRegs || off + 4u > d->LocalBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->LocalRegs + off));
}

static void LocalWrite32(void *ctx, uint32_t off, uint32_t val)
{
    COPROC_DEVICE *d = (COPROC_DEVICE *)ctx;
    if (!d || !d->LocalRegs || off + 4u > d->LocalBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->LocalRegs + off), val);
}

static uint32_t RemoteRead32(void *ctx, uint32_t off)
{
    COPROC_DEVICE *d = (COPROC_DEVICE *)ctx;
    PUCHAR base = d->RemoteRegs ? d->RemoteRegs : d->LocalRegs;
    SIZE_T bytes = d->RemoteRegs ? d->RemoteBytes : d->LocalBytes;
    if (!d || !base || off + 4u > bytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(base + off));
}

static void RemoteWrite32(void *ctx, uint32_t off, uint32_t val)
{
    COPROC_DEVICE *d = (COPROC_DEVICE *)ctx;
    PUCHAR base = d->RemoteRegs ? d->RemoteRegs : d->LocalRegs;
    SIZE_T bytes = d->RemoteRegs ? d->RemoteBytes : d->LocalBytes;
    if (!d || !base || off + 4u > bytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + off), val);
}

static EVT_WDF_INTERRUPT_ISR CoprocIsr;
static EVT_WDF_INTERRUPT_DPC CoprocDpc;

static BOOLEAN CoprocIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    COPROC_DEVICE *d = CoprocDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->LocalRegs) return FALSE;
    SUNXI_MSGBOX_HW_IO io = { d, LocalRead32, LocalWrite32 };
    uint32_t mask = SunxiMsgboxAckRxIrq(&io);
    if (mask == 0u) return FALSE;

    /* Drain all ready hardware FIFO words into per-channel software ring buffers */
    ULONG sigMask = 0u;
    KeAcquireSpinLockAtDpcLevel(&d->RxLock);
    for (uint32_t ch = 0u; ch < SUNXI_MSGBOX_CHANNELS; ++ch) {
        if ((mask & (1u << ch)) == 0u) continue;
        uint32_t word = 0u;
        while (SunxiMsgboxRecvWord(&io, ch, &word)) {
            MSGBOX_CHAN_RING *r = &d->Chans[ch];
            ULONG next = (r->Head + 1u) & (MSGBOX_RING_WORDS - 1u);
            if (next != r->Tail) {
                r->Words[r->Head] = word;
                r->Head = next;
                r->TotalRx++;
                sigMask |= (1u << ch);
            } else {
                r->Overflows++;
            }
        }
    }
    KeReleaseSpinLockFromDpcLevel(&d->RxLock);

    if (sigMask != 0u) {
        InterlockedOr(&d->PendingSignalMask, (LONG)sigMask);
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID CoprocDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    COPROC_DEVICE *d = CoprocDev(AssociatedObject);
    if (!d) return;
    ULONG mask = (ULONG)InterlockedExchange(&d->PendingSignalMask, 0);
    for (ULONG ch = 0u; ch < SUNXI_MSGBOX_CHANNELS; ++ch) {
        if (mask & (1u << ch)) {
            KeSetEvent(&d->ChanRxEvents[ch], IO_NO_INCREMENT, FALSE);
        }
    }
}

static BOOLEAN MsgboxPopRing(COPROC_DEVICE *d, ULONG ch, PULONG outWord)
{
    BOOLEAN got = FALSE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&d->RxLock, &oldIrql);
    MSGBOX_CHAN_RING *r = &d->Chans[ch];
    if (r->Tail != r->Head) {
        *outWord = r->Words[r->Tail];
        r->Tail = (r->Tail + 1u) & (MSGBOX_RING_WORDS - 1u);
        got = TRUE;
    }
    KeReleaseSpinLock(&d->RxLock, oldIrql);
    return got;
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL CoprocIoControl;

static VOID CoprocIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    COPROC_DEVICE *d = CoprocDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->LocalRegs) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    if (IoControlCode == IOCTL_SUNXI_MSGBOX_QUERY) {
        SUNXI_MSGBOX_QUERY_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(out, sizeof(*out));
            out->NumChannels = SUNXI_MSGBOX_CHANNELS;
            KIRQL oldIrql;
            KeAcquireSpinLock(&d->RxLock, &oldIrql);
            for (ULONG ch = 0u; ch < SUNXI_MSGBOX_CHANNELS; ++ch) {
                MSGBOX_CHAN_RING *r = &d->Chans[ch];
                out->QueuedRx[ch] = (r->Head - r->Tail) & (MSGBOX_RING_WORDS - 1u);
                out->TotalRx[ch] = r->TotalRx;
                out->TotalTx[ch] = r->TotalTx;
                out->RxOverflows[ch] = r->Overflows;
            }
            KeReleaseSpinLock(&d->RxLock, oldIrql);
            info = sizeof(*out);
        }
    } else if (IoControlCode == IOCTL_SUNXI_MSGBOX_SEND) {
        SUNXI_MSGBOX_MSG *msg = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*msg), (PVOID *)&msg, NULL);
        if (NT_SUCCESS(status)) {
            if (msg->Channel >= SUNXI_MSGBOX_CHANNELS) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                KeWaitForSingleObject(&d->TxLock, Executive, KernelMode, FALSE, NULL);
                SUNXI_MSGBOX_HW_IO txIo = { d, RemoteRead32, RemoteWrite32 };
                if (SunxiMsgboxSendWord(&txIo, msg->Channel, msg->Word)) {
                    d->Chans[msg->Channel].TotalTx++;
                    status = STATUS_SUCCESS;
                } else {
                    status = STATUS_DEVICE_BUSY;
                }
                KeReleaseMutex(&d->TxLock, FALSE);
            }
        }
    } else if (IoControlCode == IOCTL_SUNXI_MSGBOX_RECV) {
        SUNXI_MSGBOX_RECV_REQ *req = NULL;
        SUNXI_MSGBOX_MSG *out = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        }
        if (NT_SUCCESS(status)) {
            if (req->Channel >= SUNXI_MSGBOX_CHANNELS) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                ULONG word = 0u;
                BOOLEAN got = MsgboxPopRing(d, req->Channel, &word);
                if (!got) {
                    /* Also check hardware FIFO directly in case IRQ hasn't drained it yet */
                    SUNXI_MSGBOX_HW_IO rxIo = { d, LocalRead32, LocalWrite32 };
                    uint32_t hwWord = 0u;
                    if (SunxiMsgboxRecvWord(&rxIo, req->Channel, &hwWord)) {
                        word = hwWord;
                        got = TRUE;
                    }
                }
                if (!got && req->TimeoutMs > 0u) {
                    ULONG waitMs = (req->TimeoutMs > 5000u) ? 5000u : req->TimeoutMs;
                    LARGE_INTEGER to;
                    to.QuadPart = -10000LL * (LONGLONG)waitMs;
                    (void)KeWaitForSingleObject(&d->ChanRxEvents[req->Channel], Executive, KernelMode, FALSE, &to);
                    got = MsgboxPopRing(d, req->Channel, &word);
                }
                if (got) {
                    out->Channel = req->Channel;
                    out->Word = word;
                    info = sizeof(*out);
                    status = STATUS_SUCCESS;
                } else {
                    status = req->TimeoutMs ? STATUS_IO_TIMEOUT : STATUS_NO_MORE_ENTRIES;
                }
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE CoprocPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE CoprocRelease;
static EVT_WDF_DEVICE_D0_EXIT CoprocD0Exit;

static NTSTATUS CoprocPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    COPROC_DEVICE *d = CoprocDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR m0 = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!m0 || m0->u.Memory.Length < 0x100u) return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->LocalRegs = (PUCHAR)MmMapIoSpaceEx(m0->u.Memory.Start, m0->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->LocalRegs) return STATUS_INSUFFICIENT_RESOURCES;
    d->LocalBytes = m0->u.Memory.Length;

    PCM_PARTIAL_RESOURCE_DESCRIPTOR m1 = SunxiResource(Translated, CmResourceTypeMemory, 1, 0);
    if (m1 && m1->u.Memory.Length >= 0x100u) {
        d->RemoteRegs = (PUCHAR)MmMapIoSpaceEx(m1->u.Memory.Start, m1->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (d->RemoteRegs) d->RemoteBytes = m1->u.Memory.Length;
    }

    LocalWrite32(d, SUNXI_MSGBOX_RD_IRQ_STATUS, 0xFu);
    LocalWrite32(d, SUNXI_MSGBOX_RD_IRQ_EN, 0xFu);
    return STATUS_SUCCESS;
}

static NTSTATUS CoprocD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    COPROC_DEVICE *d = CoprocDev(Device);
    if (d->LocalRegs) {
        LocalWrite32(d, SUNXI_MSGBOX_RD_IRQ_EN, 0u);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CoprocRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    COPROC_DEVICE *d = CoprocDev(Device);
    if (d->LocalRegs) {
        LocalWrite32(d, SUNXI_MSGBOX_RD_IRQ_EN, 0u);
        MmUnmapIoSpace(d->LocalRegs, d->LocalBytes);
        d->LocalRegs = NULL;
    }
    if (d->RemoteRegs) {
        MmUnmapIoSpace(d->RemoteRegs, d->RemoteBytes);
        d->RemoteRegs = NULL;
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD CoprocAdd;
static EVT_WDF_DRIVER_UNLOAD CoprocUnload;

static NTSTATUS CoprocAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = CoprocPrepare;
    pnp.EvtDeviceReleaseHardware = CoprocRelease;
    pnp.EvtDeviceD0Exit = CoprocD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, COPROC_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    COPROC_DEVICE *d = CoprocDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeMutex(&d->TxLock, 0);
    KeInitializeSpinLock(&d->RxLock);
    for (ULONG ch = 0u; ch < SUNXI_MSGBOX_CHANNELS; ++ch) {
        KeInitializeEvent(&d->ChanRxEvents[ch], SynchronizationEvent, FALSE);
    }

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, CoprocIsr, CoprocDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = CoprocIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_COPROCESSOR, NULL);
}

static VOID CoprocUnload(_In_ WDFDRIVER Driver) { UNREFERENCED_PARAMETER(Driver); SunxiLogUnregister(); }

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, CoprocAdd);
    cfg.EvtDriverUnload = CoprocUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

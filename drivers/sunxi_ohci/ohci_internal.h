/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal declarations shared across sunxi_ohci translation units.
 */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <usb.h>
#include <usbioctl.h>
#include <ntstrsafe.h>
#pragma warning(push)
#pragma warning(disable: 4201)
#include <ucx/1.4/ucxclass.h>
#pragma warning(pop)
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ohci_hw.h"
#include "ohci_iso.h"

#define OHCI_MAX_EDS           64u
#define OHCI_TDS_PER_EP        4u
#define OHCI_MAX_TDS           (OHCI_MAX_EDS * OHCI_TDS_PER_EP)
#define OHCI_SLOT_BOUNCE_BYTES 4096u
#define OHCI_POOL_TAG          'hcoS'
#define OHCI_ISO_FIFO          16u     /* isochronous requests an endpoint holds */
/* An OHCI_ISO_BUF: the TD ring, then the data from the next page on. */
#define OHCI_ISO_DATA_OFF      PAGE_SIZE

typedef struct _OHCI_DMA_POOL {
    OHCI_HCCA Hcca;                                      /* offset 0, 256-byte aligned */
    OHCI_ED   IntTree[OHCI_INT_TREE_NODES];              /* 63 static periodic tree heads */
    OHCI_ED   PadEd;                                     /* keep 16-byte alignment */
    OHCI_ED   Eds[OHCI_MAX_EDS];                         /* 1 hardware ED per endpoint slot */
    OHCI_TD   Tds[OHCI_MAX_TDS];                         /* 4 TDs per endpoint slot */
    UCHAR     SetupBuf[OHCI_MAX_EDS][8];                 /* 8-byte setup packet buffer per slot */
    UCHAR     Bounce[OHCI_MAX_EDS][OHCI_SLOT_BOUNCE_BYTES]; /* 4 KB bounce per slot */
} OHCI_DMA_POOL;

typedef struct _OHCI_EP_CTX OHCI_EP_CTX;
typedef struct _OHCI_USBDEV_CTX OHCI_USBDEV_CTX;

typedef struct _OHCI_XFER_SLOT {
    BOOLEAN Active;
    BOOLEAN Cancelable;     /* Request was marked cancelable (endpoint-queue transfers only) */
    BOOLEAN IsControl;
    BOOLEAN IsIn;
    BOOLEAN IsSetAddress;
    UCHAR   PendingAddr;
    WDFREQUEST Request;
    OHCI_EP_CTX *Ep;
    OHCI_USBDEV_CTX *AddrDev;
    ULONG   FirstTdIdx;
    ULONG   DataTdIdx;
    ULONG   LastTdIdx;
    ULONG   DataLen;
    ULONG   DataBufPhys;
    PVOID   UserBuf;
    PMDL    UserMdl;
} OHCI_XFER_SLOT;

typedef struct _OHCI_DONE_ITEM {
    WDFREQUEST Request;
    NTSTATUS Status;
    USBD_STATUS UsbdStatus;
    ULONG Transferred;
    BOOLEAN IsControl;
    BOOLEAN IsSetAddress;
    BOOLEAN Plain;          /* only Status: the request may have no URB */
    UCHAR AssignedAddr;
} OHCI_DONE_ITEM;

/* DMA memory of one isochronous endpoint. */
typedef struct _OHCI_ISO_BUF {
    LIST_ENTRY Link;
    WDFCOMMONBUFFER Buf;
    PUCHAR Va;
    ULONG  Pa;
    ULONG  Bytes;
} OHCI_ISO_BUF;

/* An isochronous request in ep->IsoFifo, oldest first. */
typedef struct _OHCI_ISOREQ {
    WDFREQUEST Request;     /* cancelable while it is here */
    PURB    Urb;
    PVOID   UserBuf;
    PMDL    UserMdl;
    ULONG   Id;             /* in ep->IsoOwner of its TDs */
    ULONG   Total;
    ULONG   Packets;
    ULONG   Start;          /* frame of packet 0, once Placed */
    ULONG   Filled;         /* packets given to the controller, or too late for it */
    ULONG   Done;           /* packets that have their status */
    ULONG   Bytes;
    ULONG   Errors;
    BOOLEAN Placed;
    BOOLEAN BadStart;
    BOOLEAN Stopped;        /* ended before its packets had */
    BOOLEAN Cancelled;      /* OhciIsoCancel is on its way and completes it */
} OHCI_ISOREQ;

C_ASSERT(OHCI_ISO_TDS * sizeof(OHCI_ISO_TD) <= OHCI_ISO_DATA_OFF);

typedef struct _OHCI_CONTROLLER {
    WDFDEVICE Device;
    UCXCONTROLLER UcxController;
    UCXROOTHUB RootHub;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    WDFCOMMONBUFFER DmaCommonBuf;
    OHCI_DMA_POOL *DmaVa;
    PHYSICAL_ADDRESS DmaPa;
    PUCHAR Regs;
    SIZE_T RegBytes;
    uint32_t NumPorts;
    BOOLEAN Running;
    KSPIN_LOCK Lock;
    ULONGLONG EdAllocMask;
    ULONGLONG AddrBitmapLo; /* USB addresses 1..63 (bit 0 unused) */
    ULONGLONG AddrBitmapHi; /* USB addresses 64..127 */
    WDFREQUEST PendingRhIrp;
    OHCI_XFER_SLOT Slots[OHCI_MAX_EDS];
    OHCI_FRAME_CLOCK FrameClock;
    LIST_ENTRY IsoList;         /* linked isochronous endpoints */
    LIST_ENTRY FreeIsoBufs;     /* OHCI_ISO_BUF ready for reuse */
} OHCI_CONTROLLER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OHCI_CONTROLLER, OhciCtrl)

struct _OHCI_USBDEV_CTX {
    OHCI_CONTROLLER *Ctrl;
    OHCI_EP_CTX *DefaultEp;
    UCHAR Address;
    BOOLEAN LowSpeed;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OHCI_USBDEV_CTX, OhciUsbDev)

struct _OHCI_EP_CTX {
    OHCI_CONTROLLER *Ctrl;
    OHCI_USBDEV_CTX *UsbDev;
    UCXENDPOINT UcxEp;
    WDFQUEUE Queue;
    UCHAR EpAddr;
    UCHAR TransferType;  /* USB_ENDPOINT_TYPE_CONTROL / BULK / INTERRUPT */
    UCHAR IntervalMs;
    USHORT MaxPacket;
    ULONG EdSlot;
    ULONG PeriodicNode;
    BOOLEAN Linked;
    BOOLEAN Enabled;
    /* Isochronous, see ohci_isoxfer.c. */
    BOOLEAN Isoch;
    BOOLEAN IsoRunning;         /* IsoNext is valid */
    BOOLEAN PumpPending;
    ULONG IsoNext;              /* frame behind the last request */
    ULONG IsoStep;              /* frames from one packet to the next */
    ULONG IsoLastId;
    LIST_ENTRY IsoLink;         /* Ctrl->IsoList while linked */
    OHCI_ISO_BUF *IsoBuf;
    PUCHAR IsoData;
    OHCI_ISO Iso;
    ULONG IsoOwner[OHCI_ISO_TDS];
    ULONG IsoPacket[OHCI_ISO_TDS];
    ULONG IsoCount;
    OHCI_ISOREQ IsoFifo[OHCI_ISO_FIFO];
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OHCI_EP_CTX, OhciEp)

typedef struct _OHCI_CTRL_REF {
    OHCI_CONTROLLER *Ctrl;
} OHCI_CTRL_REF;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OHCI_CTRL_REF, OhciCtrlRef)

typedef struct _OHCI_QUEUE_CTX {
    OHCI_EP_CTX *Ep;
} OHCI_QUEUE_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OHCI_QUEUE_CTX, OhciQueueCtx)

static __forceinline ULONG DmaPhysOf(const OHCI_CONTROLLER *c, const void *ptr)
{
    ULONG_PTR off = (ULONG_PTR)ptr - (ULONG_PTR)c->DmaVa;
    return c->DmaPa.LowPart + (ULONG)off;
}

/* driver.c */
void OhciLog(_Printf_format_string_ const char *format, ...);
uint32_t OhciMmioRead32(void *ctx, uint32_t off);
void OhciMmioWrite32(void *ctx, uint32_t off, uint32_t val);
PVOID OhciResolveTransferVa(PVOID buf, PMDL mdl);

/* ohci_xfer.c */
USBD_STATUS OhciCcToUsbd(uint32_t cc);
VOID OhciCompleteItems(const OHCI_DONE_ITEM *done, ULONG count);
UCHAR OhciAllocUsbAddrLocked(OHCI_CONTROLLER *c);
VOID OhciFreeUsbAddrLocked(OHCI_CONTROLLER *c, UCHAR addr);
VOID OhciLinkEdLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep);
VOID OhciUnlinkEdLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep);
NTSTATUS OhciSubmitControlLocked(
    OHCI_CONTROLLER *c,
    OHCI_EP_CTX *ep,
    WDFREQUEST Request,
    const UCHAR setupPacket[8],
    PVOID userBuf,
    PMDL userMdl,
    ULONG dataLen,
    BOOLEAN isSetAddr,
    UCHAR pendingAddr);
VOID OhciCancelEndpointActive(OHCI_EP_CTX *ep);
EVT_WDF_INTERRUPT_ISR OhciIsr;
EVT_WDF_INTERRUPT_DPC OhciDpc;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL OhciEndpointIo;

/* ohci_isoxfer.c */
ULONG OhciFrameLocked(OHCI_CONTROLLER *c);
VOID OhciWaitFrameLocked(OHCI_CONTROLLER *c);
OHCI_ISO_BUF *OhciGetIsoBuf(OHCI_CONTROLLER *c, ULONG dataBytes);
VOID OhciFreeIsoBufs(OHCI_CONTROLLER *c);
BOOLEAN OhciIsoDpcLocked(OHCI_CONTROLLER *c, OHCI_DONE_ITEM *done, ULONG max, ULONG *count);
VOID OhciIsoRestart(OHCI_EP_CTX *ep);
VOID OhciIsoCancelAll(OHCI_EP_CTX *ep);
EVT_WDF_IO_QUEUE_STATE OhciIsoReady;

/* ohci_device.c */
EVT_UCX_CONTROLLER_USBDEVICE_ADD OhciUsbDeviceAdd;

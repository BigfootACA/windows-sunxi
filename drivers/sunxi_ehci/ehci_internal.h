/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal declarations shared across sunxi_ehci translation units.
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
#include "ehci_iso.h"

#define EHCI_POOL_TAG          'hceS'
#define EHCI_XFER_TDS          6u           /* control: SETUP, DATA, STATUS; bulk: 4 x 16 KiB */
#define EHCI_STOP_TD           EHCI_XFER_TDS
#define EHCI_TDS               (EHCI_XFER_TDS + 1u)
#define EHCI_EP_QH_OFF         0u
#define EHCI_EP_TD_OFF         128u
#define EHCI_EP_SETUP_OFF      1024u
#define EHCI_EP_BOUNCE_OFF     4096u
#define EHCI_BOUNCE_CONTROL    0x4000u      /* 16 KiB: one data qTD */
#define EHCI_BOUNCE_BULK       0x10000u     /* 64 KiB: four data qTDs per chunk */
#define EHCI_EP_RING_OFF       2048u        /* bulk: qTDs of the ring */
#define EHCI_RING_IN           8u           /* IN: 8 slots of 20 KiB */
#define EHCI_SLOT_IN           EHCI_RING_TD_BYTES
#define EHCI_RING_OUT          16u          /* OUT: 16 slots of 4 KiB */
#define EHCI_SLOT_OUT          0x1000u
#define EHCI_FIFO              16u          /* bulk or isochronous requests an endpoint holds */
#define EHCI_BOUNCE_INTERRUPT  0x1000u
#define EHCI_EP_ISO_DATA_OFF   (EHCI_EP_BOUNCE_OFF + EHCI_ISO_FRAMES * (ULONG)sizeof(EHCI_ITD))
#define EHCI_POOL_BYTES        0x2000u      /* frame list (4 KiB) + async head QH */
#define EHCI_MAX_DONE          64u
#define EHCI_RESET_MS          50

/* Hub class feature selectors (USB 2.0 11.24.2) */
#define HUB_PORT_ENABLE        1
#define HUB_PORT_SUSPEND       2
#define HUB_PORT_RESET         4
#define HUB_PORT_POWER         8
#define HUB_C_PORT_CONNECTION  16
#define HUB_C_PORT_ENABLE      17
#define HUB_C_PORT_SUSPEND     18
#define HUB_C_PORT_OVER_CURRENT 19
#define HUB_C_PORT_RESET       20

#if defined(_M_ARM64)
#define EHCI_DMA_BARRIER() __dsb(_ARM64_BARRIER_SY)
#else
#define EHCI_DMA_BARRIER() KeMemoryBarrier()
#endif

typedef struct _EHCI_CONTROLLER EHCI_CONTROLLER;
typedef struct _EHCI_USBDEV_CTX EHCI_USBDEV_CTX;
typedef struct _EHCI_EP_CTX EHCI_EP_CTX;

/* An endpoint's DMA block: QH, qTDs, setup packet, bounce. Reused, freed at release. */
typedef struct _EHCI_EPBUF {
    LIST_ENTRY Link;
    WDFCOMMONBUFFER Buf;
    PUCHAR Va;
    ULONG Pa;
    ULONG BounceBytes;
} EHCI_EPBUF;

typedef struct _EHCI_XFER {
    BOOLEAN Active;
    BOOLEAN Cancelable;
    BOOLEAN IsControl;
    BOOLEAN IsIn;
    BOOLEAN IsSetAddress;
    UCHAR   PendingAddr;
    WDFREQUEST Request;
    PVOID   UserBuf;
    PMDL    UserMdl;
    UCHAR   Setup[8];
    ULONG   Total;
    ULONG   Offset;         /* bytes done in earlier chunks */
    ULONG   Chunk;
    ULONG   TdCount;
    ULONG   DataFirst;
    ULONG   DataLast;
    uint32_t Lens[EHCI_XFER_TDS];
} EHCI_XFER;

/* A bulk request in ep->Fifo, oldest first. */
typedef enum _EHCI_BULK_STATE { EhciBulkWaiting, EhciBulkOnRing, EhciBulkEnded } EHCI_BULK_STATE;
typedef struct _EHCI_BULK {
    WDFREQUEST Request;     /* cancelable while it is here */
    EHCI_BULK_STATE State;
    BOOLEAN Cancelled;      /* EhciXferCancel is on its way and completes it */
    PVOID   UserBuf;
    PMDL    UserMdl;
    ULONG   Total;
    ULONG   Offset;         /* bytes done */
    ULONG   TokenStatus;    /* ended: status bits of the qTD that halted, or 0 */
} EHCI_BULK;

/* An isochronous request in ep->IsoFifo, oldest first. */
typedef struct _EHCI_ISOREQ {
    WDFREQUEST Request;     /* cancelable while it is here */
    PURB    Urb;
    PVOID   UserBuf;
    PMDL    UserMdl;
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
    BOOLEAN Cancelled;      /* EhciXferCancel is on its way and completes it */
} EHCI_ISOREQ;

typedef struct _EHCI_ISO_SLOT {
    ULONG   Frame;
    BOOLEAN Used;
} EHCI_ISO_SLOT;

typedef struct _EHCI_DONE_ITEM {
    WDFREQUEST Request;
    BOOLEAN Plain;              /* complete with Status, leave the URB alone */
    BOOLEAN IsControl;
    BOOLEAN IsSetAddress;
    UCHAR AssignedAddr;
    NTSTATUS Status;
    USBD_STATUS UsbdStatus;
    ULONG Transferred;
} EHCI_DONE_ITEM;

struct _EHCI_CONTROLLER {
    WDFDEVICE Device;
    UCXCONTROLLER UcxController;
    UCXROOTHUB RootHub;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    WDFCOMMONBUFFER PoolBuf;
    PUCHAR PoolVa;
    ULONG PoolPa;
    volatile ULONG *FrameList;
    EHCI_QH *AsyncHead;
    ULONG AsyncHeadPa;
    PUCHAR Regs;
    SIZE_T RegBytes;
    ULONG OpBase;
    ULONG NumPorts;
    BOOLEAN Ppc;
    BOOLEAN Running;
    BOOLEAN BulkQueue;          /* several transfers per bulk endpoint on the controller */
    BOOLEAN FullSpeed;          /* give every device to the companion */
    BOOLEAN DpcActive;
    BOOLEAN DpcAgain;
    KSPIN_LOCK Lock;
    ULONGLONG AddrBitmapLo;
    ULONGLONG AddrBitmapHi;
    WDFREQUEST PendingRhIrp;
    LIST_ENTRY Endpoints;       /* every endpoint (DPC scan) */
    LIST_ENTRY AsyncList;       /* control / bulk QHs in schedule order */
    LIST_ENTRY PeriodicList;    /* interrupt QHs */
    LIST_ENTRY IsoList;         /* isochronous endpoints; their iTDs come before the QHs */
    LIST_ENTRY FreeBufs;        /* EHCI_EPBUF ready for reuse */
    EHCI_PORT_STATE Port[EHCI_MAX_PORTS];  /* state and PORTSC writes protected by Lock */
    WDFTIMER PortTimer[EHCI_MAX_PORTS];
    WDFTIMER IsoTimer;
    EHCI_FRAME_CLOCK FrameClock;
    BOOLEAN IsoIntr;            /* frame list rollover interrupt on */
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(EHCI_CONTROLLER, EhciCtrl)

struct _EHCI_USBDEV_CTX {
    EHCI_CONTROLLER *Ctrl;
    EHCI_EP_CTX *DefaultEp;
    UCHAR Address;
    UCHAR Speed;                /* EHCI_QH_EPS_* */
    EHCI_USBDEV_CTX *TtHub;     /* full / low speed behind a high-speed hub */
    UCHAR TtPort;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(EHCI_USBDEV_CTX, EhciUsbDev)

struct _EHCI_EP_CTX {
    EHCI_CONTROLLER *Ctrl;
    EHCI_USBDEV_CTX *UsbDev;
    UCXENDPOINT UcxEp;
    WDFQUEUE Queue;
    LIST_ENTRY Link;            /* Ctrl->Endpoints */
    LIST_ENTRY SchedLink;       /* Ctrl->AsyncList, PeriodicList or IsoList while linked */
    BOOLEAN InList;
    BOOLEAN Linked;
    UCHAR EpAddr;
    UCHAR TransferType;
    UCHAR Interval;
    UCHAR Mult;
    USHORT MaxPacket;
    EHCI_EPBUF *Buf;
    EHCI_QH *Qh;
    ULONG QhPa;
    EHCI_QTD *Td[EHCI_TDS];
    ULONG TdPa[EHCI_TDS];
    EHCI_XFER Xfer;
    /* Bulk with a ring (c->BulkQueue), see ehci_xfer.c. */
    BOOLEAN Queued;
    BOOLEAN PumpPending;        /* the DPC takes and starts requests */
    ULONG SlotBytes;
    EHCI_RING Ring;
    ULONG FifoCount;
    EHCI_BULK Fifo[EHCI_FIFO];
    /* Isochronous, see ehci_isoxfer.c. */
    BOOLEAN Isoch;
    BOOLEAN IsoRunning;         /* IsoNext is valid */
    ULONG IsoNext;              /* frame behind the last request */
    EHCI_ISO_DESC IsoDesc;
    EHCI_ISO Iso;
    PUCHAR IsoData;
    EHCI_ISO_SLOT IsoSlot[EHCI_ISO_FRAMES];
    ULONG IsoCount;
    EHCI_ISOREQ IsoFifo[EHCI_FIFO];
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(EHCI_EP_CTX, EhciEp)

typedef struct _EHCI_CTRL_REF {
    EHCI_CONTROLLER *Ctrl;
} EHCI_CTRL_REF;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(EHCI_CTRL_REF, EhciCtrlRef)

typedef struct _EHCI_QUEUE_CTX {
    EHCI_EP_CTX *Ep;
} EHCI_QUEUE_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(EHCI_QUEUE_CTX, EhciQueueCtx)

typedef struct _EHCI_TIMER_CTX {
    EHCI_CONTROLLER *Ctrl;
    ULONG Port;
} EHCI_TIMER_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(EHCI_TIMER_CTX, EhciTimerCtx)

/* driver.c */
void EhciLog(_Printf_format_string_ const char *format, ...);
uint32_t EhciMmioRead32(void *ctx, uint32_t off);
void EhciMmioWrite32(void *ctx, uint32_t off, uint32_t val);
static __forceinline uint32_t OpRead(EHCI_CONTROLLER *c, uint32_t off) { return EhciMmioRead32(c, c->OpBase + off); }
static __forceinline void OpWrite(EHCI_CONTROLLER *c, uint32_t off, uint32_t v) { EhciMmioWrite32(c, c->OpBase + off, v); }
PVOID EhciResolveVa(PVOID buf, PMDL mdl);
PURB EhciRequestUrb(WDFREQUEST Request);
VOID EhciRhNotify(EHCI_CONTROLLER *c);

/* ehci_xfer.c */
UCHAR EhciAllocUsbAddrLocked(EHCI_CONTROLLER *c);
VOID EhciFreeUsbAddrLocked(EHCI_CONTROLLER *c, UCHAR addr);
VOID EhciRebuildAsyncLocked(EHCI_CONTROLLER *c);
VOID EhciRebuildPeriodicLocked(EHCI_CONTROLLER *c);
VOID EhciUpdateQhLocked(EHCI_EP_CTX *ep);
VOID EhciIdleOverlayLocked(EHCI_EP_CTX *ep, BOOLEAN resetToggle);
VOID EhciLinkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep);
VOID EhciUnlinkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep);
NTSTATUS EhciSubmitLocked(
    EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, WDFREQUEST Request, BOOLEAN isControl, const UCHAR *setup,
    BOOLEAN isIn, PVOID userBuf, PMDL userMdl, ULONG total, BOOLEAN isSetAddr, UCHAR pendingAddr);
VOID EhciCancelActive(EHCI_EP_CTX *ep);
VOID EhciBulkRestart(EHCI_EP_CTX *ep, BOOLEAN resetToggle);
EVT_WDF_IO_QUEUE_STATE EhciBulkReady;
EVT_WDF_REQUEST_CANCEL EhciXferCancel;
EVT_WDF_INTERRUPT_ISR EhciIsr;
EVT_WDF_INTERRUPT_DPC EhciDpc;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL EhciEndpointIo;

/* ehci_isoxfer.c */
ULONG EhciFrameLocked(EHCI_CONTROLLER *c);
VOID EhciIsoPrepareLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep);
VOID EhciIsoHarvestLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep);
BOOLEAN EhciIsoTakeEndedLocked(EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done, ULONG max, ULONG *count);
VOID EhciIsoPumpLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done, ULONG max, ULONG *count);
BOOLEAN EhciIsoCancelLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, WDFREQUEST request, EHCI_DONE_ITEM *it);
ULONG EhciIsoCancelAllLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done);
EVT_WDF_TIMER EhciIsoTimer;

/* ehci_device.c */
EVT_UCX_CONTROLLER_USBDEVICE_ADD EhciUsbDeviceAdd;

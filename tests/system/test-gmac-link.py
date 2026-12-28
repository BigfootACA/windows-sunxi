#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the GMAC miniport's actual poll/restart/power/datapath/reset paths."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
GMAC = ROOT / "drivers" / "sunxi_gmac"


def section(text, start, end=None):
    first = text.index(start)
    return text[first:text.index(end, first) if end else None]


HARDENING_HARNESS = r"""
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "gmac_core.h"
#include "gmac_drain.h"
#include "gmac_media.h"

typedef int BOOLEAN, NDIS_STATUS, NTSTATUS, LONG, KEVENT, KMUTEX, NDIS_SPIN_LOCK;
typedef uint32_t ULONG, NDIS_OID, NDIS_PORT_NUMBER;
typedef uint64_t ULONG64, ULONGLONG, KAFFINITY;
typedef int64_t LONGLONG;
typedef unsigned char UCHAR, *PUCHAR;
typedef char CHAR;
typedef void VOID, *PVOID, *NDIS_HANDLE, *PDMA_ADAPTER, *PDEVICE_OBJECT, *PMDL;
typedef void *PNDIS_MINIPORT_PAUSE_PARAMETERS, *PNDIS_MINIPORT_RESTART_PARAMETERS;
typedef struct { LONGLONG QuadPart; } PHYSICAL_ADDRESS, LARGE_INTEGER;
typedef struct { int Group, Number; } PROCESSOR_NUMBER;
typedef struct { int Group; KAFFINITY Mask; } GROUP_AFFINITY;
typedef BOOLEAN *PBOOLEAN;
typedef ULONG *PULONG;

typedef struct Nb {
    struct Nb *next;
    ULONG len;
    UCHAR data[GMAC_FRAME_NO_FCS_MAX + 16];
} NB, *PNET_BUFFER;

typedef struct Nbl {
    struct Nbl *next;
    PNET_BUFFER firstNb;
    PVOID cancelId;
    int status;
} NBL, *PNET_BUFFER_LIST;

typedef struct { unsigned Type, Revision, Size; } HEADER;

typedef struct {
    HEADER Header;
    unsigned MediaConnectState, MediaDuplexState;
    ULONG64 XmitLinkSpeed, RcvLinkSpeed;
    unsigned PauseFunctions, AutoNegotiationFlags;
} NDIS_LINK_STATE;

typedef struct {
    HEADER Header;
    NDIS_HANDLE SourceHandle;
    unsigned PortNumber, StatusCode, StatusBufferSize;
    PVOID StatusBuffer;
} NDIS_STATUS_INDICATION;

typedef struct {
    HEADER Header;
    ULONG SupportedStatistics;
    ULONG64 ifInDiscards, ifInErrors, ifHCInOctets, ifHCInUcastPkts;
    ULONG64 ifHCInMulticastPkts, ifHCInBroadcastPkts;
    ULONG64 ifHCOutOctets, ifHCOutUcastPkts, ifHCOutMulticastPkts, ifHCOutBroadcastPkts;
    ULONG64 ifOutErrors;
    ULONG64 ifHCInUcastOctets, ifHCInMulticastOctets, ifHCInBroadcastOctets;
    ULONG64 ifHCOutUcastOctets, ifHCOutMulticastOctets, ifHCOutBroadcastOctets;
} NDIS_STATISTICS_INFO;

typedef struct {
    HEADER Header;
    ULONG Flags;
    int InterruptModeration;
} NDIS_INTERRUPT_MODERATION_PARAMETERS;

typedef struct {
    ULONG MaxNblsToIndicate;
    ULONG MoreNblsPending;
} NDIS_RECEIVE_THROTTLE_PARAMETERS, *PNDIS_RECEIVE_THROTTLE_PARAMETERS;

typedef enum {
    NdisDeviceStateUnspecified = 0,
    NdisDeviceStateD0 = 1,
    NdisDeviceStateD1 = 2,
    NdisDeviceStateD2 = 3,
    NdisDeviceStateD3 = 4
} NDIS_DEVICE_POWER_STATE;

typedef enum {
    NdisDevicePnPEventSurpriseRemoved = 1
} NDIS_DEVICE_PNP_EVENT;

typedef struct {
    NDIS_DEVICE_PNP_EVENT DevicePnPEvent;
} NET_DEVICE_PNP_EVENT, *PNET_DEVICE_PNP_EVENT;

typedef enum {
    NdisShutdownPowerOff = 0,
    NdisShutdownBugCheck = 1
} NDIS_SHUTDOWN_ACTION;

typedef enum {
    NdisRequestQueryInformation = 0,
    NdisRequestSetInformation = 1,
    NdisRequestQueryStatistics = 2
} NDIS_REQUEST_TYPE;

typedef struct {
    NDIS_REQUEST_TYPE RequestType;
    struct {
        struct {
            NDIS_OID Oid;
            PVOID InformationBuffer;
            ULONG InformationBufferLength;
            ULONG BytesWritten;
            ULONG BytesNeeded;
        } QUERY_INFORMATION;
        struct {
            NDIS_OID Oid;
            PVOID InformationBuffer;
            ULONG InformationBufferLength;
            ULONG BytesRead;
            ULONG BytesNeeded;
        } SET_INFORMATION;
    } DATA;
} NDIS_OID_REQUEST, *PNDIS_OID_REQUEST;

typedef void NDIS_IO_WORKITEM_FUNCTION(PVOID, NDIS_HANDLE);
typedef void NDIS_TIMER_FUNCTION(PVOID, PVOID, PVOID, PVOID);
typedef VOID MINIPORT_DISABLE_INTERRUPT(NDIS_HANDLE);
typedef VOID MINIPORT_ENABLE_INTERRUPT(NDIS_HANDLE);
typedef BOOLEAN MINIPORT_SYNCHRONIZE_INTERRUPT(NDIS_HANDLE);
typedef BOOLEAN MINIPORT_ISR(NDIS_HANDLE, PBOOLEAN, PULONG);
typedef VOID MINIPORT_INTERRUPT_DPC(NDIS_HANDLE, PVOID, PVOID, PVOID);

typedef struct {
    HEADER Header;
    unsigned AllocationTag;
    NDIS_TIMER_FUNCTION *TimerFunction;
    PVOID FunctionContext;
} NDIS_TIMER_CHARACTERISTICS;

enum {
    FALSE = 0, TRUE = 1, PASSIVE_LEVEL = 0, DISPATCH_LEVEL = 2, KernelMode = 0,
    STATUS_SUCCESS = 0, NDIS_STATUS_SUCCESS = 0,
    STATUS_INVALID_DEVICE_STATE = -1, STATUS_DEVICE_NOT_READY = -2,
    STATUS_UNSUCCESSFUL = -3, STATUS_IO_TIMEOUT = -4,
    STATUS_DEVICE_HARDWARE_ERROR = -5, NDIS_STATUS_RESOURCES = -6,
    NDIS_STATUS_SEND_ABORTED = -7, NDIS_STATUS_NOT_SUPPORTED = -8,
    NDIS_STATUS_PAUSED = -9, NDIS_STATUS_MEDIA_DISCONNECTED = -10,
    NDIS_STATUS_INVALID_PORT = -11, NDIS_STATUS_INVALID_DATA = -12,
    NDIS_STATUS_INVALID_LENGTH = -13, NDIS_STATUS_FAILURE = -14,
    NDIS_STATUS_BUFFER_TOO_SHORT = -15, NDIS_STATUS_MULTICAST_FULL = -16,
    NDIS_STATUS_HARD_ERRORS = -17, NDIS_STATUS_RESET_IN_PROGRESS = -18,
    NDIS_STATUS_NOT_RESETTABLE = -19, NDIS_STATUS_PENDING = 1,
    NDIS_OBJECT_TYPE_DEFAULT = 1, NDIS_OBJECT_TYPE_TIMER_CHARACTERISTICS,
    NDIS_STATUS_LINK_STATE, NDIS_OBJECT_TYPE_STATUS_INDICATION,
    NDIS_DEFAULT_PORT_NUMBER = 0, NdisPauseFunctionsUnsupported = 0,
    MediaConnectStateConnected = 1, MediaConnectStateDisconnected = 2,
    MediaDuplexStateUnknown = 0, MediaDuplexStateHalf = 1, MediaDuplexStateFull = 2,
    NDIS_LINK_STATE_REVISION_1 = 1, NDIS_STATUS_INDICATION_REVISION_1 = 1,
    NDIS_TIMER_CHARACTERISTICS_REVISION_1 = 1,
    NDIS_STATISTICS_INFO_REVISION_1 = 1,
    NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1 = 1,
    NdisInterruptModerationNotSupported = 1,
    NDIS_LINK_STATE_XMIT_LINK_SPEED_AUTO_NEGOTIATED = 1,
    NDIS_LINK_STATE_RCV_LINK_SPEED_AUTO_NEGOTIATED = 2,
    NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED = 4,
    NDIS_PACKET_TYPE_DIRECTED = 1, NDIS_PACKET_TYPE_MULTICAST = 2,
    NDIS_PACKET_TYPE_ALL_MULTICAST = 4, NDIS_PACKET_TYPE_BROADCAST = 8,
    NDIS_PACKET_TYPE_PROMISCUOUS = 32,
    NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL = 1,
    NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL = 1,
    NDIS_RETURN_FLAGS_DISPATCH_LEVEL = 1,
    NDIS_INDICATE_ALL_NBLS = 0xffffffffu,
    OID_GEN_CURRENT_PACKET_FILTER = 1, OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_INTERRUPT_MODERATION, OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE, OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_TRANSMIT_BLOCK_SIZE, OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_VENDOR_DESCRIPTION, OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_VENDOR_ID, OID_GEN_XMIT_OK, OID_GEN_RCV_OK, OID_GEN_STATISTICS,
    OID_802_3_PERMANENT_ADDRESS, OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST, OID_802_3_MAXIMUM_LIST_SIZE,
    OID_PNP_QUERY_POWER, OID_PNP_SET_POWER,
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV = 1,
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_RCV = 2,
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_RCV = 4,
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT = 8,
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_XMIT = 16,
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_XMIT = 32,
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_RCV = 64,
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_RCV = 128,
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_RCV = 256,
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_XMIT = 512,
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_XMIT = 1024,
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_XMIT = 2048,
    NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV = 4096,
    NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT = 8192,
    NDIS_STATISTICS_FLAGS_VALID_RCV_DISCARDS = 16384,
    NDIS_STATISTICS_FLAGS_VALID_RCV_ERROR = 32768,
    NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR = 65536
};

#define NDIS_SIZEOF_LINK_STATE_REVISION_1 sizeof(NDIS_LINK_STATE)
#define NDIS_SIZEOF_STATUS_INDICATION_REVISION_1 sizeof(NDIS_STATUS_INDICATION)
#define NDIS_SIZEOF_TIMER_CHARACTERISTICS_REVISION_1 sizeof(NDIS_TIMER_CHARACTERISTICS)
#define NDIS_SIZEOF_STATISTICS_INFO_REVISION_1 sizeof(NDIS_STATISTICS_INFO)
#define NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1 sizeof(NDIS_INTERRUPT_MODERATION_PARAMETERS)
#define NET_BUFFER_LIST_NEXT_NBL(n) ((n)->next)
#define NET_BUFFER_LIST_FIRST_NB(n) ((n)->firstNb)
#define NET_BUFFER_LIST_STATUS(n) ((n)->status)
#define NET_BUFFER_NEXT_NB(b) ((b)->next)
#define NET_BUFFER_DATA_LENGTH(b) ((b)->len)
#define NDIS_GET_NET_BUFFER_LIST_CANCEL_ID(n) ((n)->cancelId)
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define NT_SUCCESS(s) ((s) >= 0)
#define _Use_decl_annotations_
#define __forceinline inline
#define UNREFERENCED_PARAMETER(x) (void)(x)
#define TraceLoggingWrite(...) ((void)0)
#define KeMemoryBarrier() (++barriers)
#define RtlZeroMemory(p,n) memset((p),0,(n))
#define RtlCopyMemory(d,s,n) memcpy((d),(s),(n))
#define RtlEqualMemory(a,b,n) (memcmp((a),(b),(n)) == 0)
#define KeSetEvent(p,a,b) ((void)(*(p) = 1))
#define KeClearEvent(p) ((void)(*(p) = 0))
#define KeInitializeEvent(p,t,b) ((void)(*(p) = (b)))
#define KeInitializeMutex(p,t) ((void)(*(p) = 0))
static void WaitObj(int *p);
#define KeWaitForSingleObject(p,...) WaitObj(p)
#define KeReleaseMutex(p,b) assert(--*(p) == 0)
#define KeDelayExecutionThread(m,a,d) do { (void)(m); (void)(a); (void)(d); assert(0); } while (0)
#define KeGetCurrentProcessorNumberEx(p) memset((p),0,sizeof(*(p)))
#define NdisAllocateSpinLock(p) ((void)(*(p) = 0))
#define NdisAcquireSpinLock(p) assert(++*(p) == 1)
#define NdisReleaseSpinLock(p) assert(--*(p) == 0)
#define NdisMSynchronizeWithInterruptEx(h,i,f,a) f(a)
#define NdisMQueueDpcEx(h,i,t,c) ((void)(h),(void)(t))
#define InterlockedCompareExchange(p,v,c) Compare((p),(v),(c))

static unsigned barriers;
static int Compare(volatile int *p, int value, int expected) {
    int old = *p;
    if (old == expected) *p = value;
    return old;
}
static int InterlockedExchange(volatile int *p, int value) {
    int old = *p;
    *p = value;
    return old;
}

#include "gmac-types.inc"
#undef GMAC_TAG
#define GMAC_TAG 1u

static GMAC_ADAPTER adapter;
static void WaitObj(int *p) {
    if (p == &adapter.TxIdle) assert(*p == 1);
    else assert(++*p == 1);
}
static GMAC_DMA_STORAGE storage;
static _Alignas(64) UCHAR buffers[GMAC_COMMON_LENGTH];
static NBL rxNbls[GMAC_RING_SLOTS];
static NB rxNbs[GMAC_RING_SLOTS];
static int irql, timerArmed, pauseCompletes, resetCompletes, lastResetStatus;
static int indicated, sentCompletes, rxIndicated, fenceCalls;
static int reenterDpcOnIndicate;
static PNET_BUFFER_LIST lastRxHead;
static NDIS_TIMER_CHARACTERISTICS timer;
static NDIS_IO_WORKITEM_FUNCTION *linkQueued, *resetQueuedFn;
static PVOID linkCtx, resetCtx;

VOID GmacReturn(NDIS_HANDLE context, PNET_BUFFER_LIST lists, ULONG flags);
VOID GmacDpc(NDIS_HANDLE, PVOID, PVOID, PVOID);
static int KeGetCurrentIrql(void) { return irql; }
static void NdisMPauseComplete(NDIS_HANDLE h) { assert(h == &adapter); ++pauseCompletes; }
static void NdisMResetComplete(NDIS_HANDLE h, NDIS_STATUS s, BOOLEAN addr) {
    assert(h == &adapter && !addr);
    lastResetStatus = s;
    ++resetCompletes;
}
static void NdisMSendNetBufferListsComplete(NDIS_HANDLE h, PNET_BUFFER_LIST nbl, ULONG flags) {
    (void)flags;
    assert(h == &adapter);
    while (nbl) {
        ++sentCompletes;
        nbl = nbl->next;
    }
}
static void NdisMIndicateReceiveNetBufferLists(NDIS_HANDLE h, PNET_BUFFER_LIST head,
    NDIS_PORT_NUMBER port, ULONG count, ULONG flags) {
    (void)port; (void)flags;
    assert(h == &adapter && count > 0);
    lastRxHead = head;
    rxIndicated += (int)count;
    if (reenterDpcOnIndicate) {
        reenterDpcOnIndicate = 0;
        /* Simulate a second concurrent DPC (e.g. ScheduleMediaDrain on another CPU). */
        GmacDpc(&adapter, NULL, NULL, NULL);
        /* Nested DPC finished while outer DPC is still active: must NOT have unmasked! */
        assert(adapter.IrqHeld && adapter.DpcActive == 1);
    }
}
static void NdisMIndicateStatusEx(NDIS_HANDLE h, NDIS_STATUS_INDICATION *p) {
    (void)p;
    assert(h == &adapter);
    ++indicated;
}
static PVOID NdisGetDataBuffer(PNET_BUFFER nb, ULONG len, PVOID storageBuf, ULONG align, ULONG off) {
    (void)align; (void)off;
    assert(len <= nb->len);
    memcpy(storageBuf, nb->data, len);
    return storageBuf;
}
static void NdisQueueIoWorkItem(NDIS_HANDLE work, NDIS_IO_WORKITEM_FUNCTION *fn, PVOID ctx) {
    if (work == adapter.LinkWork) { linkQueued = fn; linkCtx = ctx; }
    else if (work == adapter.ResetWork) { resetQueuedFn = fn; resetCtx = ctx; }
    else assert(0);
}
static void NdisSetTimerObject(NDIS_HANDLE h, LARGE_INTEGER due, int period, PVOID ctx) {
    (void)due; (void)period; (void)ctx;
    assert(h == &timer);
    timerArmed = 1;
}
static void NdisCancelTimerObject(NDIS_HANDLE h) {
    assert(h == &timer);
    timerArmed = 0;
}
static int NdisAllocateTimerObject(NDIS_HANDLE h, NDIS_TIMER_CHARACTERISTICS *p, NDIS_HANDLE *out) {
    assert(h == &adapter);
    timer = *p;
    *out = &timer;
    return NDIS_STATUS_SUCCESS;
}
static int workItemIds[2];
static int nextWorkItem;
static PVOID NdisAllocateIoWorkItem(NDIS_HANDLE h) {
    assert(h == &adapter && nextWorkItem < 2);
    return &workItemIds[nextWorkItem++];
}
static GMAC_ADAPTER *const allocatedAdapter = &adapter;
#define ExAllocatePool2(flags,size,tag) (allocatedAdapter)
static void ReleaseAdapter(GMAC_ADAPTER *a, BOOLEAN freeDma) { (void)a; (void)freeDma; }
static int RegisterAttributes(GMAC_ADAPTER *a) { (void)a; return 0; }
static int AllocateDma(GMAC_ADAPTER *a, PDEVICE_OBJECT pdo) {
    (void)pdo;
    a->Dma = &storage;
    storage.Logical.QuadPart = 0x100000;
    storage.Common = buffers;
    return 0;
}
static int AllocateReceive(GMAC_ADAPTER *a) {
    for (ULONG i = 0; i < GMAC_RING_SLOTS; ++i) {
        rxNbls[i].firstNb = &rxNbs[i];
        a->Rx[i].List = &rxNbls[i];
        a->Rx[i].Loaned = FALSE;
    }
    a->ReceiveSlots = GMAC_RING_SLOTS;
    return 0;
}
static int RegisterInterrupt(GMAC_ADAPTER *a) { a->Interrupt = (NDIS_HANDLE)1; return 0; }

static uint32_t regs[0x1200u / 4u];
static uint16_t phy[32];
static unsigned mmioAccesses, resetStuck, hwFeatureFault;
#define REG(o) regs[(o) / 4u]
static ULONG ReadReg(volatile ULONG *reg) {
    ++mmioAccesses;
    if (hwFeatureFault && reg == &REG(0x0120)) return 0xffffffffu;
    return *reg;
}
static void WriteReg(volatile ULONG *reg, ULONG value) {
    ++mmioAccesses;
    if (reg == &REG(0x1160)) *reg &= ~value;
    else *reg = value;
}
#define READ_REGISTER_ULONG(p) ReadReg((p))
#define WRITE_REGISTER_ULONG(p,v) WriteReg((p),(v))
#define READ_REGISTER_ULONG64(p) (*(p))
#define WRITE_REGISTER_ULONG64(p,v) (*(p) = (v))
#define READ_REGISTER_UCHAR(p) (*(p))
#define WRITE_REGISTER_UCHAR(p,v) (*(p) = (v))
static void KeStallExecutionProcessor(unsigned us) {
    (void)us;
    if (REG(0x0200) & 1u) {
        unsigned r = (REG(0x0200) >> 16) & 31u;
        REG(0x0204) = phy[r];
        REG(0x0200) &= ~1u;
    }
    if (!resetStuck) REG(0x1000) &= ~1u;
}

#include "gmac-hardening.inc"

static EQOS_CONTEXT hw;
static BOOLEAN TestFence(void *u) { (void)u; ++fenceCalls; return FALSE; }
static void TestRelease(void *u) { (void)u; }
static void SetLink(unsigned mbps, int full) {
    phy[2] = 0x7b74;
    phy[3] = 0x4412;
    phy[1] = mbps ? 0x796d : 0x7949;
    phy[4] = 0x01e1;
    phy[5] = mbps == 10 ? (full ? 0x0041 : 0x0021) : (full ? 0x01e1 : 0x00a1);
    phy[9] = 0x0300;
    phy[10] = mbps == 1000 ? (full ? 0x3800 : 0x3400) : 0;
}

static NDIS_STATUS DoSetOid(NDIS_OID oid, void *buf, ULONG len) {
    NDIS_OID_REQUEST req = {0};
    req.RequestType = NdisRequestSetInformation;
    req.DATA.SET_INFORMATION.Oid = oid;
    req.DATA.SET_INFORMATION.InformationBuffer = buf;
    req.DATA.SET_INFORMATION.InformationBufferLength = len;
    return GmacOid(&adapter, &req);
}

static NDIS_STATUS DoQueryOid(NDIS_OID oid, void *buf, ULONG len, ULONG *written) {
    NDIS_OID_REQUEST req = {0};
    req.RequestType = NdisRequestQueryInformation;
    req.DATA.QUERY_INFORMATION.Oid = oid;
    req.DATA.QUERY_INFORMATION.InformationBuffer = buf;
    req.DATA.QUERY_INFORMATION.InformationBufferLength = len;
    NDIS_STATUS st = GmacOid(&adapter, &req);
    if (written) *written = req.DATA.QUERY_INFORMATION.BytesWritten;
    return st;
}

int main(void) {
    (void)SupportedOids;
    GMAC_PLATFORM p = { .IsEqos = 1, .PhyAddr = 1, .CsrClockRange = 4,
        .Mac = {0x02, 0x95, 0xb0, 0xe7, 0xe6, 0x44} };
    hw.Base = (PUCHAR)regs;
    hw.Length = sizeof(regs);
    hw.Csr = (GMAC_CSR_IO){ &hw, EqosRead, EqosWrite, EqosStep };
    GMAC_BACKEND b = { hw.Csr, EqosStart, EqosConfigureLink, EqosInterruptMask,
                       EqosKickTx, EqosKickRx, TestFence, TestRelease };

    /* 1. EqosRead / EqosWrite bounds, alignment & wrapping overflow protection. */
    assert(EqosRead(&hw, 0xFFFFFFFEu) == 0);
    assert(EqosRead(&hw, 0xFFFFFFFCu) == 0);
    assert(EqosRead(&hw, 0x0002u) == 0);
    assert(EqosRead(&hw, sizeof(regs)) == 0);
    EqosWrite(&hw, 0xFFFFFFFEu, 0x12345678u);
    EqosWrite(&hw, 0x0002u, 0x12345678u);

    /* 2. EqosStart FIFO shift safety & 0xFFFFFFFF HW_FEATURE1 rejection. */
    GMAC_LINK up = {1000, 1};
    hwFeatureFault = 1;
    assert(EqosStart(&hw, 0x100000, 0x100400, p.Mac, &up) == STATUS_DEVICE_HARDWARE_ERROR);
    hwFeatureFault = 0;
    REG(0x0120) = (31u << 6) | 31u; /* extreme shift values must fall back safely */
    assert(EqosStart(&hw, 0x100000, 0x100400, p.Mac, &up) == STATUS_SUCCESS);
    REG(0x0120) = (6u << 6) | 6u; /* 8KB TX/RX FIFOs */

    /* 3. Quiesce like GmacAcquireVerifiedBackend, then Attach + Restart at 1 Gbps. */
    assert(GmacEqosStopDma(&hw.Csr) == GmacOk);
    SetLink(1000, 1);
    assert(GmacAttach(&adapter, NULL, &p, &b) == NDIS_STATUS_SUCCESS);
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    assert(REG(0x0008) == 0x10u); /* PM only initially */

    /* 4. Promiscuous mode OID + survival across link-flap & pause/restart. */
    ULONG filter = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_PROMISCUOUS;
    assert(DoSetOid(OID_GEN_CURRENT_PACKET_FILTER, &filter, sizeof(filter)) == NDIS_STATUS_SUCCESS);
    assert(adapter.Promiscuous && REG(0x0008) == 0x11u); /* PM | PR */

    /* Unplug -> replug: EqosStart resets registers, driver must restore PM | PR. */
    SetLink(0, 0);
    assert(GmacRefreshLink(&adapter) == STATUS_SUCCESS && adapter.Link.Mbps == 0);
    SetLink(1000, 1);
    assert(GmacRefreshLink(&adapter) == STATUS_SUCCESS && adapter.Link.Mbps == 1000);
    assert(REG(0x0008) == 0x11u);

    /* 5. Multicast list up to 32 entries, validation & null-buffer safety. */
    UCHAR mcast[33][6];
    for (unsigned i = 0; i < 33; ++i) {
        mcast[i][0] = 0x33; mcast[i][1] = 0x33; mcast[i][2] = 0x00;
        mcast[i][3] = 0x00; mcast[i][4] = 0x00; mcast[i][5] = (UCHAR)(i + 1);
    }
    assert(DoSetOid(OID_802_3_MULTICAST_LIST, mcast, 33 * 6) == NDIS_STATUS_MULTICAST_FULL);
    assert(DoSetOid(OID_802_3_MULTICAST_LIST, mcast, 32 * 6) == NDIS_STATUS_SUCCESS);
    assert(adapter.MulticastCount == 32);
    assert(DoSetOid(OID_802_3_MULTICAST_LIST, NULL, 6) == NDIS_STATUS_INVALID_DATA);
    assert(DoSetOid(OID_802_3_MULTICAST_LIST, NULL, 0) == NDIS_STATUS_SUCCESS);
    assert(adapter.MulticastCount == 0);

    /* 6. RX filter, truncated-frame discard accounting & statistics accuracy. */
    filter = NDIS_PACKET_TYPE_DIRECTED;
    assert(DoSetOid(OID_GEN_CURRENT_PACKET_FILTER, &filter, sizeof(filter)) == NDIS_STATUS_SUCCESS);
    assert(REG(0x0008) == 0x10u);
    GMAC_DESCRIPTOR *rxDesc = (GMAC_DESCRIPTOR *)(buffers + GMAC_RX_DESC_OFFSET);
    /* Slot 0: unwanted multicast frame -> filtered out, 0 RCV_OK, 0 discards. */
    UCHAR *rx0 = buffers + GMAC_RX_DATA_OFFSET + 0 * GMAC_BUFFER_STRIDE;
    memcpy(rx0, mcast[0], 6);
    rxDesc[0].Next = 0x30000040u; /* FD|LD, 64B */
    /* Slot 1: truncated frame (FD=1, LD=0) followed by valid directed frame in slot 2. */
    rxDesc[1].Next = 0x20000040u; /* FD=1, LD=0 */
    UCHAR *rx2 = buffers + GMAC_RX_DATA_OFFSET + 2 * GMAC_BUFFER_STRIDE;
    memcpy(rx2, p.Mac, 6);
    rxDesc[2].Next = 0x30000040u; /* FD|LD, 64B */
    irql = DISPATCH_LEVEL;
    reenterDpcOnIndicate = 1;
    /* Instrument unmask via IrqHeld check: simulate ISR setting IrqHeld before DPC. */
    adapter.IrqHeld = TRUE;
    GmacDpc(&adapter, NULL, NULL, NULL);
    /* Outer DPC finished with DpcActive == 0, so GmacUnmask cleared IrqHeld. */
    assert(!adapter.IrqHeld && adapter.DpcActive == 0);
    assert(rxIndicated == 1);
    ULONG64 rcvOk = 0;
    ULONG written = 0;
    assert(DoQueryOid(OID_GEN_RCV_OK, &rcvOk, sizeof(rcvOk), &written) == NDIS_STATUS_SUCCESS);
    assert(written == 8 && rcvOk == 1 && adapter.RxCounters.Discards == 1);
    GmacReturn(&adapter, lastRxHead, NDIS_RETURN_FLAGS_DISPATCH_LEVEL);
    assert(adapter.Drain.Receives == 0);
    irql = PASSIVE_LEVEL;

    /* 7. OID_PNP_QUERY_POWER & OID_PNP_SET_POWER must always succeed per WDK. */
    NDIS_DEVICE_POWER_STATE pwr = NdisDeviceStateD3;
    assert(DoQueryOid(OID_PNP_QUERY_POWER, &pwr, 2, NULL) == NDIS_STATUS_SUCCESS);
    NDIS_DEVICE_POWER_STATE badPwr = (NDIS_DEVICE_POWER_STATE)9;
    assert(DoQueryOid(OID_PNP_QUERY_POWER, &badPwr, sizeof(badPwr), NULL) == NDIS_STATUS_SUCCESS);
    assert(DoQueryOid(OID_PNP_QUERY_POWER, &pwr, sizeof(pwr), NULL) == NDIS_STATUS_SUCCESS);
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, 2) == NDIS_STATUS_SUCCESS && !adapter.LowPower);
    assert(DoSetOid(OID_PNP_SET_POWER, &badPwr, sizeof(badPwr)) == NDIS_STATUS_SUCCESS && !adapter.LowPower);

    /* 7a. Canonical NDIS suspend/resume order: Pause -> D3 -> D0 -> Restart. */
    filter = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_PROMISCUOUS;
    assert(DoSetOid(OID_GEN_CURRENT_PACKET_FILTER, &filter, sizeof(filter)) == NDIS_STATUS_SUCCESS);
    assert(GmacPause(&adapter, NULL) == NDIS_STATUS_SUCCESS && adapter.Drain.Phase == GmacPaused);
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    assert(adapter.LowPower && !adapter.Accessible && adapter.Drain.Phase == GmacPaused &&
        adapter.Drain.DmaSafe && !adapter.Faulted);
    unsigned mmioBefore = mmioAccesses;
    int fenceBefore = fenceCalls;
    irql = DISPATCH_LEVEL;
    timer.TimerFunction(NULL, &adapter, NULL, NULL);
    irql = PASSIVE_LEVEL;
    assert(linkQueued == NULL && mmioAccesses == mmioBefore);
    BOOLEAN addrReset = TRUE;
    assert(GmacReset(&adapter, &addrReset) == NDIS_STATUS_NOT_RESETTABLE);
    assert(mmioAccesses == mmioBefore && fenceCalls == fenceBefore);
    /* Simulate register loss in D3, resume D0 (must remain Paused), then Restart. */
    REG(0x0000) = 0;
    REG(0x0008) = 0;
    pwr = NdisDeviceStateD0;
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    assert(!adapter.LowPower && adapter.Accessible && adapter.Drain.Phase == GmacPaused);
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    assert(adapter.Drain.Phase == GmacRunning && adapter.Rings.Accepting && timerArmed);
    assert((REG(0x0000) & 3u) == 3u && REG(0x0008) == 0x11u);

    /* 7b. Direct Running -> D3 -> D0 without prior Pause + D3 -> Pause -> D0 -> Restart. */
    pwr = NdisDeviceStateD3;
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    assert(adapter.LowPower && !adapter.Accessible && !timerArmed && adapter.Drain.DmaSafe && !adapter.Faulted);
    REG(0x0000) = 0;
    REG(0x0008) = 0;
    pwr = NdisDeviceStateD0;
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    assert(!adapter.LowPower && adapter.Accessible && timerArmed);
    assert(adapter.Drain.Phase == GmacRunning && adapter.Rings.Accepting);
    assert((REG(0x0000) & 3u) == 3u && REG(0x0008) == 0x11u);

    pwr = NdisDeviceStateD3;
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    mmioBefore = mmioAccesses;
    fenceBefore = fenceCalls;
    assert(GmacPause(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    assert(mmioAccesses == mmioBefore && fenceCalls == fenceBefore && !adapter.Faulted && adapter.Drain.DmaSafe);
    pwr = NdisDeviceStateD0;
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    assert(adapter.Drain.Phase == GmacPaused);
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    assert(adapter.Drain.Phase == GmacRunning && REG(0x0008) == 0x11u);

    /* 8. ResetWorker: unplugged EQoS skips SWR; stuck SWR with link fails cleanly to GmacPaused. */
    SetLink(0, 0);
    assert(GmacRefreshLink(&adapter) == STATUS_SUCCESS);
    resetStuck = 1;
    assert(GmacReset(&adapter, &addrReset) == NDIS_STATUS_PENDING && resetQueuedFn != NULL);
    resetQueuedFn(resetCtx, adapter.ResetWork);
    resetQueuedFn = NULL;
    assert(lastResetStatus == NDIS_STATUS_SUCCESS && adapter.Drain.Phase == GmacRunning && timerArmed);

    /* Now bring link up, then stick SWR: ResetWorker fails, indicates disconnect, leaves GmacPaused. */
    resetStuck = 0;
    SetLink(1000, 1);
    assert(GmacRefreshLink(&adapter) == STATUS_SUCCESS && adapter.Link.Mbps == 1000);
    resetStuck = 1;
    assert(GmacReset(&adapter, &addrReset) == NDIS_STATUS_PENDING && resetQueuedFn != NULL);
    resetQueuedFn(resetCtx, adapter.ResetWork);
    resetQueuedFn = NULL;
    assert(lastResetStatus == NDIS_STATUS_HARD_ERRORS && adapter.Drain.Phase == GmacPaused &&
        adapter.Link.Mbps == 0);
    assert(resetCompletes == 2 && pauseCompletes == 0 && indicated >= 5 && linkCtx == NULL);
    resetStuck = 0;
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS && adapter.Drain.Phase == GmacRunning);

    /* 9. GmacCancelSend wakes remaining queued NBLs when active TxList completes immediately. */
    NBL n1 = {0}, n2 = {0};
    NB b2 = { .len = 60 };
    memset(b2.data, 0xaa, 60);
    n1.cancelId = (PVOID)1;
    n2.firstNb = &b2;
    n2.cancelId = (PVOID)2;
    adapter.TxList = &n1;
    adapter.TxNext = NULL;
    adapter.Drain.Sends = 2;
    Append(&adapter.Queue, &n2);
    sentCompletes = 0;
    GmacCancelSend(&adapter, (PVOID)1);
    assert(sentCompletes == 1 && n1.status == NDIS_STATUS_SEND_ABORTED);
    assert(adapter.TxList == &n2 && adapter.Rings.TxUsed == 1);
    /* Clean up in-flight n2 via Pause. */
    assert(GmacPause(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    assert(adapter.Drain.Sends == 0 && !adapter.Rings.TxUsed);

    /* 10. Surprise removal prevents D0 resume from touching MMIO; Shutdown closes admission. */
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    GmacShutdown(&adapter, NdisShutdownPowerOff);
    assert(!adapter.Accessible && !adapter.Rings.Accepting && !timerArmed);

    adapter.Accessible = TRUE;
    NET_DEVICE_PNP_EVENT ev = { NdisDevicePnPEventSurpriseRemoved };
    GmacPnpEvent(&adapter, &ev);
    assert(adapter.SurpriseRemoved && !adapter.Accessible);
    adapter.LowPower = TRUE;
    mmioBefore = mmioAccesses;
    pwr = NdisDeviceStateD0;
    assert(DoSetOid(OID_PNP_SET_POWER, &pwr, sizeof(pwr)) == NDIS_STATUS_SUCCESS);
    assert(!adapter.Accessible && mmioAccesses == mmioBefore);

    puts("PASS: A7A EQoS D0-D3 power, promiscuous/multicast, DPC race, reset recovery and MMIO hardening");
    return 0;
}
"""


def main():
    adapter = (GMAC / "gmac_adapter.c").read_text()
    platform = (GMAC / "gmac_platform.c").read_text()
    datapath = (GMAC / "gmac_datapath.c").read_text()
    # Keep the production transitions, MMIO sequencing and OID indications.
    # Only OS callbacks, register I/O and packet allocation are simulated.
    types = section((GMAC / "gmac_adapter.h").read_text(), "typedef struct {", "// Consumes")
    types += section((GMAC / "gmac_internal.h").read_text(), "#define GMAC_TAG", "/* gmac_datapath.c */")
    pieces = [
        section(platform, "#define EQOS_MAC_CONFIGURATION", "static BOOLEAN EqosFence"),
        section(datapath, "void GmacCompleteOne(", "static void ReapTx("),
        section(datapath, "void GmacCancelTx(", "static BOOLEAN ReceiveFilter("),
        section(adapter, "static void PublishBarrier(", "static NDIS_IO_WORKITEM_FUNCTION ResetWorker;"),
        section(adapter, "static NDIS_IO_WORKITEM_FUNCTION LinkPollWorker;", "static void ReleaseAdapter("),
        section(adapter, "NDIS_STATUS GmacAttach("),
    ]
    hardening_pieces = [
        section(platform, "#define EQOS_MAC_CONFIGURATION", "static BOOLEAN EqosFence"),
        section(datapath, "static void CopyToDma("),
        section(adapter, "static void PublishBarrier(", "static NDIS_STATUS AllocateDma("),
        section(adapter, "static NDIS_IO_WORKITEM_FUNCTION LinkPollWorker;", "static void ReleaseAdapter("),
        section(adapter, "NDIS_STATUS GmacAttach("),
    ]
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        (tmp / "gmac-types.inc").write_text(types)
        (tmp / "gmac-link.inc").write_text("\n".join(pieces))
        (tmp / "gmac-hardening.inc").write_text("\n".join(hardening_pieces))
        (tmp / "gmac-hardening.c").write_text(HARDENING_HARNESS)
        cc = shlex.split(os.environ.get("CC") or "cc")

        out_link = tmp / "gmac-link"
        subprocess.run([
            *cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
            "-I", str(GMAC), "-I", str(tmp), str(Path(__file__).with_name("gmac-link.c")),
            str(GMAC / "gmac_core.c"), "-o", str(out_link),
        ], check=True)
        subprocess.run([out_link], check=True, timeout=30)

        out_hard = tmp / "gmac-hardening"
        subprocess.run([
            *cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
            "-I", str(GMAC), "-I", str(tmp), str(tmp / "gmac-hardening.c"),
            str(GMAC / "gmac_core.c"), "-o", str(out_hard),
        ], check=True)
        subprocess.run([out_hard], check=True, timeout=30)


if __name__ == "__main__":
    main()

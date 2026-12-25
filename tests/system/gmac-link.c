/* SPDX-License-Identifier: GPL-2.0-or-later */
/* test-gmac-link.py provides the original driver functions and layout. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "gmac_core.h"
#include "gmac_drain.h"
#include "gmac_media.h"

typedef int BOOLEAN, NDIS_STATUS, NTSTATUS, LONG, KEVENT, KMUTEX, NDIS_SPIN_LOCK;
typedef uint32_t ULONG;
typedef uint64_t ULONG64, ULONGLONG, KAFFINITY;
typedef int64_t LONGLONG;
typedef unsigned char UCHAR, *PUCHAR;
typedef void VOID, *PVOID, *NDIS_HANDLE, *PDMA_ADAPTER, *PDEVICE_OBJECT, *PMDL;
typedef void *PNDIS_MINIPORT_PAUSE_PARAMETERS, *PNDIS_MINIPORT_RESTART_PARAMETERS;
typedef struct { LONGLONG QuadPart; } PHYSICAL_ADDRESS, LARGE_INTEGER;
typedef struct { int Group, Number; } PROCESSOR_NUMBER;
typedef struct { int Group; KAFFINITY Mask; } GROUP_AFFINITY;
typedef struct Nbl { struct Nbl *next; int status; } NBL, *PNET_BUFFER_LIST;
typedef PVOID PNET_BUFFER;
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
typedef void NDIS_IO_WORKITEM_FUNCTION(PVOID, NDIS_HANDLE);
typedef void NDIS_TIMER_FUNCTION(PVOID, PVOID, PVOID, PVOID);
typedef struct {
    HEADER Header;
    unsigned AllocationTag;
    NDIS_TIMER_FUNCTION *TimerFunction;
    PVOID FunctionContext;
} NDIS_TIMER_CHARACTERISTICS;

enum {
    FALSE = 0, TRUE = 1, PASSIVE_LEVEL = 0, STATUS_SUCCESS = 0, NDIS_STATUS_SUCCESS = 0,
    STATUS_INVALID_DEVICE_STATE = -1, STATUS_DEVICE_NOT_READY = -2, STATUS_UNSUCCESSFUL = -3,
    STATUS_IO_TIMEOUT = -4, STATUS_DEVICE_HARDWARE_ERROR = -5, NDIS_STATUS_RESOURCES = -6,
    NDIS_STATUS_SEND_ABORTED = -7, NDIS_STATUS_NOT_SUPPORTED = -8, NDIS_STATUS_PENDING = 1,
    NDIS_OBJECT_TYPE_DEFAULT, NDIS_OBJECT_TYPE_TIMER_CHARACTERISTICS, NDIS_STATUS_LINK_STATE,
    NDIS_OBJECT_TYPE_STATUS_INDICATION, NDIS_DEFAULT_PORT_NUMBER = 0, NdisPauseFunctionsUnsupported,
    MediaConnectStateConnected, MediaConnectStateDisconnected, MediaDuplexStateUnknown,
    MediaDuplexStateFull, MediaDuplexStateHalf, NDIS_LINK_STATE_REVISION_1 = 1,
    NDIS_STATUS_INDICATION_REVISION_1 = 1, NDIS_TIMER_CHARACTERISTICS_REVISION_1 = 1,
    NDIS_LINK_STATE_XMIT_LINK_SPEED_AUTO_NEGOTIATED = 1,
    NDIS_LINK_STATE_RCV_LINK_SPEED_AUTO_NEGOTIATED = 2,
    NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED = 4
};
#define NDIS_SIZEOF_LINK_STATE_REVISION_1 sizeof(NDIS_LINK_STATE)
#define NDIS_SIZEOF_STATUS_INDICATION_REVISION_1 sizeof(NDIS_STATUS_INDICATION)
#define NDIS_SIZEOF_TIMER_CHARACTERISTICS_REVISION_1 sizeof(NDIS_TIMER_CHARACTERISTICS)
#define NET_BUFFER_LIST_STATUS(n) ((n)->status)
#define NDIS_GET_NET_BUFFER_LIST_CANCEL_ID(n) ((PVOID)(n))
#define NT_SUCCESS(s) ((s) >= 0)
#define _Use_decl_annotations_
#define __forceinline inline
#define UNREFERENCED_PARAMETER(x) (void)(x)
#define TraceLoggingWrite(...) ((void)0)
#define KeMemoryBarrier() ((void)0)
#define RtlZeroMemory(p,n) memset((p),0,(n))
#define KeSetEvent(p,a,b) ((void)(*(p) = 1))
#define KeClearEvent(p) ((void)(*(p) = 0))
#define KeInitializeEvent(p,t,b) ((void)(*(p) = (b)))
#define KeInitializeMutex(p,t) ((void)(*(p) = 0))
#define KeWaitForSingleObject(p,...) assert(++*(p) == 1)
#define KeReleaseMutex(p,b) assert(--*(p) == 0)
#define KeGetCurrentProcessorNumberEx(p) memset((p),0,sizeof(*(p)))
#define NdisAllocateSpinLock(p) ((void)(*(p) = 0))
#define NdisAcquireSpinLock(p) assert(++*(p) == 1)
#define NdisReleaseSpinLock(p) assert(--*(p) == 0)
#define NdisMPauseComplete(h) assert(0)
#define NdisMSynchronizeWithInterruptEx(h,i,f,a) f(a)
#define NdisMQueueDpcEx(h,i,t,c) ((void)(h),(void)(t))
#define InterlockedCompareExchange(p,v,c) Compare((p),(v),(c))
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
static GMAC_DMA_STORAGE storage;
static _Alignas(64) UCHAR buffers[GMAC_COMMON_LENGTH];
static int irql, failWork, failTimer, registered, releases, allocated, timerArmed;
static int pending, indicated, completed, timerStarts;
static NDIS_LINK_STATE last;
static NDIS_TIMER_CHARACTERISTICS timer;
static NDIS_IO_WORKITEM_FUNCTION *queued;
static PVOID queuedContext;

static void Append(GMAC_NBL_CHAIN *c, NBL *nbl) {
    nbl->next = NULL;
    if (c->Tail) c->Tail->next = nbl;
    else c->Head = nbl;
    c->Tail = nbl;
    ++c->Count;
}
static NBL *Pop(GMAC_NBL_CHAIN *c) {
    NBL *n = c->Head;
    if (n) {
        c->Head = n->next;
        if (!c->Head) c->Tail = NULL;
        --c->Count;
    }
    return n;
}
static void GmacCompleteSends(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done, BOOLEAN accepted) {
    assert(accepted && !a->Lock && !a->MediaGate);
    assert(a->Drain.Sends >= done->Count);
    a->Drain.Sends -= done->Count;
    completed += done->Count;
}
static void GmacMask(GMAC_ADAPTER *a) { a->Backend.InterruptMask(a->Backend.Csr.Context, 0); }
static void GmacUnmask(GMAC_ADAPTER *a) {
    if (a->IrqRunning) a->Backend.InterruptMask(a->Backend.Csr.Context, GMAC_IRQS);
}

static void NdisMIndicateStatusEx(NDIS_HANDLE handle, NDIS_STATUS_INDICATION *p) {
    assert(handle == &adapter && !adapter.Lock && !adapter.MediaGate);
    assert(p->StatusCode == NDIS_STATUS_LINK_STATE && p->StatusBufferSize == sizeof(last));
    assert(p->SourceHandle == handle && p->PortNumber == 0);
    last = *(NDIS_LINK_STATE *)p->StatusBuffer;
    ++indicated;
}
static int KeGetCurrentIrql(void) { return irql; }
static void NdisQueueIoWorkItem(NDIS_HANDLE work, NDIS_IO_WORKITEM_FUNCTION *fn, PVOID ctx) {
    assert(irql && work == adapter.LinkWork && !pending);
    queued = fn;
    queuedContext = ctx;
    ++pending;
}
static void NdisSetTimerObject(NDIS_HANDLE handle, LARGE_INTEGER due, int period, PVOID ctx) {
    assert(handle == &timer && due.QuadPart < 0 && period > 0 && period <= 2000);
    assert(!timerArmed && (!ctx || ctx == timer.FunctionContext));
    ++timerStarts;
    timerArmed = 1;
}
void NdisCancelTimerObject(NDIS_HANDLE handle) {
    assert(handle == &timer && !irql);
    timerArmed = 0;
}
static int NdisAllocateTimerObject(NDIS_HANDLE h, NDIS_TIMER_CHARACTERISTICS *params, NDIS_HANDLE *out) {
    assert(h == &adapter);
    if (failTimer) return NDIS_STATUS_RESOURCES;
    timer = *params;
    *out = &timer;
    return NDIS_STATUS_SUCCESS;
}
static PVOID NdisAllocateIoWorkItem(NDIS_HANDLE h) {
    assert(h == &adapter);
    return ++allocated == failWork ? NULL : &allocated;
}
static GMAC_ADAPTER *const allocatedAdapter = &adapter;
#define ExAllocatePool2(flags,size,tag) (allocatedAdapter)
static void ReleaseAdapter(GMAC_ADAPTER *a, BOOLEAN freeDma) {
    assert(a == &adapter && freeDma);
    ++releases;
}
static int RegisterAttributes(GMAC_ADAPTER *a) { assert(a == &adapter); registered++; return 0; }
static int AllocateDma(GMAC_ADAPTER *a, PDEVICE_OBJECT pdo) {
    (void)pdo;
    a->Dma = &storage;
    storage.Logical.QuadPart = 0x100000;
    storage.Common = buffers;
    return 0;
}
static int AllocateReceive(GMAC_ADAPTER *a) { return a == &adapter ? 0 : -1; }
static int RegisterInterrupt(GMAC_ADAPTER *a) { return a == &adapter ? 0 : -1; }

/* Model only the register behavior used by the real EQoS backend. */
static uint32_t regs[0x1200u / 4u];
static uint16_t phy[32], firstBmsr, finalBmsr;
static unsigned bmsrReads, txTails, rxTails, stopWrites, mdioReads, failReg = 32;
static int pauseAtSample, resetStuck;
#define REG(o) regs[(o) / 4u]
#define READ_REGISTER_ULONG(p) (*(p))
#define WRITE_REGISTER_ULONG(p,v) WriteReg((p),(v))
static void WriteReg(volatile ULONG *reg, ULONG value) {
    if (reg == &REG(0)) {
        if ((*reg ^ value) & 0xe000u) assert(!(*reg & 3u) && !(value & 3u));
        if ((*reg & 3u) && !(value & 3u)) ++stopWrites;
    }
    if (reg == &REG(0x0200)) {
        assert(!irql && !adapter.Lock && adapter.MediaGate);
        assert(((value >> 21) & 31) == 1u);
        ++mdioReads;
    }
    if (reg == &REG(0x1120)) ++txTails;
    if (reg == &REG(0x1128)) ++rxTails;
    if (reg == &REG(0x1160)) *reg &= ~value;
    else *reg = value;
}
static void KeStallExecutionProcessor(unsigned us) {
    assert(us && !irql && !adapter.Lock);
    if (REG(0x0200) & 1u) {
        unsigned reg = (REG(0x0200) >> 16) & 31u;
        if (reg == failReg) return;
        REG(0x0204) = phy[reg];
        if (reg == 1) {
            ++bmsrReads;
            if (bmsrReads == 1) REG(0x0204) = firstBmsr;
            if (bmsrReads == 3 && finalBmsr) REG(0x0204) = finalBmsr;
        }
        REG(0x0200) &= ~1u;
        if (pauseAtSample) {
            GmacOpenPause(&adapter.Drain);
            pauseAtSample = 0;
        }
    }
    if (!resetStuck) REG(0x1000) &= ~1u;
}
#include "gmac-link.inc"

static EQOS_CONTEXT hw;
static BOOLEAN Fence(void *unused) { (void)unused; return FALSE; }
static void Release(void *unused) { (void)unused; }
static int Attach(void) {
    GMAC_PLATFORM p = { .IsEqos = 1, .PhyAddr = 1, .CsrClockRange = 4,
        .Mac = {2, 0x95, 0xb0, 0xe7, 0xe6, 0x44} };
    hw.Base = (PUCHAR)regs;
    hw.Length = sizeof(regs);
    hw.Csr = (GMAC_CSR_IO){ &hw, EqosRead, EqosWrite, EqosStep };
    GMAC_BACKEND b = { hw.Csr, EqosStart, EqosConfigureLink, EqosInterruptMask,
                       EqosKickTx, EqosKickRx, Fence, Release };
    allocated = 0;
    return GmacAttach(&adapter, NULL, &p, &b);
}
static void Tick(void) {
    assert(timerArmed && timer.FunctionContext == &adapter && timer.TimerFunction);
    irql = 2;
    timer.TimerFunction(NULL, timer.FunctionContext, NULL, NULL);
    timer.TimerFunction(NULL, timer.FunctionContext, NULL, NULL);
    irql = 0;
    assert(pending == 1 && adapter.LinkWorkQueued == 1);
    pending = 0;
    bmsrReads = 0;
    queued(queuedContext, adapter.LinkWork);
    assert(!adapter.LinkWorkQueued && !adapter.LinkUpdating);
}
static void Advertise(unsigned speed, int full) {
    phy[1] = speed ? 0x796d : 0x7949;
    firstBmsr = speed ? 0x7969 : 0x7949;
    phy[4] = 0x01e1;
    phy[5] = speed == 10 ? (full ? 0x0041 : 0x0021) : (full ? 0x01e1 : 0x00a1);
    phy[9] = 0x0300;
    phy[10] = speed == 1000 ? (full ? 0x3800 : 0x3400) : 0;
}
static void Expect(unsigned speed, int full, int count) {
    assert(indicated == count && adapter.Link.Mbps == speed);
    assert(!adapter.Lock && !adapter.MediaGate && !adapter.Drain.Upcalls);
    if (!speed) {
        assert(!adapter.IrqRunning && !adapter.Rings.Accepting && !REG(0x1134));
        assert(!(REG(0) & 3u) && !(REG(0x1104) & 1u) && !(REG(0x1108) & 1u));
        if (count) {
            assert(last.MediaConnectState == MediaConnectStateDisconnected);
            assert(last.MediaDuplexState == MediaDuplexStateUnknown && !last.XmitLinkSpeed && !last.RcvLinkSpeed);
        }
        return;
    }
    unsigned bits = speed == 10 ? 0x8000u : speed == 100 ? 0xc000u : 0u;
    if (full) bits |= 0x2000u;
    assert((REG(0) & 0x30e003u) == (0x300003u | bits));
    assert(adapter.Link.FullDuplex == full && adapter.IrqRunning && adapter.Rings.Accepting);
    assert(REG(0x1134) && (REG(0x1104) & 1u) && (REG(0x1108) & 1u));
    assert(last.MediaConnectState == MediaConnectStateConnected);
    assert(last.MediaDuplexState == (unsigned)(full ? MediaDuplexStateFull : MediaDuplexStateHalf));
    assert(last.XmitLinkSpeed == speed * 1000000ull && last.RcvLinkSpeed == last.XmitLinkSpeed);
    assert(last.AutoNegotiationFlags == 7);
    assert(REG(0x1120) == hw.TxDescBase + ((adapter.Rings.TxHead + adapter.Rings.TxUsed) % 64) * 16);
    assert(REG(0x1128) == hw.RxDescBase + ((adapter.Rings.RxHead + 63) % 64) * 16);
}

int main(void) {
    phy[2] = 0x7b74;
    phy[3] = 0x4412;
    failWork = 2;
    assert(Attach() == NDIS_STATUS_RESOURCES && releases == 1);
    failWork = 0;
    failTimer = 1;
    assert(Attach() == NDIS_STATUS_RESOURCES && releases == 2);
    failTimer = 0;
    assert(Attach() == NDIS_STATUS_SUCCESS && registered == 3);

    /* Boot unplugged. A missing PHY clock must not stall DMA software reset. */
    Advertise(0, 0);
    resetStuck = 1;
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS);
    assert(timerArmed && timerStarts == 1);
    Expect(0, 0, 0);
    Tick();
    assert(bmsrReads == 2);
    Expect(0, 0, 0);
    Advertise(1000, 1);
    phy[1] &= ~0x20u;
    Tick();
    Expect(0, 0, 0);
    Advertise(1000, 1);
    finalBmsr = 0x7949;
    Tick();
    Expect(0, 0, 0);
    finalBmsr = 0;
    Tick(); /* reset times out; retry the same up state */
    Expect(0, 0, 0);
    resetStuck = 0;
    Tick();
    assert(bmsrReads == 3 && txTails && rxTails);
    Expect(1000, 1, 1);
    unsigned txBefore = txTails, rxBefore = rxTails;
    Tick();
    assert(txTails == txBefore && rxTails == rxBefore);
    Expect(1000, 1, 1);

    /* A short MDIO timeout while reading gigabit abilities must not imply 100M. */
    failReg = 10;
    Tick();
    Expect(1000, 1, 1);
    failReg = 32;
    Tick();
    Expect(1000, 1, 1);

    NBL active = {0}, waiting = {0};
    adapter.TxList = &active;
    Append(&adapter.Queue, &waiting);
    adapter.Drain.Sends = 2;
    assert(GmacTxQueue(&adapter.Rings, 64, 1) == GmacOk);
    Advertise(0, 0);
    Tick();
    Expect(0, 0, 2);
    assert(!adapter.Rings.TxUsed && completed == 2 && !adapter.Drain.Sends);
    assert(active.status == NDIS_STATUS_SEND_ABORTED && waiting.status == NDIS_STATUS_SEND_ABORTED);
    Tick();
    assert(completed == 2 && indicated == 2);

    Advertise(100, 1);
    Tick();
    Expect(100, 1, 3);
    assert(adapter.Rings.Rx[0].Next & 0x80000000u);
    /* Advance the ring indices and verify that live changes re-kick current tails. */
    adapter.Rings.TxHead = 63;
    adapter.Rings.RxHead = 7;
    adapter.TxList = &active;
    adapter.Drain.Sends = 1;
    assert(GmacTxQueue(&adapter.Rings, 64, 64) == GmacOk);
    static const unsigned speeds[] = {1000, 1000, 100, 10, 10, 1000};
    static const int duplex[] = {1, 0, 0, 1, 0, 1};
    for (unsigned i = 0; i < sizeof(speeds) / sizeof(speeds[0]); ++i) {
        Advertise(speeds[i], duplex[i]);
        txBefore = txTails;
        rxBefore = rxTails;
        unsigned stopped = stopWrites;
        Tick();
        Expect(speeds[i], duplex[i], 4 + (int)i);
        assert(txTails == txBefore + 1 && rxTails == rxBefore + 1 && stopWrites == stopped + 1);
        assert(adapter.Rings.TxUsed == 1 && adapter.Rings.Pending[63].Cookie == 64);
        assert(adapter.Rings.TxHead == 63 && adapter.Rings.RxHead == 7);
    }

    /* A failed DMA stop cannot give a still-owned descriptor back to the CPU. */
    REG(0x100c) = 0x1100;
    Advertise(0, 0);
    Tick();
    assert(!adapter.Drain.DmaSafe && adapter.Rings.TxUsed == 1 && completed == 3);
    Expect(0, 0, 10);
    REG(0x100c) = 0;
    Tick();
    assert(adapter.Drain.DmaSafe && !adapter.Rings.TxUsed && completed == 3);
    Advertise(1000, 1);
    Tick();
    Expect(1000, 1, 11);
    phy[2] = 0xffff;
    Tick(); Tick();
    Expect(1000, 1, 11);
    Tick();
    Expect(0, 0, 12);
    phy[2] = 0x7b74;
    Tick();
    Expect(1000, 1, 13);

    /* Pause racing the MDIO reads must suppress stale indications. */
    Advertise(100, 1);
    pauseAtSample = 1;
    Tick();
    assert(indicated == 13 && adapter.Link.Mbps == 1000);
    assert(GmacPause(&adapter, NULL) == NDIS_STATUS_SUCCESS && !timerArmed);
    unsigned reads = mdioReads;
    timer.TimerFunction(NULL, timer.FunctionContext, NULL, NULL);
    assert(!pending && reads == mdioReads);
    assert(GmacRestart(&adapter, NULL) == NDIS_STATUS_SUCCESS && timerStarts == 2);
    Expect(100, 1, 14);
    adapter.Accessible = FALSE;
    timer.TimerFunction(NULL, timer.FunctionContext, NULL, NULL);
    assert(!pending);
    puts("PASS: A7A EQoS hotplug, 10/100/1000 full/half, rings, NDIS, MDIO errors and pause");
    return 0;
}

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for sunxi_mmc lifecycle, recovery, PIO/DMA error paths, hotplug, and voltage switch."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "drivers/sunxi_mmc"
smhc = (root / "smhc.h").read_text()
driver = (root / "driver.c").read_text()
requests = (root / "requests.inc").read_text()
uhs = (root / "uhs.inc").read_text()
platform = (root / "platform.c").read_text()


def part(src: str, start: str, stop: str) -> str:
    pos = src.index(start)
    return src[pos:src.index(stop, pos)]


preamble = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UCHAR, *PUCHAR;
typedef uint16_t USHORT;
typedef uint32_t ULONG, *PULONG;
typedef int32_t LONG, *PLONG;
typedef uint64_t ULONGLONG;
typedef int64_t LONGLONG, LONG64;
typedef size_t SIZE_T;
typedef char CHAR, *PCHAR;
typedef const char *PCSTR;
typedef int NTSTATUS, BOOLEAN;
typedef BOOLEAN *PBOOLEAN;
typedef void VOID, *PVOID;
typedef UCHAR KIRQL;
typedef struct { LONGLONG QuadPart; } PHYSICAL_ADDRESS, LARGE_INTEGER;
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID;

#define TRUE 1
#define FALSE 0
#define PASSIVE_LEVEL 0
#define APC_LEVEL 1
#define DISPATCH_LEVEL 2
#define KernelMode 0
#define MAXULONG UINT32_MAX
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_PENDING 259
#define STATUS_NOT_SUPPORTED (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define STATUS_INVALID_BUFFER_SIZE (-3)
#define STATUS_INVALID_DEVICE_STATE (-4)
#define STATUS_DEVICE_CONFIGURATION_ERROR (-5)
#define STATUS_DEVICE_BUSY (-6)
#define STATUS_IO_DEVICE_ERROR (-7)
#define STATUS_IO_TIMEOUT (-8)
#define STATUS_CRC_ERROR (-9)
#define STATUS_NO_MEDIA_IN_DEVICE (-10)
#define STATUS_DELETE_PENDING (-11)
#define STATUS_CANCELLED (-12)
#define STATUS_DEVICE_DATA_ERROR (-13)
#define STATUS_NOT_FOUND (-14)

#define _In_
#define _Out_
#define _Inout_
#define _Inout_opt_
#define _In_opt_
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof(*(a)))
#define FIELD_OFFSET(t, f) offsetof(t, f)
#define CONTAINING_RECORD(p, t, f) ((t *)((UCHAR *)(p) - offsetof(t, f)))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlMoveMemory(d, s, n) memmove((d), (s), (n))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define KeMemoryBarrier() __sync_synchronize()
#define TraceLoggingWrite(...) ((void)0)
#define TraceLoggingProviderEnabled(...) 0
#define C_ASSERT(x) _Static_assert(x, #x)
#define MMC_DBG_SLOT 0
#define MMC_DBG_OK() 0
#define MMC_MAX_BLOCK_SIZE 512
#define MMC_MAX_BLOCKS 4096
#define MMC_MAX_DATA (MMC_MAX_BLOCK_SIZE * MMC_MAX_BLOCKS)
#define MMC_ACPI_PATH 128

static inline LONG InterlockedOr(volatile LONG *p, LONG v) { return __sync_fetch_and_or(p, v); }
static inline LONG InterlockedAnd(volatile LONG *p, LONG v) { return __sync_fetch_and_and(p, v); }
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { return __sync_lock_test_and_set(p, v); }
static inline LONG InterlockedIncrement(volatile LONG *p) { return __sync_add_and_fetch(p, 1); }
static inline LONG64 InterlockedOr64(volatile LONG64 *p, LONG64 v) { return __sync_fetch_and_or(p, v); }
static inline LONG64 InterlockedAnd64(volatile LONG64 *p, LONG64 v) { return __sync_fetch_and_and(p, v); }
static inline LONG64 InterlockedExchange64(volatile LONG64 *p, LONG64 v) { return __sync_lock_test_and_set(p, v); }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 x, LONG64 c) {
    return __sync_val_compare_and_swap(p, c, x);
}

typedef int KSPIN_LOCK;
typedef struct { int armed; LONGLONG due; } KTIMER;
typedef struct { int queued; } KDPC, *PKDPC;
typedef struct { int armed; LONGLONG due; int deleted; } EX_TIMER, *PEX_TIMER;
typedef struct { int dummy; } DEVICE_OBJECT, *PDEVICE_OBJECT;

typedef struct {
    USHORT Size;
    USHORT Version;
    PVOID Context;
    VOID (*InterfaceReference)(PVOID);
    VOID (*InterfaceDereference)(PVOID);
} INTERFACE, *PINTERFACE;

typedef struct {
    INTERFACE Header;
    NTSTATUS (*SetVoltage)(PVOID, ULONG, ULONG);
} SUNXI_GPIO_VOLTAGE_INTERFACE;

typedef struct {
    INTERFACE Header;
    NTSTATUS (*ReadPin)(PVOID, ULONG, ULONG, PBOOLEAN);
} SUNXI_GPIO_PIN_INTERFACE;

typedef struct {
    INTERFACE Header;
    NTSTATUS (*Get)(PVOID, PCSTR, ULONG *);
    NTSTATUS (*Enable)(PVOID, ULONG);
    NTSTATUS (*Disable)(PVOID, ULONG);
    NTSTATUS (*SetVoltage)(PVOID, ULONG, ULONG);
    NTSTATUS (*GetVoltage)(PVOID, ULONG, ULONG *);
} SUNXI_REGULATOR_INTERFACE;

static const GUID GUID_DEVINTERFACE_SUNXI_GPIO_VOLTAGE_PROVIDER = {1, 0, 0, {0}};
static const GUID GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER = {2, 0, 0, {0}};
static const GUID GUID_SUNXI_REGULATOR_INTERFACE = {3, 0, 0, {0}};
static const GUID GpioVoltageQuery = {4, 0, 0, {0}};
static const GUID GpioPinQuery = {5, 0, 0, {0}};

typedef struct { PUCHAR Base; SIZE_T Length; } SUNXI_MMIO;
typedef struct { PVOID CpuAddress; PHYSICAL_ADDRESS DeviceAddress; SIZE_T Length; } SUNXI_DMA_RING;
typedef struct { SUNXI_DMA_RING Ring; } SUNXI_DMA_ALLOCATION;
typedef struct { ULONG Flags, Bytes, Buffer, Next; } IDMA_DESCRIPTOR;

typedef enum {
    SdBusSpeedNormal = 1, SdBusSpeedHigh, SdBusSpeedSDR12, SdBusSpeedSDR25,
    SdBusSpeedSDR50, SdBusSpeedDDR50, SdBusSpeedSDR104, SdBusSpeedHS200
} SDPORT_BUS_SPEED;

typedef enum { SdResetTypeAll = 1, SdResetTypeCmd, SdResetTypeDat } SDPORT_RESET_TYPE;
typedef enum { SdBusVoltageOff = 0, SdBusVoltage18, SdBusVoltage30, SdBusVoltage33 } SDPORT_BUS_VOLTAGE;
typedef enum { SdBusWidth1Bit = 1, SdBusWidth4Bit = 4, SdBusWidth8Bit = 8 } SDPORT_BUS_WIDTH;
typedef enum { SdSignalingVoltage33 = 0, SdSignalingVoltage18 = 1 } SDPORT_SIGNALING_VOLTAGE;
typedef enum { SdDriverTypeB = 0 } SDPORT_DRIVER_TYPE;
typedef enum {
    SdResetHw = 1, SdResetHost, SdSetClock, SdSetVoltage, SdSetPower,
    SdSetBusWidth, SdSetBusSpeed, SdExecuteTuning, SdSetSignalingVoltage,
    SdSetPresetValue, SdSetDriverType
} SDPORT_BUS_OPERATION_TYPE;

typedef struct {
    SDPORT_BUS_OPERATION_TYPE Type;
    union {
        SDPORT_RESET_TYPE ResetType;
        ULONG FrequencyKhz;
        SDPORT_BUS_VOLTAGE Voltage;
        BOOLEAN PowerEnabled;
        SDPORT_BUS_WIDTH BusWidth;
        SDPORT_BUS_SPEED BusSpeed;
        SDPORT_SIGNALING_VOLTAGE SignalingVoltage;
        BOOLEAN PresetValueEnabled;
        SDPORT_DRIVER_TYPE DriverType;
    } Parameters;
} SDPORT_BUS_OPERATION, *PSDPORT_BUS_OPERATION;

typedef enum {
    SdRequestTypeCommandNoTransfer = 1,
    SdRequestTypeCommandWithTransfer,
    SdRequestTypeStartTransfer
} SDPORT_REQUEST_TYPE;
typedef enum { SdCommandClassStandard = 0, SdCommandClassApp = 1 } SDPORT_COMMAND_CLASS;
typedef enum { SdCommandTypeNormal = 0, SdCommandTypeAbort = 1 } SDPORT_COMMAND_TYPE;
typedef enum {
    SdResponseTypeNone = 0, SdResponseTypeR1, SdResponseTypeR1B, SdResponseTypeR2,
    SdResponseTypeR3, SdResponseTypeR4, SdResponseTypeR5, SdResponseTypeR5B, SdResponseTypeR6
} SDPORT_RESPONSE_TYPE;
typedef enum {
    SdTransferTypeNone = 0, SdTransferTypeSingleBlock = 1, SdTransferTypeMultiBlock = 2
} SDPORT_TRANSFER_TYPE;
typedef enum { SdTransferDirectionRead = 1, SdTransferDirectionWrite = 2 } SDPORT_TRANSFER_DIRECTION;
typedef enum { SdTransferMethodPio = 1, SdTransferMethodSgDma = 2 } SDPORT_TRANSFER_METHOD;

typedef struct { PHYSICAL_ADDRESS Address; ULONG Length; uintptr_t Reserved; } SCATTER_GATHER_ELEMENT;
typedef struct { ULONG NumberOfElements; uintptr_t Reserved; SCATTER_GATHER_ELEMENT Elements[8]; } SCATTER_GATHER_LIST;

typedef struct {
    ULONG Index;
    SDPORT_COMMAND_CLASS Class;
    SDPORT_COMMAND_TYPE Type;
    SDPORT_RESPONSE_TYPE ResponseType;
    SDPORT_TRANSFER_TYPE TransferType;
    SDPORT_TRANSFER_DIRECTION TransferDirection;
    SDPORT_TRANSFER_METHOD TransferMethod;
    ULONG Argument;
    USHORT BlockSize;
    USHORT BlockCount;
    ULONG Length;
    BOOLEAN UseAutoCmd12;
    BOOLEAN UseAutoCmd23;
    PUCHAR DataBuffer;
    SCATTER_GATHER_LIST *ScatterGatherList;
    ULONG ScatterGatherListSize;
} SDPORT_COMMAND, *PSDPORT_COMMAND;

typedef struct {
    SDPORT_REQUEST_TYPE Type;
    SDPORT_COMMAND Command;
    ULONG RequiredEvents;
    NTSTATUS Status;
} SDPORT_REQUEST, *PSDPORT_REQUEST;

#define SDPORT_EVENT_CARD_RESPONSE   0x0001u
#define SDPORT_EVENT_CARD_RW_END     0x0002u
#define SDPORT_EVENT_BUFFER_FULL     0x0004u
#define SDPORT_EVENT_BUFFER_EMPTY    0x0008u
#define SDPORT_EVENT_DMA_COMPLETE    0x0010u
#define SDPORT_EVENT_CARD_INTERRUPT  0x0020u
#define SDPORT_EVENT_CARD_CHANGE     0x0040u
#define SDPORT_EVENT_ERROR           0x8000u

#define SDPORT_ERROR_CMD_TIMEOUT       0x0001u
#define SDPORT_ERROR_CMD_CRC_ERROR     0x0002u
#define SDPORT_ERROR_CMD_END_BIT_ERROR 0x0004u
#define SDPORT_ERROR_DATA_TIMEOUT      0x0008u
#define SDPORT_ERROR_DATA_CRC_ERROR    0x0010u
#define SDPORT_ERROR_DATA_END_BIT_ERROR 0x0020u
#define SDPORT_ERROR_ADMA_ERROR        0x0040u
#define SDPORT_GENERIC_IO_ERROR        0x0080u

/* Minimal CM_RESOURCE_LIST layout matching WDK for StripConnections testing. */
#define CmResourceTypeMemory 3
#define CmResourceTypeInterrupt 2
#define CmResourceTypeConnection 0x84
#define CM_RESOURCE_CONNECTION_CLASS_GPIO 1
#define CM_RESOURCE_CONNECTION_TYPE_GPIO_IO 1
typedef struct {
    UCHAR Type;
    UCHAR ShareDisposition;
    USHORT Flags;
    union {
        struct { UCHAR Class; UCHAR Type; ULONG Id; } Connection;
        struct { ULONG Tag; } Generic;
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {
    USHORT Version;
    USHORT Revision;
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[1];
} CM_PARTIAL_RESOURCE_LIST, *PCM_PARTIAL_RESOURCE_LIST;
typedef struct {
    ULONG InterfaceType;
    ULONG BusNumber;
    CM_PARTIAL_RESOURCE_LIST PartialResourceList;
} CM_FULL_RESOURCE_DESCRIPTOR, *PCM_FULL_RESOURCE_DESCRIPTOR;
typedef struct {
    ULONG Count;
    CM_FULL_RESOURCE_DESCRIPTOR List[1];
} CM_RESOURCE_LIST, *PCM_RESOURCE_LIST;
"""

mock = r"""
typedef struct {
    SUNXI_MMIO Mmio;
    const MMC_VARIANT *Variant;
    PDEVICE_OBJECT Pdo;
    ULONG InputHz, MaxHz, BusWidth, AddressShift;
    SUNXI_DMA_ALLOCATION Descriptors;
    volatile LONG AsyncInterrupts;
    volatile LONG RequestInterrupts;
    ULONG VoltageBank;
    BOOLEAN NonRemovable, Sdio, NativeCardDetect, HighSpeed;
    BOOLEAN UhsSdr50, UhsDdr50, UhsSdr104, EmmcDdr52, EmmcHs200;
    BOOLEAN Tm4;
    ULONG Tm4Sm3[2];
    BOOLEAN HsFallback;
    SDPORT_BUS_SPEED Speed;
    ULONG RequestedHz, ActualHz;
    BOOLEAN Tuned;
    ULONG Sample;
    BOOLEAN FixedIo18, AtIo18, VoltageUnknown, CardAt18, TuningFallback;
    BOOLEAN VoltageArmed, TransferDone, Dma, AutoStop, VoltageCommand;
    BOOLEAN BusyResponse, BusyWait;
    ULONGLONG BusyStart;
    ULONG DataOffset;
    KSPIN_LOCK RequestLock;
    KTIMER RequestTimer;
    KDPC RequestTimerDpc;
    PEX_TIMER BusyTimer;
    ULONGLONG RequestDeadline;
    volatile LONG64 InterruptResult;
    NTSTATUS ResetStatus;
    BOOLEAN Stopping, RecoveryRequired;
    PSDPORT_REQUEST Current;
    CHAR RailName[64], Rail18[64], Rail33[64];
    CHAR PmicPath[MMC_ACPI_PATH], GpioPath[MMC_ACPI_PATH], CdPath[MMC_ACPI_PATH];
    ULONG CdBank, CdPin;
    BOOLEAN CdActiveHigh;
    volatile BOOLEAN CdPresent;
    SUNXI_GPIO_PIN_INTERFACE CdGpio;
    volatile LONG DbgSeq;
    ULONG DbgCurSeq;
} MMC_SLOT;

static ULONG gRegs[256];
static ULONG gFifoData[1024];
static ULONG gFifoReadPos, gFifoReadCount, gFifoWriteCount;
static ULONG gDmacResets, gSoftResets, gFifoResets, gUpdateClocks, gTimingWritesWithClkOn;
static int gFailGctrlPoll, gFailDmacPoll;
static ULONGLONG gTimeNow = 1000000ULL;
static ULONG gStalls;
static int gDropCardOnStall, gClearBusyOnStall;
static PSDPORT_REQUEST gCompletedReq;
static NTSTATUS gCompletedStatus;
static ULONG gCompletedCount;
static ULONG gDpcFlushed;
static KIRQL gIrql = PASSIVE_LEVEL;

static ULONG MmcRead(MMC_SLOT *s, ULONG off) {
    (void)s;
    assert((off & 3u) == 0 && off < sizeof(gRegs));
    if (off == 0x200u) {
        assert(gFifoReadPos < gFifoReadCount);
        ULONG v = gFifoData[gFifoReadPos++];
        if (gFifoReadPos >= gFifoReadCount) gRegs[SmStatus / 4] |= StatusFifoEmpty;
        return v;
    }
    return gRegs[off / 4];
}

static VOID MmcWrite(MMC_SLOT *s, ULONG off, ULONG val) {
    (void)s;
    assert((off & 3u) == 0 && off < sizeof(gRegs));
    if (off == 0x200u) {
        if (gFifoWriteCount < RTL_NUMBER_OF(gFifoData)) gFifoData[gFifoWriteCount++] = val;
        return;
    }
    if (off == SmTiming && (gRegs[SmClock / 4] & ClockEnable)) {
        gTimingWritesWithClkOn++;
    }
    if (off == SmGctrl) {
        if (val & GctrlSoftReset) {
            gSoftResets++;
            if (!gFailGctrlPoll) val &= ~GctrlSoftReset;
        }
        if (val & GctrlFifoReset) {
            gFifoResets++;
            if (!gFailGctrlPoll) val &= ~GctrlFifoReset;
        }
        if (val & GctrlDmaReset) {
            if (!gFailGctrlPoll) val &= ~GctrlDmaReset;
        }
    }
    if (off == SmDmac && (val & DmacReset)) {
        gDmacResets++;
        if (!gFailDmacPoll) val &= ~DmacReset;
    }
    if (off == SmCommand && (val & CmdUpdateClock)) {
        gUpdateClocks++;
        val &= ~CmdStart;
    }
    if (off == SmRint) {
        gRegs[SmRint / 4] &= ~val;
        return;
    }
    if (off == SmIdst) {
        gRegs[SmIdst / 4] &= ~val;
        return;
    }
    gRegs[off / 4] = val;
}

static NTSTATUS SunxiPoll32(const SUNXI_MMIO *m, ULONG off, ULONG mask, ULONG expected, ULONG timeoutUs) {
    (void)m; (void)timeoutUs;
    ULONG v = gRegs[off / 4];
    return ((v & mask) == expected) ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

static KIRQL KeGetCurrentIrql(void) { return gIrql; }
static VOID KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *i) { assert(!*l); *l = 1; *i = gIrql; gIrql = DISPATCH_LEVEL; }
static VOID KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL i) { assert(*l); *l = 0; gIrql = i; }
static ULONGLONG KeQueryInterruptTime(void) { return gTimeNow; }
static ULONGLONG KeQueryInterruptTimePrecise(ULONGLONG *c) { *c = 0; return gTimeNow += 100; }
static VOID KeStallExecutionProcessor(ULONG us) {
    (void)us;
    gStalls++;
    if (gDropCardOnStall && gStalls == (ULONG)gDropCardOnStall) {
        gRegs[SmStatus / 4] &= ~StatusCardPresent;
    }
    if (gClearBusyOnStall && gStalls == (ULONG)gClearBusyOnStall) {
        gRegs[SmStatus / 4] &= ~StatusCardBusy;
    }
}
static NTSTATUS KeDelayExecutionThread(int m, BOOLEAN a, LARGE_INTEGER *d) { (void)m; (void)a; (void)d; return STATUS_SUCCESS; }
static BOOLEAN KeCancelTimer(KTIMER *t) { BOOLEAN w = t->armed; t->armed = 0; return w; }
static BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d) { (void)d; t->armed = 1; t->due = due.QuadPart; return TRUE; }
static BOOLEAN KeInsertQueueDpc(KDPC *d, PVOID a, PVOID b) { (void)a; (void)b; d->queued = 1; return TRUE; }
static VOID KeFlushQueuedDpcs(void) { gDpcFlushed++; }
static BOOLEAN ExCancelTimer(PEX_TIMER t, PVOID p) { (void)p; BOOLEAN w = t->armed; t->armed = 0; return w; }
static BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PVOID p) { (void)period; (void)p; t->armed = 1; t->due = due; return TRUE; }
static BOOLEAN ExDeleteTimer(PEX_TIMER t, BOOLEAN c, BOOLEAN w, PVOID p) { (void)c; (void)w; (void)p; t->armed = 0; t->deleted = 1; return TRUE; }
static VOID SdPortCompleteRequest(PSDPORT_REQUEST r, NTSTATUS s) { gCompletedReq = r; gCompletedStatus = s; gCompletedCount++; }
static VOID TraceBusState(MMC_SLOT *s, ULONG op, ULONG cmd, ULONG seq, NTSTATUS st) { (void)s; (void)op; (void)cmd; (void)seq; (void)st; }

/* Mock provider infrastructure for MmcReadCardDetect and SwitchVoltage. */
static int gMockCdHigh = 0;
static int gMockCdFail = 0;
static int gMockCdBadPinIface = 0;
static int gMockPinRefs = 0;
static int gMockRegRefs = 0;
static int gMockGpioRefs = 0;
static int gMockRegFound = 1;
static int gMockGetVoltageStatus = STATUS_SUCCESS;
static ULONG gMockMeasuredUv = 1800000;
static ULONG gMockSetUv = 0;
static ULONG gMockGpioMv = 0;

static VOID PinDeref(PVOID c) { (void)c; gMockPinRefs--; }
static VOID RegDeref(PVOID c) { (void)c; gMockRegRefs--; }
static VOID GpioDeref(PVOID c) { (void)c; gMockGpioRefs--; }
static NTSTATUS MockReadPin(PVOID c, ULONG b, ULONG p, PBOOLEAN h) {
    (void)c; (void)b; (void)p;
    if (gMockCdFail) return STATUS_IO_DEVICE_ERROR;
    *h = gMockCdHigh ? TRUE : FALSE;
    return STATUS_SUCCESS;
}
static NTSTATUS MockRegGet(PVOID c, PCSTR n, ULONG *r) { (void)c; (void)n; *r = 1; return STATUS_SUCCESS; }
static NTSTATUS MockRegEnable(PVOID c, ULONG r) { (void)c; (void)r; return STATUS_SUCCESS; }
static NTSTATUS MockRegDisable(PVOID c, ULONG r) { (void)c; (void)r; return STATUS_SUCCESS; }
static NTSTATUS MockRegSetV(PVOID c, ULONG r, ULONG uv) { (void)c; (void)r; gMockSetUv = uv; return STATUS_SUCCESS; }
static NTSTATUS MockRegGetV(PVOID c, ULONG r, ULONG *uv) { (void)c; (void)r; *uv = gMockMeasuredUv; return gMockGetVoltageStatus; }
static NTSTATUS MockGpioSetV(PVOID c, ULONG b, ULONG mv) { (void)c; (void)b; gMockGpioMv = mv; return STATUS_SUCCESS; }

static NTSTATUS FindProvider(const GUID *disc, PCSTR path, const GUID *query, PINTERFACE iface, USHORT size) {
    (void)disc; (void)path;
    if (memcmp(query, &GpioPinQuery, sizeof(GUID)) == 0) {
        SUNXI_GPIO_PIN_INTERFACE *p = (SUNXI_GPIO_PIN_INTERFACE *)iface;
        p->Header.Size = (gMockCdBadPinIface == 1) ? 4 : size;
        p->Header.Version = (gMockCdBadPinIface == 2) ? 2 : 1;
        p->Header.InterfaceDereference = PinDeref;
        p->ReadPin = (gMockCdBadPinIface == 3) ? NULL : MockReadPin;
        gMockPinRefs++;
        return STATUS_SUCCESS;
    }
    if (memcmp(query, &GUID_SUNXI_REGULATOR_INTERFACE, sizeof(GUID)) == 0) {
        if (!gMockRegFound) return STATUS_NOT_FOUND;
        SUNXI_REGULATOR_INTERFACE *r = (SUNXI_REGULATOR_INTERFACE *)iface;
        r->Header.Size = size;
        r->Header.Version = 1;
        r->Header.InterfaceDereference = RegDeref;
        r->Get = MockRegGet;
        r->Enable = MockRegEnable;
        r->Disable = MockRegDisable;
        r->SetVoltage = MockRegSetV;
        r->GetVoltage = MockRegGetV;
        gMockRegRefs++;
        return STATUS_SUCCESS;
    }
    if (memcmp(query, &GpioVoltageQuery, sizeof(GUID)) == 0) {
        SUNXI_GPIO_VOLTAGE_INTERFACE *g = (SUNXI_GPIO_VOLTAGE_INTERFACE *)iface;
        g->Header.Size = size;
        g->Header.Version = 1;
        g->Header.InterfaceDereference = GpioDeref;
        g->SetVoltage = MockGpioSetV;
        gMockGpioRefs++;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_FOUND;
}

static NTSTATUS MmcPowerVoltage(MMC_SLOT *Slot, BOOLEAN Io18);
NTSTATUS MmcReadCardDetect(MMC_SLOT *Slot, PBOOLEAN Present);
static VOID InvalidateInterruptResult(MMC_SLOT *slot);
static VOID MmcApplyInterrupts(MMC_SLOT *Slot);
static NTSTATUS MmcUpdateClock(MMC_SLOT *Slot, BOOLEAN VoltageSwitch);
static NTSTATUS MmcClock(MMC_SLOT *Slot, ULONG Hertz);
static VOID RequestTimerDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2);
static VOID BusyTimerCallback(PEX_TIMER Timer, PVOID Context);
"""

test_main = r"""
static NTSTATUS MmcPowerVoltage(MMC_SLOT *Slot, BOOLEAN Io18) {
    return SwitchVoltage(Slot, Io18);
}

static const MMC_VARIANT TestVariant53 = {0x200, 4096, 0x200700f8, 2, TRUE, TRUE, TRUE, TRUE};
static IDMA_DESCRIPTOR TestDescPool[1024];
static EX_TIMER TestBusyTimer;

static void reset_env(MMC_SLOT *s) {
    memset(gRegs, 0, sizeof(gRegs));
    memset(gFifoData, 0, sizeof(gFifoData));
    gFifoReadPos = gFifoReadCount = gFifoWriteCount = 0;
    gDmacResets = gSoftResets = gFifoResets = gUpdateClocks = gTimingWritesWithClkOn = 0;
    gFailGctrlPoll = gFailDmacPoll = 0;
    gTimeNow = 1000000ULL;
    gStalls = 0;
    gDropCardOnStall = gClearBusyOnStall = 0;
    gCompletedReq = NULL;
    gCompletedStatus = STATUS_SUCCESS;
    gCompletedCount = 0;
    gDpcFlushed = 0;
    gIrql = PASSIVE_LEVEL;
    memset(s, 0, sizeof(*s));
    memset(&TestBusyTimer, 0, sizeof(TestBusyTimer));
    s->Variant = &TestVariant53;
    s->InputHz = 400000000u;
    s->MaxHz = 200000000u;
    s->BusWidth = 4;
    s->AddressShift = 2;
    s->HighSpeed = TRUE;
    s->UhsSdr50 = s->UhsDdr50 = s->UhsSdr104 = TRUE;
    s->CdPresent = TRUE;
    s->BusyTimer = &TestBusyTimer;
    s->Descriptors.Ring.CpuAddress = TestDescPool;
    s->Descriptors.Ring.DeviceAddress.QuadPart = 0x50000000LL;
    s->Descriptors.Ring.Length = sizeof(TestDescPool);
    gRegs[SmStatus / 4] = StatusCardPresent | StatusFifoEmpty;
}

static void test_strip_connections_multi_list(void) {
    /* Two CM_FULL_RESOURCE_DESCRIPTOR entries packed in one CM_RESOURCE_LIST. */
    UCHAR buf[512];
    memset(buf, 0xaa, sizeof(buf));
    PCM_RESOURCE_LIST list = (PCM_RESOURCE_LIST)buf;
    list->Count = 2;

    PCM_FULL_RESOURCE_DESCRIPTOR f0 = &list->List[0];
    f0->InterfaceType = 1;
    f0->BusNumber = 0;
    f0->PartialResourceList.Version = 1;
    f0->PartialResourceList.Revision = 1;
    f0->PartialResourceList.Count = 5;
    /* 0: Memory, 1: IRQ1, 2: IRQ2 (CD), 3: GPIO IO1 (CD), 4: GPIO IO2 (strip) */
    f0->PartialResourceList.PartialDescriptors[0].Type = CmResourceTypeMemory;
    f0->PartialResourceList.PartialDescriptors[0].u.Generic.Tag = 0x10;
    f0->PartialResourceList.PartialDescriptors[1].Type = CmResourceTypeInterrupt;
    f0->PartialResourceList.PartialDescriptors[1].u.Generic.Tag = 0x11;
    f0->PartialResourceList.PartialDescriptors[2].Type = CmResourceTypeInterrupt;
    f0->PartialResourceList.PartialDescriptors[2].u.Generic.Tag = 0x12;
    f0->PartialResourceList.PartialDescriptors[3].Type = CmResourceTypeConnection;
    f0->PartialResourceList.PartialDescriptors[3].u.Connection.Class = CM_RESOURCE_CONNECTION_CLASS_GPIO;
    f0->PartialResourceList.PartialDescriptors[3].u.Connection.Type = CM_RESOURCE_CONNECTION_TYPE_GPIO_IO;
    f0->PartialResourceList.PartialDescriptors[3].u.Connection.Id = 0x13;
    f0->PartialResourceList.PartialDescriptors[4].Type = CmResourceTypeConnection;
    f0->PartialResourceList.PartialDescriptors[4].u.Connection.Class = CM_RESOURCE_CONNECTION_CLASS_GPIO;
    f0->PartialResourceList.PartialDescriptors[4].u.Connection.Type = CM_RESOURCE_CONNECTION_TYPE_GPIO_IO;
    f0->PartialResourceList.PartialDescriptors[4].u.Connection.Id = 0x14;

    PCM_FULL_RESOURCE_DESCRIPTOR f1 =
        (PCM_FULL_RESOURCE_DESCRIPTOR)(f0->PartialResourceList.PartialDescriptors + 5);
    f1->InterfaceType = 2;
    f1->BusNumber = 7;
    f1->PartialResourceList.Version = 1;
    f1->PartialResourceList.Revision = 1;
    f1->PartialResourceList.Count = 3;
    f1->PartialResourceList.PartialDescriptors[0].Type = CmResourceTypeMemory;
    f1->PartialResourceList.PartialDescriptors[0].u.Generic.Tag = 0x20;
    f1->PartialResourceList.PartialDescriptors[1].Type = CmResourceTypeConnection;
    f1->PartialResourceList.PartialDescriptors[1].u.Connection.Class = CM_RESOURCE_CONNECTION_CLASS_GPIO;
    f1->PartialResourceList.PartialDescriptors[1].u.Connection.Type = CM_RESOURCE_CONNECTION_TYPE_GPIO_IO;
    f1->PartialResourceList.PartialDescriptors[1].u.Connection.Id = 0x21;
    f1->PartialResourceList.PartialDescriptors[2].Type = CmResourceTypeInterrupt;
    f1->PartialResourceList.PartialDescriptors[2].u.Generic.Tag = 0x22;

    ULONG removed = StripConnections(list, FALSE);
    /* List 0 drops IRQ2, GPIO IO1, GPIO IO2 (3); List 1 drops GPIO IO1 (1) -> 4 removed. */
    assert(removed == 4);
    assert(f0->PartialResourceList.Count == 2);
    assert(f0->PartialResourceList.PartialDescriptors[0].u.Generic.Tag == 0x10);
    assert(f0->PartialResourceList.PartialDescriptors[1].u.Generic.Tag == 0x11);

    /* List 1 must be compacted immediately after List 0's 2 kept descriptors! */
    PCM_FULL_RESOURCE_DESCRIPTOR f1c =
        (PCM_FULL_RESOURCE_DESCRIPTOR)(f0->PartialResourceList.PartialDescriptors + 2);
    assert(f1c->InterfaceType == 2 && f1c->BusNumber == 7);
    assert(f1c->PartialResourceList.Count == 2);
    assert(f1c->PartialResourceList.PartialDescriptors[0].u.Generic.Tag == 0x20);
    assert(f1c->PartialResourceList.PartialDescriptors[1].u.Generic.Tag == 0x22);
}

static void test_reset_recover_and_power(void) {
    MMC_SLOT s;
    reset_env(&s);
    /* Configure SDR104 200 MHz, then mark tuned at tap 24 (as TuneSd does after MmcClock). */
    s.AtIo18 = TRUE;
    s.Speed = SdBusSpeedSDR104;
    s.RequestedHz = 200000000u;
    assert(MmcClock(&s, 200000000u) == STATUS_SUCCESS);
    assert(s.ActualHz == 200000000u);
    assert(gRegs[SmClock / 4] & ClockEnable);
    assert(gTimingWritesWithClkOn == 0);
    s.Tuned = TRUE;
    s.Sample = 24;
    SetReadThreshold(&s, 512u);
    assert(gRegs[SmThreshold / 4] == ((512u << 16) | 1u));
    gRegs[SmWidth / 4] = 1; /* 4-bit */

    /* RecoverController must pulse DmacReset, gate clock during ApplyTiming, and preserve tuned state. */
    gDmacResets = 0;
    gTimingWritesWithClkOn = 0;
    assert(RecoverController(&s) == STATUS_SUCCESS);
    assert(gDmacResets == 1);
    assert(gTimingWritesWithClkOn == 0);
    assert(gRegs[SmClock / 4] & ClockEnable);
    assert(gRegs[SmWidth / 4] == 1);
    assert(s.Speed == SdBusSpeedSDR104 && s.Tuned && s.Sample == 24 && s.ActualHz == 200000000u);
    assert(gRegs[SmSampleDelay / 4] == (BIT32(7) | 24u));

    /* Full reset (SdResetTypeAll / resume): gates clock, clears SampleDelay/Threshold/TuningFallback/ActualHz. */
    s.TuningFallback = TRUE;
    s.HsFallback = TRUE;
    SDPORT_BUS_OPERATION op = { .Type = SdResetHost, .Parameters.ResetType = SdResetTypeAll };
    gDmacResets = 0;
    assert(BusOperationImpl(&s, &op) == STATUS_SUCCESS);
    assert(gDmacResets == 1);
    assert(gTimingWritesWithClkOn == 0);
    assert(!(gRegs[SmClock / 4] & ClockEnable));
    assert(!(gRegs[SmSampleDelay / 4] & BIT32(7)));
    assert(!(gRegs[SmThreshold / 4] & 0x0fff0001UL));
    assert(gRegs[SmTiming / 4] & TimingNew);
    assert(!s.Tuned && !s.TuningFallback && !s.HsFallback && s.Speed == SdBusSpeedNormal && s.ActualHz == 0);

    /* Cold ResetController with SDCLK already off must NOT issue an unnecessary CmdUpdateClock. */
    gUpdateClocks = 0;
    assert(ResetController(&s, GctrlSoftReset | GctrlFifoReset | GctrlDmaReset) == STATUS_SUCCESS);
    assert(gUpdateClocks == 0);

    /* ResetController failure paths (DmacReset or GctrlSoftReset timeout) MUST still restore
     * GCTRL (Interrupt|Ahb), Timeout, FifoTrigger, and AsyncInterrupts in IMASK! */
    s.AsyncInterrupts = (LONG)MMC_INT_CARD;
    gRegs[SmImask / 4] = 0;
    gRegs[SmGctrl / 4] = 0;
    gRegs[SmTimeout / 4] = 0;
    gRegs[SmFifoTrigger / 4] = 0;
    gFailDmacPoll = 1;
    assert(ResetController(&s, GctrlSoftReset | GctrlFifoReset | GctrlDmaReset) == STATUS_IO_TIMEOUT);
    assert(gRegs[SmGctrl / 4] == (GctrlInterrupt | GctrlAhb));
    assert(gRegs[SmTimeout / 4] == MAXULONG);
    assert(gRegs[SmFifoTrigger / 4] == TestVariant53.FifoTrigger);
    assert(gRegs[SmImask / 4] == MMC_INT_CARD);
    gFailDmacPoll = 0;

    gRegs[SmImask / 4] = 0;
    gRegs[SmGctrl / 4] = 0;
    gFailGctrlPoll = 1;
    assert(ResetController(&s, GctrlSoftReset | GctrlFifoReset | GctrlDmaReset) == STATUS_IO_TIMEOUT);
    assert(gRegs[SmGctrl / 4] == (GctrlInterrupt | GctrlAhb));
    assert(gRegs[SmImask / 4] == MMC_INT_CARD);
    gFailGctrlPoll = 0;
    s.AsyncInterrupts = 0;

    /* RecoverController when clock is disabled must NOT leave Tuned=TRUE while SampleDelay bit7 is clear. */
    s.Tuned = TRUE;
    s.Sample = 24;
    gRegs[SmClock / 4] = 0;
    assert(RecoverController(&s) == STATUS_SUCCESS);
    assert(!s.Tuned && !(gRegs[SmSampleDelay / 4] & BIT32(7)));

    /* SdSetPower(FALSE) on non-UHS slot also resets Speed/TuningFallback/ActualHz/RequestedHz. */
    s.UhsSdr50 = s.UhsDdr50 = s.UhsSdr104 = FALSE;
    s.Speed = SdBusSpeedHigh;
    s.RequestedHz = 50000000u;
    s.TuningFallback = TRUE;
    assert(MmcClock(&s, 50000000u) == STATUS_SUCCESS);
    assert(s.ActualHz == 50000000u);
    op.Type = SdSetPower;
    op.Parameters.PowerEnabled = FALSE;
    assert(BusOperationImpl(&s, &op) == STATUS_SUCCESS);
    assert(s.Speed == SdBusSpeedNormal && s.ActualHz == 0 && s.RequestedHz == 0 && !s.TuningFallback);
    assert(!(gRegs[SmClock / 4] & ClockEnable));
}

static void test_pio_large_and_overflow_and_recovery(void) {
    MMC_SLOT s;
    reset_env(&s);
    assert(MmcClock(&s, 50000000u) == STATUS_SUCCESS);

    /* 1. Mismatched BlockSize * BlockCount vs Length and > MMC_MAX_DATA must be rejected. */
    SDPORT_REQUEST req = {0};
    UCHAR buf[2048];
    req.Type = SdRequestTypeCommandWithTransfer;
    req.Command.Index = 18;
    req.Command.ResponseType = SdResponseTypeR1;
    req.Command.TransferType = SdTransferTypeMultiBlock;
    req.Command.TransferDirection = SdTransferDirectionRead;
    req.Command.TransferMethod = SdTransferMethodPio;
    req.Command.DataBuffer = buf;
    req.Command.BlockSize = 512;
    req.Command.BlockCount = 4097;
    req.Command.Length = 512u * 4097u;
    assert(IssueRequest(&s, &req) == STATUS_INVALID_PARAMETER);

    req.Command.BlockSize = 512;
    req.Command.BlockCount = 2;
    req.Command.Length = 512;
    assert(IssueRequest(&s, &req) == STATUS_INVALID_PARAMETER);

    /* 2. PIO read > 256 words (2048 bytes = 512 words) drains completely on CARD_RW_END. */
    for (ULONG i = 0; i < 512; i++) gFifoData[i] = 0x12340000u + i;
    gFifoReadPos = 0;
    gFifoReadCount = 512;
    gRegs[SmStatus / 4] = StatusCardPresent; /* FIFO not empty */
    memset(buf, 0, sizeof(buf));
    req.Command.BlockSize = 512;
    req.Command.BlockCount = 4;
    req.Command.Length = 2048;
    gFifoResets = 0;
    assert(IssueRequest(&s, &req) == STATUS_PENDING);
    assert(gFifoResets >= 1); /* Pre-transfer PIO FIFO reset performed! */

    /* Simulate ISR delivering CommandDone + DataDone together (all 512 words in FIFO > 256 cap). */
    gRegs[SmMint / 4] = IntCommandDone | IntDataDone;
    ULONG ev = 0, er = 0;
    BOOLEAN cc = 0, sdio = 0, tune = 0;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(gCompletedCount == 1 && gCompletedReq == &req && gCompletedStatus == STATUS_SUCCESS);
    assert(s.DataOffset == 2048);
    for (ULONG i = 0; i < 512; i++) {
        ULONG w;
        memcpy(&w, buf + i * 4, 4);
        assert(w == 0x12340000u + i);
    }

    /* 2b. Mid-transfer BUFFER_FULL reads 256 words, then CARD_RW_END drains remaining 256 words. */
    gCompletedCount = 0;
    gFifoReadPos = 0;
    gFifoReadCount = 512;
    gRegs[SmStatus / 4] = StatusCardPresent;
    memset(buf, 0, sizeof(buf));
    assert(IssueRequest(&s, &req) == STATUS_PENDING);
    gRegs[SmMint / 4] = IntCommandDone | IntRxRequest;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(gCompletedCount == 0 && s.DataOffset == 1024);
    gRegs[SmMint / 4] = IntDataDone;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(gCompletedCount == 1 && gCompletedStatus == STATUS_SUCCESS && s.DataOffset == 2048);

    /* 3. PIO data error (IntDataCrc) MUST trigger RecoverController! */
    gCompletedCount = 0;
    gSoftResets = 0;
    gRegs[SmStatus / 4] = StatusCardPresent | StatusFifoEmpty;
    req.Command.BlockSize = 64;
    req.Command.BlockCount = 1;
    req.Command.Length = 64;
    assert(IssueRequest(&s, &req) == STATUS_PENDING);
    gRegs[SmCommand / 4] = 0; /* CmdStart already cleared */
    gRegs[SmMint / 4] = IntCommandDone | IntDataCrc;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(gCompletedCount == 1 && gCompletedStatus == STATUS_CRC_ERROR);
    assert(gSoftResets == 1); /* RecoverController ran for failed PIO data transfer! */
}

static void test_emmc_bustest_w_does_not_kill_irqs(void) {
    MMC_SLOT s;
    reset_env(&s);
    assert(MmcClock(&s, 50000000u) == STATUS_SUCCESS);

    UCHAR pattern[8] = {0xaa, 0x55, 0, 0, 0, 0, 0, 0};
    SDPORT_REQUEST req = {0};
    req.Type = SdRequestTypeCommandWithTransfer;
    req.Command.Index = 19;
    req.Command.Class = SdCommandClassStandard;
    req.Command.ResponseType = SdResponseTypeR1;
    req.Command.TransferType = SdTransferTypeSingleBlock;
    req.Command.TransferDirection = SdTransferDirectionWrite;
    req.Command.TransferMethod = SdTransferMethodPio;
    req.Command.BlockSize = 8;
    req.Command.BlockCount = 1;
    req.Command.Length = 8;
    req.Command.DataBuffer = pattern;
    assert(IssueRequest(&s, &req) == STATUS_PENDING);

    /* First IRQ: CommandDone + DataCrc (DataDone not yet set). */
    gRegs[SmMint / 4] = IntCommandDone | IntDataCrc;
    ULONG ev = 0, er = 0;
    BOOLEAN cc = 0, sdio = 0, tune = 0;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    /* Must NOT have completed yet, and RequestInterrupts MUST still be armed! */
    assert(gCompletedCount == 0 && s.Current == &req);
    assert(s.RequestInterrupts != 0 && (gRegs[SmImask / 4] & IntDataDone));

    /* Second IRQ: DataDone arrives and completes BUSTEST_W cleanly! */
    gRegs[SmMint / 4] = IntDataDone;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(gCompletedCount == 1 && gCompletedReq == &req && gCompletedStatus == STATUS_SUCCESS);
}

static void test_busywait_and_hotplug_and_irqs(void) {
    MMC_SLOT s;
    reset_env(&s);
    s.Sdio = TRUE;
    s.NativeCardDetect = TRUE;
    assert(MmcClock(&s, 50000000u) == STATUS_SUCCESS);

    /* ToggleEvents enables SDIO + native CD; ISR masks SDIO without losing CD. */
    ToggleEvents(&s, SDPORT_EVENT_CARD_INTERRUPT | SDPORT_EVENT_CARD_CHANGE, TRUE);
    assert((gRegs[SmImask / 4] & (IntSdio | MMC_INT_CARD)) == (IntSdio | MMC_INT_CARD));
    gRegs[SmMint / 4] = IntSdio;
    ULONG ev = 0, er = 0;
    BOOLEAN cc = 0, sdio = 0, tune = 0;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    assert(sdio && !(gRegs[SmImask / 4] & IntSdio) && (gRegs[SmImask / 4] & MMC_INT_CARD));

    /* A stale level-triggered SDIO IRQ slipping through after AsyncInterrupts cleared IntSdio
     * must be suppressed by the software mask (no duplicate CARD_INTERRUPT to sdport). */
    gRegs[SmImask / 4] |= IntSdio;
    gRegs[SmMint / 4] = IntSdio;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    assert(!sdio && !cc && ev == 0 && er == 0 && !(gRegs[SmImask / 4] & IntSdio));

    /* R1b enters BusyWait; stale second RequestDpc is ignored; HandleTimerExpiry completes. */
    SDPORT_REQUEST req = {0};
    req.Type = SdRequestTypeCommandNoTransfer;
    req.Command.Index = 6;
    req.Command.ResponseType = SdResponseTypeR1B;
    gRegs[SmStatus / 4] = StatusCardPresent | StatusFifoEmpty | StatusCardBusy;
    assert(IssueRequest(&s, &req) == STATUS_PENDING);
    gRegs[SmMint / 4] = IntCommandDone;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(s.BusyWait && TestBusyTimer.armed && gCompletedCount == 0);

    ULONGLONG origStart = s.BusyStart;
    ULONG origStalls = gStalls;
    gTimeNow += 500;
    /* Coalesced/spurious RequestDpc while in BusyWait must be ignored! */
    RequestDpc(&s, &req, 0, 0);
    assert(s.BusyStart == origStart && gStalls == origStalls && gCompletedCount == 0);

    /* Card releases DAT0 -> BusyTimerCallback completes with STATUS_SUCCESS. */
    gRegs[SmStatus / 4] &= ~StatusCardBusy;
    BusyTimerCallback(s.BusyTimer, &s);
    assert(gCompletedCount == 1 && gCompletedStatus == STATUS_SUCCESS && !s.BusyWait);

    /* Native card removal clears TuningFallback/CardAt18/Tuned and aborts in-flight request! */
    gCompletedCount = 0;
    s.TuningFallback = TRUE;
    s.Tuned = TRUE;
    s.CardAt18 = TRUE;
    s.HsFallback = TRUE;
    s.VoltageArmed = TRUE;
    assert(IssueRequest(&s, &req) == STATUS_PENDING);
    gRegs[SmStatus / 4] &= ~StatusCardPresent;
    assert(!MmcCardPresent(&s));
    assert(!s.TuningFallback && !s.Tuned && !s.CardAt18 && !s.HsFallback && !s.VoltageArmed);
    assert(s.ResetStatus == STATUS_NO_MEDIA_IN_DEVICE && s.RequestTimerDpc.queued);
    /* SdResetHost must NOT clobber STATUS_NO_MEDIA_IN_DEVICE with STATUS_CANCELLED! */
    SDPORT_BUS_OPERATION rst = { .Type = SdResetHost, .Parameters.ResetType = SdResetTypeCmd };
    assert(BusOperationImpl(&s, &rst) == STATUS_SUCCESS);
    assert(s.ResetStatus == STATUS_NO_MEDIA_IN_DEVICE);
    RequestTimerDpc(&s.RequestTimerDpc, NULL, NULL, NULL);
    assert(gCompletedCount == 1 && gCompletedStatus == STATUS_NO_MEDIA_IN_DEVICE);

    /* Card removal during inline BusyWait spin aborts immediately with STATUS_NO_MEDIA_IN_DEVICE. */
    gRegs[SmStatus / 4] = StatusCardPresent | StatusFifoEmpty | StatusCardBusy;
    assert(MmcCardPresent(&s));
    gCompletedCount = 0;
    gStalls = 0;
    gDropCardOnStall = 3;
    assert(IssueRequest(&s, &req) == STATUS_PENDING);
    gRegs[SmMint / 4] = IntCommandDone;
    assert(Interrupt(&s, &ev, &er, &cc, &sdio, &tune));
    RequestDpc(&s, &req, ev, er);
    assert(gCompletedCount == 1 && gCompletedStatus == STATUS_NO_MEDIA_IN_DEVICE && !s.BusyWait);
    gDropCardOnStall = 0;

    /* StopRequests when idle still masks AsyncInterrupts and deletes BusyTimer. */
    ToggleEvents(&s, SDPORT_EVENT_CARD_CHANGE, TRUE);
    assert(gRegs[SmImask / 4] & MMC_INT_CARD);
    StopRequests(&s);
    assert(s.Stopping && gRegs[SmImask / 4] == 0 && gDpcFlushed == 1 && TestBusyTimer.deleted && !s.BusyTimer);
}

static void test_voltage_and_cd_provider(void) {
    MMC_SLOT s;
    reset_env(&s);
    strcpy(s.CdPath, "\\_SB.GPI0");
    /* Invalid GPIO pin interface (bad size, bad version, NULL ReadPin) must dereference without leak. */
    for (int mode = 1; mode <= 3; mode++) {
        BOOLEAN present = FALSE;
        gMockCdBadPinIface = mode;
        gMockPinRefs = 0;
        assert(MmcReadCardDetect(&s, &present) == STATUS_NOT_SUPPORTED);
        assert(gMockPinRefs == 0 && !s.CdGpio.ReadPin);
    }
    gMockCdBadPinIface = 0;
    gMockCdHigh = 0; /* active-low -> present */
    BOOLEAN present = FALSE;
    assert(MmcReadCardDetect(&s, &present) == STATUS_SUCCESS && present && gMockPinRefs == 1);
    MmcReleaseCardDetect(&s);
    assert(gMockPinRefs == 0);

    /* SwitchVoltage clears VoltageArmed even on early PMIC-not-found failure! */
    strcpy(s.PmicPath, "\\_SB.I2C0.PMIC");
    strcpy(s.GpioPath, "\\_SB.GPI0");
    strcpy(s.Rail18, "v18");
    strcpy(s.Rail33, "v33");
    gRegs[SmClock / 4] = ClockEnable | 2u;
    s.VoltageArmed = TRUE;
    gMockRegFound = 0;
    assert(SwitchVoltage(&s, TRUE) == STATUS_NOT_FOUND);
    assert(!s.VoltageArmed && !s.VoltageUnknown);

    /* dualRail GetVoltage mismatch restores clock and does NOT poison VoltageUnknown! */
    gMockRegFound = 1;
    gMockMeasuredUv = 3300000;
    gMockGetVoltageStatus = STATUS_SUCCESS;
    assert(SwitchVoltage(&s, TRUE) == STATUS_DEVICE_CONFIGURATION_ERROR);
    assert(!s.VoltageUnknown && (gRegs[SmClock / 4] & ClockEnable));
    assert(gMockRegRefs == 0 && gMockGpioRefs == 0);

    /* Valid 1.8 V dualRail switch succeeds and clears TuningFallback. */
    s.TuningFallback = TRUE;
    gMockMeasuredUv = 1800000;
    assert(SwitchVoltage(&s, TRUE) == STATUS_SUCCESS);
    assert(s.AtIo18 && !s.VoltageUnknown && !s.TuningFallback && gMockGpioMv == 1800);
    assert(gMockRegRefs == 0 && gMockGpioRefs == 0);

    /* Single-rail switch back to 3.3 V calls SetVoltage(3300000) and GPIO 3300 mV. */
    s.Rail18[0] = '\0';
    s.Rail33[0] = '\0';
    strcpy(s.RailName, "vmmc_io");
    gMockSetUv = 0;
    gMockGpioMv = 0;
    assert(SwitchVoltage(&s, FALSE) == STATUS_SUCCESS);
    assert(!s.AtIo18 && !s.VoltageUnknown && gMockSetUv == 3300000 && gMockGpioMv == 3300);
    assert(gMockRegRefs == 0 && gMockGpioRefs == 0);
}

int main(void) {
    test_strip_connections_multi_list();
    test_reset_recover_and_power();
    test_pio_large_and_overflow_and_recovery();
    test_emmc_bustest_w_does_not_kill_irqs();
    test_busywait_and_hotplug_and_irqs();
    test_voltage_and_cd_provider();
    puts("PASS sunxi_mmc lifecycle, resource strip, reset/recover, PIO>512/error recovery, BUSTEST_W, BusyWait, hotplug, voltage switch");
    return 0;
}
"""

code = "".join([
    preamble,
    part(smhc, "#define BIT32", "} MMC_VARIANT;"),
    "} MMC_VARIANT;\n",
    mock,
    part(driver, "static ULONG StripConnections(", "static NTSTATUS MmcPnp("),
    part(driver, "VOID MmcApplyInterrupts(", "typedef struct {\n    ULONG Flags"),
    part(driver, "static VOID NoteCardPresence(", "static BOOLEAN WriteProtected("),
    part(driver, "NTSTATUS MmcUpdateClock(", "#include \"uhs.inc\""),
    uhs,
    part(driver, "NTSTATUS MmcClock(", "// Use the programmed divider"),
    part(platform, "NTSTATUS MmcReadCardDetect(", "typedef struct {\n    MMC_SLOT *Slot;"),
    requests,
    test_main,
])

cc = shlex.split(os.environ.get("CC") or "cc")
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "mmc-lifecycle"
    subprocess.run(
        [
            *cc, "-x", "c", "-std=c11", "-O1",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
            "-", "-o", exe,
        ],
        input=code,
        text=True,
        check=True,
    )
    subprocess.run([exe], check=True)

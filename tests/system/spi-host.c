/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The launcher includes the real driver with a fake clock, MDLs and interrupt. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int NTSTATUS, BOOLEAN, KEVENT, LONG;
typedef unsigned char UCHAR, *PUCHAR;
typedef uint16_t USHORT;
typedef uint32_t ULONG, *PULONG;
typedef uint64_t ULONGLONG;
typedef int64_t LONGLONG;
typedef size_t SIZE_T;
typedef void VOID, *WDFWORKITEM, *WDFINTERRUPT;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { PUCHAR Base; SIZE_T Length; } SUNXI_MMIO;
typedef struct Mdl { struct Mdl *Next; PUCHAR data; size_t n; } *PMDL;
typedef struct { unsigned Direction, DelayInUs; size_t TransferLength; } SPB_TRANSFER_DESCRIPTOR;
typedef struct {
    SPB_TRANSFER_DESCRIPTOR desc[32];
    PMDL mdl[32];
    int cancelled, result, calls;
    SIZE_T info;
} REQUEST, *SPBREQUEST, *WDFREQUEST;

enum { FALSE, TRUE, SpbTransferDirectionToDevice, SpbTransferDirectionFromDevice };
enum { STATUS_SUCCESS = 0, STATUS_TIMEOUT = 258, STATUS_INVALID_PARAMETER = -1,
    STATUS_INVALID_BUFFER_SIZE = -2, STATUS_NOT_SUPPORTED = -3, STATUS_DEVICE_BUSY = -4,
    STATUS_DEVICE_NOT_READY = -5, STATUS_IO_TIMEOUT = -6, STATUS_DEVICE_DATA_ERROR = -7,
    STATUS_CANCELLED = -8, STATUS_IO_DEVICE_ERROR = -9, STATUS_INSUFFICIENT_RESOURCES = -10 };
#define _In_
#define NT_SUCCESS(s) ((s) >= 0)
#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define MmGetMdlByteCount(m) ((m)->n)
#define MmGetSystemAddressForMdlSafe(m,p) ((m)->data)
#define SPB_TRANSFER_DESCRIPTOR_INIT(d) memset((d),0,sizeof(*(d)))
#define SpbRequestGetTransferParameters(r,i,d,m) do { *(d)=(r)->desc[i]; *(m)=(r)->mdl[i]; } while (0)
#define WdfRequestIsCanceled(r) ((r)->cancelled)
#define WdfRequestSetInformation(r,n) ((r)->info=(n))
#define SpbRequestComplete(r,s) do { assert(!lock); (r)->result=(s); ++(r)->calls; } while (0)
#define WdfWorkItemGetParentObject(w) (w)
#define WdfInterruptGetDevice(w) (w)
#define SpiGetDevice(w) ((SPI_DEVICE *)(w))
#define WdfInterruptAcquireLock(i) assert((i) && !lock++)
#define WdfInterruptReleaseLock(i) assert((i) && lock-- == 1)
#define InterlockedOr(p,n) (*(p) |= (n))
#define InterlockedExchange(p,n) (*(p) = (n))
#define InterlockedCompareExchange(p,n,v) (*(p))
#define RtlFillMemory(p,n,b) memset((p),(b),(n))
#define RtlCopyMemory memcpy
#define KeClearEvent(e) (*(e)=0)
#define KeSetEvent(e,p,b) (*(e)=1)
#define KeQueryInterruptTimePrecise(p) (*(p)=ticks)
#define KeWaitForSingleObject(e,a,b,c,t) wait_irq((e),(t))
#define READ_REGISTER_ULONG(p) (*(p))
#define WRITE_REGISTER_ULONG(p,v) wr((p),(v))
#define WRITE_REGISTER_UCHAR(p,v) push((p),(v))
#define READ_REGISTER_UCHAR(p) pop(p)
#define SunxiPoll32(m,o,mask,value,t) poll32((m),(o),(mask),(value))

static ULONG regs[1024];
static ULONGLONG ticks;
static int lock, stallReset, powerLoss, cancelAt;
static unsigned sent, received, selected, deselected, bursts, inject, resets, failureAt;
static UCHAR wire[65536];
static void wr(PULONG p, ULONG v);
static NTSTATUS poll32(SUNXI_MMIO *m, ULONG offset, ULONG mask, ULONG target);
static void push(PUCHAR p, UCHAR v);
static UCHAR pop(PUCHAR p);
static int wait_irq(KEVENT *e, LARGE_INTEGER *t);
#include "spi-driver.inc"

static SPI_DEVICE dev;
static REQUEST request;
#define REG(o) regs[(o)/4]
static void wr(PULONG p, ULONG v)
{
    assert(dev.Registers.Base);
    if (p == &REG(Status)) { *p &= ~v; return; }
    if (p == &REG(Global) && (v & SOFT_RESET)) {
        ++resets;
        if (!stallReset) { memset(regs, 0, sizeof(regs)); return; }
    }
    if (p == &REG(Fifo)) { REG(Counts) = 0; v &= ~FIFO_CLEAR; }
    if (p == &REG(Transfer)) {
        assert(!(*p & XCH));
        int active = !!(v & 0x80u) == dev.Target.High;
        if (v & XCH) {
            assert(lock && active && REG(Burst) == REG(TxCount) && REG(Burst) == REG(Single));
            assert(REG(Burst) == REG(Counts) >> 16 && REG(Burst) && REG(Burst) <= 64);
            assert(REG(Enable) == 0x1f00u && (REG(Global) & 3) == 3);
            ++bursts;
        } else if (active) ++selected;
        else ++deselected;
    }
    *p = v;
}
static NTSTATUS poll32(SUNXI_MMIO *m, ULONG offset, ULONG mask, ULONG target)
{
    assert(m->Base && offset < m->Length);
    return (REG(offset) & mask) == target ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}
static void push(PUCHAR p, UCHAR v)
{
    assert(p == dev.Registers.Base + Tx && lock && (REG(Counts) >> 16) < 64 && sent < sizeof(wire));
    wire[sent++] = v;
    REG(Counts) += 1u << 16;
}
static UCHAR pop(PUCHAR p)
{
    assert(p == dev.Registers.Base + Rx && (REG(Counts) & 255u));
    --REG(Counts);
    return (UCHAR)(wire[received++] ^ 0xa5);
}
static int wait_irq(KEVENT *e, LARGE_INTEGER *t)
{
    assert(!lock && !*e && (REG(Transfer) & XCH) && t->QuadPart < 0 && t->QuadPart >= -100000);
    ticks -= t->QuadPart;
    if (powerLoss) { dev.Online = 0; return STATUS_TIMEOUT; }
    if (cancelAt == (int)bursts) { request.cancelled = 1; return STATUS_TIMEOUT; }
    unsigned fault = bursts == failureAt ? inject : 0;
    if (fault == 1) return STATUS_TIMEOUT;
    if (fault != 2) REG(Transfer) &= ~XCH;
    REG(Counts) = REG(Burst) + (fault == 3);
    REG(Status) |= DONE | (fault & ERRORS);
    assert(SpiInterrupt(&dev, 0) && *e && !REG(Enable));
    *e = 0;
    return STATUS_SUCCESS;
}
static void run(unsigned n, int duplex, NTSTATUS result, size_t bytes)
{
    sent = received = selected = deselected = bursts = 0;
    request.info = 12345;
    request.calls = 0;
    dev.Duplex = duplex;
    dev.TransferCount = n;
    dev.Request = &request;
    SpiWorkItem(&dev);
    assert(!dev.Request && request.calls == 1 && !lock);
    assert(request.result == result && request.info == bytes);
    assert(!REG(Enable));
}

int main(void)
{
    UCHAR src[160], dst[160];
    for (unsigned i = 0; i < sizeof(src); ++i) src[i] = (UCHAR)(i + 3);
    struct Mdl tail = {NULL, src + 31, sizeof(src)-31};
    struct Mdl skip = {&tail, NULL, 0};
    struct Mdl first = {&skip, src, 31};
    struct Mdl last = {NULL, dst + 67, sizeof(dst)-67};
    struct Mdl second = {&last, dst, 67};
    request.mdl[0] = &first;
    request.mdl[1] = &second;
    request.desc[0] = (SPB_TRANSFER_DESCRIPTOR){SpbTransferDirectionToDevice,0,1};
    request.desc[1] = (SPB_TRANSFER_DESCRIPTOR){SpbTransferDirectionFromDevice,0,1};
    dev.Registers = (SUNXI_MMIO){(PUCHAR)regs, sizeof(regs)};
    dev.Interrupt = &dev;
    dev.Mask = 15;
    assert(SpiPower(&dev, TRUE) == 0 && dev.Online);
    const unsigned rates[] = {187500,24000000,24000001,48000000,48000001,100000000};
    for (unsigned i = 0; i < sizeof(rates)/sizeof(*rates); ++i) {
        dev.Clock = rates[i];
        for (unsigned mode = 0; mode < 4; ++mode) {
            for (unsigned cs = 0; cs < 4; ++cs) {
                for (int high = 0; high <= 1; ++high) {
                    assert(!SpiConfigureTarget(&dev,&dev.Target,dev.Clock,8,mode&1,mode>>1,cs,high));
                    unsigned bits = (i <= 1 ? 0x2000 : i <= 3 ? 0 : 0x800);
                    assert(dev.Target.Tcr == (bits | (cs<<4) | 0x40u | (high ? 0u : 4u) | mode));
                    assert(!!(SelectValue(&dev,TRUE)&0x80u) == high);
                    assert(!!(SelectValue(&dev,FALSE)&0x80u) != high);
                    run(1,0,0,1);
                    assert(selected == 1 && deselected == 2 && sent == 1 && received == 1);
                }
            }
        }
    }
    dev.Mask = 1;
    assert(SpiConfigureTarget(&dev,&dev.Target,dev.Clock,8,0,0,1,0) == STATUS_NOT_SUPPORTED);
    assert(SpiConfigureTarget(&dev,&dev.Target,dev.Clock/2,8,0,0,0,0) == STATUS_NOT_SUPPORTED);
    assert(SpiConfigureTarget(&dev,&dev.Target,dev.Clock,8,2,0,0,0) == STATUS_NOT_SUPPORTED);
    dev.Clock++;
    assert(SpiConfigureTarget(&dev,&dev.Target,dev.Clock,8,0,0,0,0) == STATUS_NOT_SUPPORTED);
    dev.Clock = 24000000;
    assert(!SpiConfigureTarget(&dev,&dev.Target,dev.Clock,8,1,1,0,0));

    const unsigned lengths[] = {1,63,64,65,127,128,129};
    for (unsigned i = 0; i < sizeof(lengths)/sizeof(*lengths); ++i) {
        unsigned n = lengths[i];
        request.desc[0].TransferLength = n;
        run(1,0,0,n);
        assert(!memcmp(src,wire,n) && bursts == (n+63)/64 && received == n);
        request.desc[1].TransferLength = n;
        run(2,0,0,n+n);
        assert(selected == 1 && deselected == 2 && sent == 2*n && !memcmp(src,wire,n));
        for (unsigned j = 0; j < n; ++j) assert(wire[n+j] == 0xff && dst[j] == 0x5a);
        for (unsigned shortTx = 0; shortTx < 2; ++shortTx) {
            unsigned a = shortTx ? 1 : n, b = shortTx ? n : 1;
            request.desc[0].TransferLength = a;
            request.desc[1].TransferLength = b;
            memset(dst,0x77,sizeof(dst));
            run(2,1,0,a+b);
            assert(sent == n && received == n && bursts == (n+63)/64 && dst[b] == 0x77);
            for (unsigned j = 0; j < n; ++j) {
                assert(wire[j] == (j < a ? src[j] : 0));
                if (j < b) assert(dst[j] == (wire[j] ^ 0xa5));
            }
        }
    }
    run(1,1,STATUS_INVALID_PARAMETER,0);
    request.desc[0].Direction = SpbTransferDirectionFromDevice;
    run(2,1,STATUS_INVALID_PARAMETER,0);
    request.desc[0].Direction = SpbTransferDirectionToDevice;
    request.desc[0].DelayInUs = 1;
    run(1,0,STATUS_INVALID_PARAMETER,0);
    request.desc[0].DelayInUs = 0;
    request.desc[0].TransferLength = 161;
    run(1,0,STATUS_INVALID_BUFFER_SIZE,0);
    request.desc[0].TransferLength = 0;
    run(1,0,STATUS_INVALID_PARAMETER,0);
    request.desc[0].TransferLength = 65;
    request.cancelled = 1;
    run(1,0,STATUS_CANCELLED,0);
    assert(!selected && !sent);
    request.cancelled = 0;
    cancelAt = 2;
    run(1,0,STATUS_CANCELLED,64);
    assert(!dev.Fault && !REG(Counts));
    cancelAt = request.cancelled = 0;
    const unsigned faults[] = {1,2,3,0x100,0x200,0x400,0x800};
    for (unsigned i = 0; i < sizeof(faults)/sizeof(*faults); ++i) {
        inject = faults[i]; failureAt = 2;
        unsigned before = resets;
        run(1,0,i < 2 ? STATUS_IO_TIMEOUT : STATUS_DEVICE_DATA_ERROR,64);
        assert(!dev.Fault && !REG(Counts) && resets == before + 1 && !(REG(Transfer)&XCH));
        failureAt = 0;
        run(1,0,0,65);
    }
    stallReset = 1; inject = 1; failureAt = 1;
    run(1,0,STATUS_IO_TIMEOUT,0);
    assert(dev.Fault);
    run(1,0,STATUS_IO_TIMEOUT,0);
    assert(!sent);
    stallReset = 0; failureAt = 0;
    run(1,0,0,65);
    powerLoss = 1;
    run(1,0,STATUS_DEVICE_NOT_READY,0);
    assert(!SpiPower(&dev,FALSE) && !(REG(Global)&1));
    run(1,0,STATUS_DEVICE_NOT_READY,0);
    powerLoss = 0;
    assert(!SpiPower(&dev,TRUE));
    run(1,0,0,65);
    dev.Registers.Base = NULL;
    assert(!SpiInterrupt(&dev,0) && SpiPower(&dev,TRUE) == STATUS_DEVICE_NOT_READY);
    puts("PASS: SPI modes, fixed clock, CS, FIFO boundaries, MDLs, sequence, duplex, faults, cancellation, D0/D3");
    return 0;
}

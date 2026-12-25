/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The part of the WDK that the AIC8800 transport and engine use, on POSIX
 * threads, with a USB pipe model that is stricter than the real one:
 *  - a request sent to a stopped target, reused while in flight or freed too
 *    early ends the test;
 *  - transfers of a pipe finish in order, but their completion routines run
 *    on several threads and overtake each other.
 * Time runs FAKE_SPEED times faster than the wall clock.
 */
#pragma once
#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef void VOID, *PVOID, *HANDLE, *WDFCONTEXT, *WDFCMRESLIST;
typedef uint8_t UCHAR, *PUCHAR, UINT8, BOOLEAN, KIRQL;
typedef uint16_t USHORT, UINT16;
typedef uint32_t ULONG, UINT32;
typedef unsigned UINT;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG, UINT64;
typedef const char *PCSTR;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER;
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_TIMEOUT 0x102
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xc0000023)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xc0000002)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009c)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xc000009d)
#define STATUS_INTERNAL_ERROR ((NTSTATUS)0xc00000e5)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xc0000206)
#define STATUS_NOT_FOUND ((NTSTATUS)0xc0000225)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xc0000483)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define ANYSIZE_ARRAY 1
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define FIELD_OFFSET(t, f) offsetof(t, f)
#ifdef __cplusplus
#define C_ASSERT(e) static_assert(e, #e)
#else
#define C_ASSERT(e) _Static_assert(e, #e)
#endif
#define NT_VERIFY(e) do { int ok_ = (e); assert(ok_); } while (0)
#ifndef __cplusplus
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif
#define RtlZeroMemory(p, n) memset((void *)(p), 0, n)
#define RtlCopyMemory(d, s, n) memcpy(d, s, n)
#define RtlFillMemory(d, n, v) memset(d, v, n)
#define RtlSecureZeroMemory(p, n) memset((void *)(p), 0, n)
static inline size_t RtlCompareMemory(const void *a, const void *b, size_t n)
{
    size_t i = 0;
    while (i < n && ((const char *)a)[i] == ((const char *)b)[i]) i++;
    return i;
}
#define CONTAINING_RECORD(p, t, f) ((t *)((char *)(p) - offsetof(t, f)))

/* ---- atomics, lists, memory ---- */

#define InterlockedIncrement(p) __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST)
#define InterlockedExchange(p, v) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{
    __atomic_compare_exchange_n(p, &c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return c;
}
typedef struct LIST_ENTRY { struct LIST_ENTRY *Flink, *Blink; } LIST_ENTRY, *PLIST_ENTRY;
static inline void InitializeListHead(PLIST_ENTRY h) { h->Flink = h->Blink = h; }
static inline int IsListEmpty(const LIST_ENTRY *h) { return h->Flink == h; }
static inline void InsertTailList(PLIST_ENTRY h, PLIST_ENTRY e)
{
    e->Flink = h; e->Blink = h->Blink; h->Blink->Flink = e; h->Blink = e;
}
static inline PLIST_ENTRY RemoveHeadList(PLIST_ENTRY h)
{
    PLIST_ENTRY e = h->Flink;
    h->Flink = e->Flink; e->Flink->Blink = h;
    return e;
}
extern volatile LONG fake_allocations;
#define POOL_FLAG_NON_PAGED 0
static inline void *ExAllocatePool2(int flags, size_t n, unsigned long tag)
{
    void *p = calloc(1, n);
    (void)flags; (void)tag;
    assert(p);
    InterlockedIncrement(&fake_allocations);
    return p;
}
static inline void ExFreePool(void *p)
{
    assert(p);
    InterlockedDecrement(&fake_allocations);
    free(p);
}

/* ---- locks, events, threads, time ---- */

typedef pthread_mutex_t KSPIN_LOCK;
static inline void KeInitializeSpinLock(KSPIN_LOCK *l) { pthread_mutex_init(l, NULL); }
static inline void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *i) { *i = 0; int r = pthread_mutex_lock(l); assert(!r); }
static inline void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL i) { (void)i; int r = pthread_mutex_unlock(l); assert(!r); }

#define FAKE_SPEED 40
extern pthread_mutex_t fake_lock; /* events, rundown, targets */
extern pthread_cond_t fake_change;
void fake_init(void);
ULONGLONG KeQueryInterruptTime(void);
typedef uint64_t ULONG64;
ULONGLONG KeQueryInterruptTimePrecise(ULONG64 *counter);
enum { NotificationEvent, SynchronizationEvent };
typedef struct { int Automatic, Set; } KEVENT, *PRKEVENT;
#define Executive 0
#define KernelMode 0
#define IO_NO_INCREMENT 0
void KeInitializeEvent(KEVENT *e, int type, BOOLEAN set);
LONG KeSetEvent(KEVENT *e, int boost, BOOLEAN wait);
void KeClearEvent(KEVENT *e);
NTSTATUS KeWaitForSingleObject(void *e, int, int, BOOLEAN, PLARGE_INTEGER timeout);
typedef struct { int Count, Down; } EX_RUNDOWN_REF;
void ExInitializeRundownProtection(EX_RUNDOWN_REF *r);
void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r);
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r);
void ExReleaseRundownProtection(EX_RUNDOWN_REF *r);
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r);

/* DPCs and timers run on one thread. */
typedef struct KDPC {
    struct KDPC *next;
    void (*routine)(struct KDPC *, PVOID, PVOID, PVOID);
    PVOID context;
    int queued;
} KDPC, *PKDPC;
typedef VOID KDEFERRED_ROUTINE(PKDPC, PVOID, PVOID, PVOID);
typedef struct KTIMER { struct KTIMER *next; ULONGLONG at; KDPC *dpc; int set; } KTIMER;
void KeInitializeDpc(KDPC *d, KDEFERRED_ROUTINE *routine, PVOID context);
BOOLEAN KeInsertQueueDpc(KDPC *d, PVOID a, PVOID b);
void KeFlushQueuedDpcs(void);
void KeInitializeTimer(KTIMER *t);
BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d);
BOOLEAN KeCancelTimer(KTIMER *t);
typedef struct EX_TIMER EX_TIMER, *PEX_TIMER;
typedef VOID EXT_CALLBACK(PEX_TIMER, PVOID);
#define EX_TIMER_HIGH_RESOLUTION 4
PEX_TIMER ExAllocateTimer(EXT_CALLBACK *routine, PVOID context, ULONG attributes);
BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PVOID parameters);
BOOLEAN ExDeleteTimer(PEX_TIMER t, BOOLEAN cancel, BOOLEAN wait, PVOID parameters);

/* ---- framework objects and USB pipes ---- */

typedef struct FAKE_OBJECT FAKE_OBJECT;
typedef struct FAKE_PIPE FAKE_PIPE;
typedef FAKE_OBJECT *WDFOBJECT, *WDFREQUEST, *WDFMEMORY;
typedef FAKE_PIPE *WDFUSBPIPE, *WDFIOTARGET;
typedef int WDFUSBDEVICE;
typedef void *WDFDEVICE;
typedef VOID EVT_WDF_OBJECT_CONTEXT_CLEANUP(WDFOBJECT);
typedef struct { void *ParentObject; EVT_WDF_OBJECT_CONTEXT_CLEANUP *EvtCleanupCallback; } WDF_OBJECT_ATTRIBUTES;
#define WDF_OBJECT_ATTRIBUTES_INIT(a) ((a)->ParentObject = NULL, (a)->EvtCleanupCallback = NULL)
#define NonPagedPoolNx 0
NTSTATUS WdfObjectCreate(WDF_OBJECT_ATTRIBUTES *a, WDFOBJECT *o);
void WdfObjectDelete(WDFOBJECT o);
NTSTATUS WdfMemoryCreate(WDF_OBJECT_ATTRIBUTES *a, int pool, unsigned long tag, size_t n, WDFMEMORY *m, PVOID *buffer);
NTSTATUS WdfRequestCreate(WDF_OBJECT_ATTRIBUTES *a, WDFIOTARGET t, WDFREQUEST *r);
typedef struct { struct { NTSTATUS Status; } IoStatus; struct { struct { struct {
    struct { struct { size_t Length; } PipeRead; } Parameters; } *Completion; } Usb; } Parameters;
} WDF_REQUEST_COMPLETION_PARAMS, *PWDF_REQUEST_COMPLETION_PARAMS;
typedef VOID EVT_WDF_REQUEST_COMPLETION_ROUTINE(WDFREQUEST, WDFIOTARGET, PWDF_REQUEST_COMPLETION_PARAMS, WDFCONTEXT);
typedef struct { NTSTATUS Status; } WDF_REQUEST_REUSE_PARAMS;
#define WDF_REQUEST_REUSE_NO_FLAGS 0
#define WDF_REQUEST_REUSE_PARAMS_INIT(p, f, s) ((p)->Status = (s))
#define WDF_NO_SEND_OPTIONS NULL
typedef struct { size_t BufferOffset, BufferLength; } WDFMEMORY_OFFSET;
NTSTATUS WdfRequestReuse(WDFREQUEST r, WDF_REQUEST_REUSE_PARAMS *p);
void WdfRequestSetCompletionRoutine(WDFREQUEST r, EVT_WDF_REQUEST_COMPLETION_ROUTINE *f, WDFCONTEXT c);
BOOLEAN WdfRequestSend(WDFREQUEST r, WDFIOTARGET t, void *options);
NTSTATUS WdfRequestGetStatus(WDFREQUEST r);
#define WdfUsbTargetPipeGetIoTarget(p) (p)
NTSTATUS WdfUsbTargetPipeFormatRequestForRead(WDFUSBPIPE p, WDFREQUEST r, WDFMEMORY m, WDFMEMORY_OFFSET *o);
NTSTATUS WdfUsbTargetPipeFormatRequestForWrite(WDFUSBPIPE p, WDFREQUEST r, WDFMEMORY m, WDFMEMORY_OFFSET *o);
typedef struct { ULONG MaximumPacketSize; } WDF_USB_PIPE_INFORMATION;
#define WDF_USB_PIPE_INFORMATION_INIT(i) ((i)->MaximumPacketSize = 0)
#define WdfUsbTargetPipeGetInformation(p, i) ((i)->MaximumPacketSize = 512)
enum { WdfIoTargetCancelSentIo };
NTSTATUS WdfIoTargetStart(WDFIOTARGET t);
void WdfIoTargetStop(WDFIOTARGET t, int action);

/* ---- for the test ---- */

void *fake_memory(WDFMEMORY m, size_t *size);
/* sent: an OUT transfer has arrived; called without locks held. */
FAKE_PIPE *fake_pipe(BOOLEAN in, void (*sent)(const UCHAR *data, size_t length));
void fake_pipe_free(FAKE_PIPE *p);
/* No memory object may still hold this text when it is deleted. */
extern const char *fake_secret;
/* Queue a transfer from the device. */
void fake_deliver(FAKE_PIPE *p, const void *data, size_t length);
/* Every request in flight or sent from now on fails; 0: works again. */
void fake_break(FAKE_PIPE *p, NTSTATUS status);
/* Requests in flight. */
int fake_pending(FAKE_PIPE *p);
/* The next transfers find the pipe silent: they stay in flight. */
void fake_stall(FAKE_PIPE *p, int stalled);
/* As fake_stall(p, 1). When the target is stopped, the oldest request reports
   that so many bytes had arrived, and then this is called without locks. */
void fake_jam(FAKE_PIPE *p, size_t arrived, void (*stopped)(void));

#ifdef __cplusplus
}
#endif
#ifdef __cplusplus
template<class A, class B> static inline A min(A a, B b) { return a < (A)b ? a : (A)b; }
template<class A, class B> static inline A max(A a, B b) { return a > (A)b ? a : (A)b; }
#endif

/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Threads, events and timers of Windows for the tests of bus/sdio_kmdf.c, on
 * top of POSIX threads. One lock and one condition for all of them. The time
 * goes faster than the real one, so that the driver's timeouts are short.
 */
#include "test_sdio_card.h"
#include <stdio.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

enum { SPEED = 20 };
enum { KIND_EVENT = 1, KIND_TIMER, KIND_THREAD };
struct fake_thread {
    int kind, finished, references;
    pthread_t id;
    KSTART_ROUTINE *routine;
    PVOID context;
};

int fake_fail_thread, fake_fail_timer, fake_threads, fake_timers;
const char *fake_hardware_id = "";
static PVOID thread_type;
PVOID *PsThreadType = &thread_type;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static __thread KIRQL irql;
static __thread PKTHREAD self;

static void prepare(void)
{
    pthread_condattr_t a;

    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&changed, &a);
}

static void enter(void)
{
    pthread_once(&once, prepare);
    pthread_mutex_lock(&lock);
}

/* 100 ns, as Windows counts. */
ULONGLONG KeQueryInterruptTime(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return ((ULONGLONG)t.tv_sec * 1000000000 + (ULONGLONG)t.tv_nsec) / 100 * SPEED;
}

/* Until the time or a change; the lock is held. */
static void pause_until(ULONGLONG when)
{
    const ULONGLONG real = when / SPEED * 100;
    const struct timespec t = { (time_t)(real / 1000000000), (long)(real % 1000000000) };

    if (when)
        pthread_cond_timedwait(&changed, &lock, &t);
    else
        pthread_cond_wait(&changed, &lock);
}

void KeInitializeSpinLock(KSPIN_LOCK *l) { pthread_mutex_init(&l->mutex, NULL); }
void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *old)
{
    *old = irql;
    irql = 2;
    CHECK(!pthread_mutex_lock(&l->mutex));
}
void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL old)
{
    CHECK(irql == 2);
    pthread_mutex_unlock(&l->mutex);
    irql = old;
}
KIRQL KeGetCurrentIrql(void) { return irql; }

void KeInitializeEvent(KEVENT *e, int type, BOOLEAN set)
{
    CHECK(type == SynchronizationEvent);
    *e = (KEVENT){ KIND_EVENT, set, 0 };
}
LONG KeSetEvent(KEVENT *e, int increment, BOOLEAN wait)
{
    LONG old;

    (void)increment;
    CHECK(!wait && e->kind == KIND_EVENT);
    enter();
    old = e->set;
    e->set = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return old;
}

/* Takes the object if it is ready, else says when a timer will be. */
static int ready(PVOID object, ULONGLONG *when)
{
    KEVENT *e = object;
    const PKTHREAD t = object;

    if (e->kind == KIND_THREAD)
        return t->finished;
    CHECK(e->kind == KIND_EVENT || e->kind == KIND_TIMER);
    if (e->kind == KIND_TIMER && e->due) {
        if (KeQueryInterruptTime() >= e->due) {
            e->due = 0;
            e->set = 1;
        } else if (!*when || e->due < *when) {
            *when = e->due;
        }
    }
    if (!e->set)
        return 0;
    e->set = 0;
    return 1;
}

NTSTATUS KeWaitForMultipleObjects(ULONG count, PVOID objects[], int type, int reason, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout, PVOID blocks)
{
    ULONGLONG end = 0;

    CHECK(count <= 3 && type == WaitAny && !reason && !mode && !alertable && !blocks);
    CHECK(!irql);
    if (timeout) {
        CHECK(timeout->QuadPart < 0);
        end = KeQueryInterruptTime() + (ULONGLONG)-timeout->QuadPart;
    }
    enter();
    for (;;) {
        ULONGLONG when = end;

        for (ULONG i = 0; i < count; i++) {
            if (ready(objects[i], &when)) {
                pthread_mutex_unlock(&lock);
                return (NTSTATUS)i;
            }
        }
        if (end && KeQueryInterruptTime() >= end) {
            pthread_mutex_unlock(&lock);
            return STATUS_TIMEOUT;
        }
        pause_until(when);
    }
}
NTSTATUS KeWaitForSingleObject(PVOID object, int reason, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    return KeWaitForMultipleObjects(1, &object, WaitAny, reason, mode, alertable, timeout, NULL);
}
NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *interval)
{
    (void)KeWaitForMultipleObjects(0, NULL, WaitAny, 0, mode, alertable, interval, NULL);
    return STATUS_SUCCESS;
}
void fake_rest(ULONG microseconds)
{
    LARGE_INTEGER t = { .QuadPart = -10LL * microseconds - 1 };

    KeDelayExecutionThread(0, FALSE, &t);
}
void KeStallExecutionProcessor(ULONG microseconds) { CHECK(microseconds <= 100); }

PEX_TIMER ExAllocateTimer(PVOID callback, PVOID context, ULONG attributes)
{
    PEX_TIMER t;

    CHECK(!callback && !context && attributes == EX_TIMER_HIGH_RESOLUTION);
    if (fake_fail_timer && !--fake_fail_timer)
        return NULL;
    t = calloc(1, sizeof(*t));
    t->kind = KIND_TIMER;
    fake_timers++;
    return t;
}
BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PVOID parameters)
{
    CHECK(due < 0 && !period && !parameters);
    enter();
    t->set = 0;
    t->due = KeQueryInterruptTime() + (ULONGLONG)-due;
    pthread_mutex_unlock(&lock);
    return FALSE;
}
BOOLEAN ExDeleteTimer(PEX_TIMER t, BOOLEAN cancel, BOOLEAN wait, PVOID parameters)
{
    CHECK(cancel && wait && !parameters);
    fake_timers--;
    free(t);
    return TRUE;
}

static void *thread_main(void *context)
{
    self = context;
    self->routine(self->context);
    CHECK(!"the thread has to end by PsTerminateSystemThread");
    return NULL;
}
NTSTATUS PsCreateSystemThread(HANDLE *handle, ULONG access, OBJECT_ATTRIBUTES *attributes, HANDLE process, PVOID client, KSTART_ROUTINE *routine, PVOID context)
{
    PKTHREAD t;

    CHECK(access == THREAD_ALL_ACCESS && attributes->Attributes == OBJ_KERNEL_HANDLE && !process && !client);
    if (fake_fail_thread && !--fake_fail_thread)
        return STATUS_INSUFFICIENT_RESOURCES;
    t = calloc(1, sizeof(*t));
    t->kind = KIND_THREAD;
    t->references = 1;
    t->routine = routine;
    t->context = context;
    fake_threads++;
    CHECK(!pthread_create(&t->id, NULL, thread_main, t));
    *handle = t;
    return STATUS_SUCCESS;
}
NTSTATUS PsTerminateSystemThread(NTSTATUS status)
{
    CHECK(!status && !irql);
    enter();
    self->finished = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    pthread_exit(NULL);
}
NTSTATUS ObReferenceObjectByHandle(HANDLE handle, ULONG access, PVOID type, int mode, PVOID *object, PVOID information)
{
    CHECK(access == SYNCHRONIZE && type == thread_type && !mode && !information);
    ((PKTHREAD)handle)->references++;
    *object = handle;
    return STATUS_SUCCESS;
}
void ObDereferenceObject(PVOID object)
{
    PKTHREAD t = object;

    if (--t->references)
        return;
    CHECK(t->finished);
    pthread_join(t->id, NULL);
    fake_threads--;
    free(t);
}
NTSTATUS ZwClose(HANDLE handle)
{
    ObDereferenceObject(handle);
    return STATUS_SUCCESS;
}
PKTHREAD KeGetCurrentThread(void) { return self; }
LONG KeSetPriorityThread(PKTHREAD thread, LONG priority)
{
    CHECK(thread && priority == LOW_REALTIME_PRIORITY);
    return 8;
}

NTSTATUS WdfDeviceQueryProperty(WDFDEVICE device, int property, ULONG size, PVOID buffer, ULONG *length)
{
    WCHAR *text = buffer;
    ULONG n;

    CHECK(device && property == DevicePropertyHardwareID);
    for (n = 0; fake_hardware_id[n]; n++) {
        if ((n + 1) * sizeof(WCHAR) <= size)
            text[n] = (WCHAR)(fake_hardware_id[n] == '|' ? 0 : fake_hardware_id[n]);
    }
    *length = (ULONG)(n * sizeof(WCHAR));
    return *length > size ? (NTSTATUS)0xc0000023 : STATUS_SUCCESS;
}

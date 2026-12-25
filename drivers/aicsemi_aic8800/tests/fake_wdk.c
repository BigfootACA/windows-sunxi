/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "fake_wdk.h"
#include <errno.h>
#include <sched.h>

volatile LONG fake_allocations;
const char *fake_secret;
pthread_mutex_t fake_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t fake_change;

/* ---- time, events, rundown ---- */

/* Busy for a moment, so that completion routines overtake each other. */
static void linger(unsigned us)
{
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)us * 10 * FAKE_SPEED;
    while (KeQueryInterruptTime() < end)
        sched_yield();
}

ULONGLONG KeQueryInterruptTime(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ((ULONGLONG)t.tv_sec * 10000000u + (ULONGLONG)t.tv_nsec / 100u) * FAKE_SPEED;
}

ULONGLONG KeQueryInterruptTimePrecise(ULONG64 *counter)
{
    return *counter = KeQueryInterruptTime();
}

static void lock(void) { int r = pthread_mutex_lock(&fake_lock); assert(!r); }
static void unlock(void) { int r = pthread_mutex_unlock(&fake_lock); assert(!r); }
static void changed(void) { pthread_cond_broadcast(&fake_change); }
static void wait_change(void) { pthread_cond_wait(&fake_change, &fake_lock); }

void KeInitializeEvent(KEVENT *e, int type, BOOLEAN set)
{
    e->Automatic = type == SynchronizationEvent;
    e->Set = set;
}

LONG KeSetEvent(KEVENT *e, int boost, BOOLEAN wait)
{
    (void)boost; (void)wait;
    lock();
    e->Set = 1;
    changed();
    unlock();
    return 0;
}

void KeClearEvent(KEVENT *e)
{
    lock();
    e->Set = 0;
    unlock();
}

NTSTATUS KeWaitForSingleObject(void *object, int reason, int mode, BOOLEAN alertable, PLARGE_INTEGER timeout)
{
    KEVENT *e = object;
    NTSTATUS status = STATUS_SUCCESS;
    struct timespec until;

    (void)reason; (void)mode; (void)alertable;
    if (timeout) {
        LONGLONG ns = -timeout->QuadPart * 100 / FAKE_SPEED;
        assert(timeout->QuadPart <= 0);
        clock_gettime(CLOCK_MONOTONIC, &until);
        ns += until.tv_nsec;
        until.tv_sec += (time_t)(ns / 1000000000);
        until.tv_nsec = (long)(ns % 1000000000);
    }
    lock();
    while (!e->Set && status == STATUS_SUCCESS) {
        if (!timeout)
            wait_change();
        else if (pthread_cond_timedwait(&fake_change, &fake_lock, &until) == ETIMEDOUT && !e->Set)
            status = STATUS_TIMEOUT;
    }
    if (status == STATUS_SUCCESS && e->Automatic)
        e->Set = 0;
    unlock();
    return status;
}

void ExInitializeRundownProtection(EX_RUNDOWN_REF *r) { r->Count = r->Down = 0; }
void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r)
{
    lock();
    assert(!r->Count);
    r->Down = 0;
    unlock();
}
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r)
{
    BOOLEAN ok;
    lock();
    ok = !r->Down;
    r->Count += ok;
    unlock();
    return ok;
}
void ExReleaseRundownProtection(EX_RUNDOWN_REF *r)
{
    lock();
    assert(r->Count > 0);
    r->Count--;
    changed();
    unlock();
}
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r)
{
    lock();
    r->Down = 1;
    while (r->Count)
        wait_change();
    unlock();
}

/* ---- DPCs and timers ---- */

static KDPC *dpc_first, *dpc_running;
static KTIMER *timers;

static void queue_dpc(KDPC *d)
{
    KDPC **at = &dpc_first;
    if (d->queued)
        return;
    while (*at)
        at = &(*at)->next;
    *at = d;
    d->next = NULL;
    d->queued = 1;
    changed();
}
static int take_timer(KTIMER *t)
{
    KTIMER **at = &timers;
    if (!t->set)
        return 0;
    while (*at != t)
        at = &(*at)->next;
    *at = t->next;
    t->set = 0;
    return 1;
}
static void *dispatcher(void *unused)
{
    (void)unused;
    lock();
    for (;;) {
        KTIMER *t, *next = NULL;
        KDPC *d = dpc_first;
        if (d) {
            dpc_first = d->next;
            d->queued = 0;
            dpc_running = d;
            unlock();
            d->routine(d, d->context, NULL, NULL);
            lock();
            dpc_running = NULL;
            changed();
            continue;
        }
        for (t = timers; t; t = t->next)
            if (!next || t->at < next->at)
                next = t;
        if (next && next->at <= KeQueryInterruptTime()) {
            take_timer(next);
            queue_dpc(next->dpc);
        } else if (next) {
            ULONGLONG ns = next->at * 100 / FAKE_SPEED + 100;
            struct timespec until = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
            pthread_cond_timedwait(&fake_change, &fake_lock, &until);
        } else {
            wait_change();
        }
    }
    return NULL;
}
void KeInitializeDpc(KDPC *d, KDEFERRED_ROUTINE *routine, PVOID context)
{
    memset(d, 0, sizeof(*d));
    d->routine = routine;
    d->context = context;
}
BOOLEAN KeInsertQueueDpc(KDPC *d, PVOID a, PVOID b)
{
    BOOLEAN added;
    (void)a; (void)b;
    lock();
    added = !d->queued;
    queue_dpc(d);
    unlock();
    return added;
}
void KeFlushQueuedDpcs(void)
{
    lock();
    while (dpc_first || dpc_running)
        wait_change();
    unlock();
}
void KeInitializeTimer(KTIMER *t) { memset(t, 0, sizeof(*t)); }
BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d)
{
    BOOLEAN was;
    assert(due.QuadPart < 0);
    lock();
    was = (BOOLEAN)take_timer(t);
    t->at = KeQueryInterruptTime() + (ULONGLONG)-due.QuadPart;
    t->dpc = d;
    t->next = timers;
    t->set = 1;
    timers = t;
    changed();
    unlock();
    return was;
}
BOOLEAN KeCancelTimer(KTIMER *t)
{
    BOOLEAN was;
    lock();
    was = (BOOLEAN)take_timer(t);
    unlock();
    return was;
}
struct EX_TIMER { KTIMER timer; KDPC dpc; EXT_CALLBACK *routine; PVOID context; };
static void ex_expired(KDPC *d, PVOID context, PVOID a, PVOID b)
{
    EX_TIMER *t = context;
    (void)d; (void)a; (void)b;
    t->routine(t, t->context);
}
PEX_TIMER ExAllocateTimer(EXT_CALLBACK *routine, PVOID context, ULONG attributes)
{
    EX_TIMER *t = calloc(1, sizeof(*t));
    assert(t && attributes == EX_TIMER_HIGH_RESOLUTION);
    InterlockedIncrement(&fake_allocations);
    KeInitializeTimer(&t->timer);
    KeInitializeDpc(&t->dpc, ex_expired, t);
    t->routine = routine;
    t->context = context;
    return t;
}
BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PVOID parameters)
{
    LARGE_INTEGER at;
    assert(!period && !parameters);
    at.QuadPart = due;
    return KeSetTimer(&t->timer, at, &t->dpc);
}
BOOLEAN ExDeleteTimer(PEX_TIMER t, BOOLEAN cancel, BOOLEAN wait, PVOID parameters)
{
    BOOLEAN was;
    assert(cancel && wait && !parameters);
    was = KeCancelTimer(&t->timer);
    KeFlushQueuedDpcs();
    assert(!t->timer.set);
    InterlockedDecrement(&fake_allocations);
    free(t);
    return was;
}

/* ---- objects ---- */

struct FAKE_OBJECT {
    FAKE_OBJECT *children, *next, *parent;
    void *buffer;
    size_t size;
    /* request */
    FAKE_OBJECT *link;
    FAKE_PIPE *pipe;
    EVT_WDF_REQUEST_COMPLETION_ROUTINE *routine;
    void *context;
    UCHAR *data;
    size_t length, done;
    NTSTATUS status;
    int in_flight, formatted, completed;
};

static FAKE_OBJECT *create(WDF_OBJECT_ATTRIBUTES *a, int child)
{
    FAKE_OBJECT *o = calloc(1, sizeof(*o));
    assert(o);
    InterlockedIncrement(&fake_allocations);
    if (child) {
        o->parent = a->ParentObject;
        lock();
        o->next = o->parent->children;
        o->parent->children = o;
        unlock();
    }
    return o;
}

NTSTATUS WdfObjectCreate(WDF_OBJECT_ATTRIBUTES *a, WDFOBJECT *o)
{
    *o = create(a, 0);
    return STATUS_SUCCESS;
}

void WdfObjectDelete(WDFOBJECT o)
{
    FAKE_OBJECT *c, *next;

    assert(!o->parent || !o->in_flight);
    for (c = o->children; c; c = next) {
        next = c->next;
        WdfObjectDelete(c);
    }
    assert(!o->in_flight);
    if (o->buffer && fake_secret)
        assert(!memmem(o->buffer, o->size, fake_secret, strlen(fake_secret)));
    free(o->buffer);
    free(o);
    InterlockedDecrement(&fake_allocations);
}

NTSTATUS WdfMemoryCreate(WDF_OBJECT_ATTRIBUTES *a, int pool, unsigned long tag, size_t n, WDFMEMORY *m, PVOID *buffer)
{
    (void)pool; (void)tag;
    /* An indication belongs to the device, which is no object here. */
    *m = create(a, tag != 'iciA');
    (*m)->buffer = *buffer = malloc(n);
    (*m)->size = n;
    assert(*buffer);
    memset(*buffer, 0xcc, n);
    return STATUS_SUCCESS;
}

void *fake_memory(WDFMEMORY m, size_t *size)
{
    *size = m->size;
    return m->buffer;
}

NTSTATUS WdfRequestCreate(WDF_OBJECT_ATTRIBUTES *a, WDFIOTARGET t, WDFREQUEST *r)
{
    (void)t;
    *r = create(a, 1);
    return STATUS_SUCCESS;
}

NTSTATUS WdfRequestReuse(WDFREQUEST r, WDF_REQUEST_REUSE_PARAMS *p)
{
    (void)p;
    lock();
    assert(!r->in_flight);
    r->routine = NULL;
    r->formatted = 0;
    unlock();
    return STATUS_SUCCESS;
}

void WdfRequestSetCompletionRoutine(WDFREQUEST r, EVT_WDF_REQUEST_COMPLETION_ROUTINE *f, WDFCONTEXT c)
{
    r->routine = f;
    r->context = c;
}

NTSTATUS WdfRequestGetStatus(WDFREQUEST r) { return r->status; }

static NTSTATUS format(WDFREQUEST r, WDFMEMORY m, WDFMEMORY_OFFSET *o)
{
    r->data = m ? m->buffer : NULL;
    r->length = m ? (o ? o->BufferLength : m->size) : 0;
    assert(!m || r->length <= m->size);
    r->formatted = 1;
    return STATUS_SUCCESS;
}
NTSTATUS WdfUsbTargetPipeFormatRequestForRead(WDFUSBPIPE p, WDFREQUEST r, WDFMEMORY m, WDFMEMORY_OFFSET *o)
{
    (void)p;
    return format(r, m, o);
}
NTSTATUS WdfUsbTargetPipeFormatRequestForWrite(WDFUSBPIPE p, WDFREQUEST r, WDFMEMORY m, WDFMEMORY_OFFSET *o)
{
    (void)p;
    return format(r, m, o);
}

/* ---- pipes ---- */

typedef struct TRANSFER { struct TRANSFER *next; size_t length; UCHAR data[]; } TRANSFER;
struct FAKE_PIPE {
    int in, started, stalled, quit;
    NTSTATUS broken;
    void (*sent)(const UCHAR *, size_t);
    size_t arrived;
    void (*stopped)(void);
    FAKE_OBJECT *first, **last; /* requests in the order they were sent */
    TRANSFER *transfers;
    int flying; /* sent and not yet called back */
    pthread_t thread;
};

/* Completion routines run on a few threads and overtake each other. */
static FAKE_OBJECT *done_first, **done_last = &done_first;
static void *completer(void *unused)
{
    unsigned seed = (unsigned)(size_t)pthread_self();
    (void)unused;
    for (;;) {
        FAKE_OBJECT *r;
        FAKE_PIPE *p;
        WDF_REQUEST_COMPLETION_PARAMS params;
        __typeof__(*params.Parameters.Usb.Completion) usb;
        lock();
        while (!done_first)
            wait_change();
        r = done_first;
        done_first = r->link;
        if (!done_first)
            done_last = &done_first;
        p = r->pipe;
        unlock();
        if (rand_r(&seed) % 2)
            linger((unsigned)rand_r(&seed) % 40);
        params.IoStatus.Status = r->status;
        params.Parameters.Usb.Completion = &usb;
        usb.Parameters.PipeRead.Length = r->done;
        lock();
        r->in_flight = 0;
        unlock();
        assert(r->routine);
        r->routine(r, p, &params, r->context);
        lock();
        p->flying--;
        changed();
        unlock();
    }
    return NULL;
}

/* The controller: one transfer per pipe at a time. The caller holds the lock. */
static void finish_first(FAKE_PIPE *p, NTSTATUS status, size_t done)
{
    FAKE_OBJECT *r = p->first;
    p->first = r->link;
    if (!p->first)
        p->last = &p->first;
    r->link = NULL;
    r->status = status;
    r->done = done;
    *done_last = r;
    done_last = &r->link;
    changed();
}

static void *controller(void *argument)
{
    FAKE_PIPE *p = argument;
    lock();
    while (!p->quit) {
        if (p->first && p->broken) {
            finish_first(p, p->broken, 0);
        } else if (p->first && !p->stalled && p->in && p->transfers) {
            TRANSFER *t = p->transfers;
            assert(t->length <= p->first->length);
            memcpy(p->first->data, t->data, t->length);
            p->transfers = t->next;
            finish_first(p, STATUS_SUCCESS, t->length);
            free(t);
        } else if (p->first && !p->stalled && !p->in) {
            FAKE_OBJECT *r = p->first;
            size_t n = r->length;
            UCHAR *copy = malloc(n + 1);
            assert(copy);
            if (n)
                memcpy(copy, p->first->data, n);
            /* The reply may well be there before the sender is called back. */
            unlock();
            p->sent(copy, n);
            free(copy);
            lock();
            /* Stop may have taken the request in the meantime. */
            if (p->first == r)
                finish_first(p, STATUS_SUCCESS, n);
        } else {
            wait_change();
        }
    }
    unlock();
    return NULL;
}

BOOLEAN WdfRequestSend(WDFREQUEST r, WDFIOTARGET p, void *options)
{
    static volatile LONG count;
    (void)options;
    /* Now and then a Stop gets in between. */
    if (InterlockedIncrement(&count) % 4 == 0)
        linger(50);
    lock();
    assert(!r->in_flight && r->formatted && r->routine);
    /* A real target would keep the request, and it would never complete. */
    assert(p->started);
    r->formatted = 0;
    r->in_flight = 1;
    r->pipe = p;
    r->link = NULL;
    *p->last = r;
    p->last = &r->link;
    p->flying++;
    changed();
    unlock();
    return TRUE;
}

NTSTATUS WdfIoTargetStart(WDFIOTARGET p)
{
    lock();
    p->started = 1;
    unlock();
    return STATUS_SUCCESS;
}

void WdfIoTargetStop(WDFIOTARGET p, int action)
{
    void (*stopped)(void);
    assert(action == WdfIoTargetCancelSentIo);
    lock();
    p->started = 0;
    while (p->first) {
        finish_first(p, STATUS_CANCELLED, p->arrived);
        p->arrived = 0;
    }
    while (p->flying)
        wait_change();
    stopped = p->stopped;
    unlock();
    if (stopped)
        stopped();
}

FAKE_PIPE *fake_pipe(BOOLEAN in, void (*sent)(const UCHAR *, size_t))
{
    FAKE_PIPE *p = calloc(1, sizeof(*p));
    assert(p);
    p->in = in;
    p->sent = sent;
    p->last = &p->first;
    pthread_create(&p->thread, NULL, controller, p);
    return p;
}

void fake_pipe_free(FAKE_PIPE *p)
{
    lock();
    p->quit = 1;
    changed();
    assert(!p->first && !p->flying);
    unlock();
    pthread_join(p->thread, NULL);
    while (p->transfers) {
        TRANSFER *t = p->transfers;
        p->transfers = t->next;
        free(t);
    }
    free(p);
}

void fake_deliver(FAKE_PIPE *p, const void *data, size_t length)
{
    TRANSFER *t = malloc(sizeof(*t) + length), **at;
    assert(t);
    t->next = NULL;
    t->length = length;
    if (length)
        memcpy(t->data, data, length);
    lock();
    for (at = &p->transfers; *at; at = &(*at)->next)
        ;
    *at = t;
    changed();
    unlock();
}

void fake_break(FAKE_PIPE *p, NTSTATUS status)
{
    lock();
    p->broken = status;
    changed();
    unlock();
}

void fake_stall(FAKE_PIPE *p, int stalled)
{
    lock();
    p->stalled = stalled;
    changed();
    unlock();
}

void fake_jam(FAKE_PIPE *p, size_t arrived, void (*stopped)(void))
{
    lock();
    p->arrived = arrived;
    p->stopped = stopped;
    unlock();
    fake_stall(p, 1);
}

int fake_pending(FAKE_PIPE *p)
{
    int n;
    lock();
    n = p->flying;
    unlock();
    return n;
}

void fake_init(void)
{
    pthread_condattr_t a;
    int i;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&fake_change, &a);
    for (i = 0; i < 4; i++) {
        pthread_t t;
        pthread_create(&t, NULL, i ? completer : dispatcher, NULL);
        pthread_detach(t);
    }
}

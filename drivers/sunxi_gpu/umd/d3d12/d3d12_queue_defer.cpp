/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_queue_defer.cpp - Command lists behind a Wait that has not passed yet.
 *
 * Command lists run when ExecuteCommandLists is called. That is too early when
 * the queue waits for a fence that another queue or the CPU signals later. Such
 * lists, and all that follow them on the queue, go to a thread of the queue:
 *
 *   context of the queue:  [Wait of the application] [signal Passed = n] [wait Done = n] [Signal of the application]
 *   thread of the queue:                              wait Passed = n, run the lists, signal Done = n
 *
 * The runtime queues the Wait and the Signal of the application itself, and the
 * scheduler of Windows keeps the order. Without such a Wait there is no thread:
 * the signal has passed at once and the lists run in the call.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

struct DeferredLists {
    DeferredLists                 *Next;
    UINT64                         Passed;      /* 0: only behind the lists before it */
    UINT64                         Done;
    UINT                           Count;
    GpuUmdCommandList             *Lists;       /* only Device, Ops, OpCount and Shares */
    D3D12DDI_HCOMMANDLIST         *Handles;
};

struct GpuUmdQueueWorker {
    GpuUmdCommandQueue            *Queue;
    HANDLE                         Thread;
    HANDLE                         Stop;        /* manual reset */
    HANDLE                         Work;
    HANDLE                         PassedEvent;
    HANDLE                         Quiet;       /* manual reset: nothing to do, or held by a Wait */
    D3DKMT_HANDLE                  Passed;
    D3DKMT_HANDLE                  Done;
    const volatile UINT64         *PassedNow;
    UINT64                         PassedLast;
    UINT64                         DoneLast;
    SRWLOCK                        Lock;        /* of the members below */
    DeferredLists                 *Head;
    DeferredLists                 *Tail;
    UINT                           Pending;     /* also the one that runs */
    bool                           Held;
};

/* ---------- Recorded operations with more than one user ---------- */

static bool ShareOps(GpuUmdCommandList *to, GpuUmdCommandList *from)
{
    if (!from->Shares) {
        auto *shares = static_cast<volatile LONG *>(malloc(sizeof(LONG)));
        if (!shares) return false;
        *shares = 1;
        from->Shares = shares;
    }
    InterlockedIncrement(from->Shares);
    to->Device = from->Device;
    to->Ops = from->Ops;
    to->OpCount = from->OpCount;
    to->Shares = from->Shares;
    return true;
}

/* False: another user keeps the operations, the list has none now. */
bool ReleaseOps(GpuUmdCommandList *cl)
{
    if (cl->Shares) {
        if (InterlockedDecrement(cl->Shares) != 0) {
            cl->Shares = nullptr;
            cl->Ops = nullptr;
            cl->OpCount = 0u;
            cl->OpCap = 0u;
            return false;
        }
        free(const_cast<LONG *>(cl->Shares));
        cl->Shares = nullptr;
    }
    FreeRecordedOpPayloads(cl);
    return true;
}

static void FreeDeferred(DeferredLists *d)
{
    if (!d) return;
    for (UINT i = 0u; d->Lists && i < d->Count; ++i) {
        if (d->Lists[i].Ops && ReleaseOps(&d->Lists[i])) free(d->Lists[i].Ops);
    }
    free(d->Lists);
    free(d->Handles);
    free(d);
}

/* ---------- The thread ---------- */

static DWORD WINAPI WorkerMain(void *parameter)
{
    auto *w = static_cast<GpuUmdQueueWorker *>(parameter);
    GpuUmdCommandQueue *q = w->Queue;
    GpuUmdDevice *dev = q->Device;
    for (;;) {
        AcquireSRWLockExclusive(&w->Lock);
        DeferredLists *d = w->Head;
        if (d) {
            w->Head = d->Next;
            if (!w->Head) w->Tail = nullptr;
            w->Held = d->Passed && *w->PassedNow < d->Passed;
            if (w->Held) SetEvent(w->Quiet);
        }
        ReleaseSRWLockExclusive(&w->Lock);
        if (!d) {
            const HANDLE any[2] = { w->Stop, w->Work };
            if (WaitForMultipleObjects(2u, any, FALSE, INFINITE) != WAIT_OBJECT_0 + 1u) return 0u;
            continue;
        }

        if (w->Held) {
            D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
            wait.ObjectCount = 1u;
            wait.ObjectHandleArray = &w->Passed;
            wait.FenceValueArray = &d->Passed;
            wait.hAsyncEvent = w->PassedEvent;
            /* A failure means that the device is gone: the lists do no harm then. */
            if (SUCCEEDED(dev->KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb(dev->hRTDevice.handle, &wait))) {
                const HANDLE any[2] = { w->Stop, w->PassedEvent };
                if (WaitForMultipleObjects(2u, any, FALSE, INFINITE) != WAIT_OBJECT_0 + 1u) {
                    FreeDeferred(d);
                    return 0u;
                }
            }
            AcquireSRWLockExclusive(&w->Lock);
            w->Held = false;
            ResetEvent(w->Quiet);
            ReleaseSRWLockExclusive(&w->Lock);
        }

        TraceFmt(L"sunxi_gpu_d3d12: node %u runs deferred lists %llu", q->NodeOrdinal, d->Done);
        if (!q->Failed) RunCommandLists(q, d->Count, d->Handles, false);

        D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU done = {};
        done.ObjectCount = 1u;
        done.ObjectHandleArray = &w->Done;
        done.FenceValueArray = &d->Done;
        const HRESULT hr = dev->KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb(dev->hRTDevice.handle, &done);
        if (FAILED(hr)) TraceFmt(L"sunxi_gpu_d3d12: signal of deferred lists failed 0x%08lx", hr);
        FreeDeferred(d);

        AcquireSRWLockExclusive(&w->Lock);
        if (--w->Pending == 0u) SetEvent(w->Quiet);
        ReleaseSRWLockExclusive(&w->Lock);
    }
}

static void DestroyFenceObject(GpuUmdDevice *dev, D3DKMT_HANDLE fence)
{
    if (!fence) return;
    D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT d = {};
    d.hSyncObject = fence;
    dev->KTCallbacks.pfnDestroySynchronizationObjectCb(dev->hRTDevice.handle, &d);
}

static HRESULT CreateFenceObject(GpuUmdDevice *dev, D3DKMT_HANDLE *fence, const volatile UINT64 **now)
{
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 sync = {};
    sync.Info.Type = D3DDDI_MONITORED_FENCE;
    const HRESULT hr = dev->KTCallbacks.pfnCreateSynchronizationObject2Cb(dev->hRTDevice.handle, &sync);
    if (FAILED(hr)) return hr;
    *fence = sync.hSyncObject;
    if (now) *now = static_cast<const volatile UINT64 *>(sync.Info.MonitoredFence.FenceValueCPUVirtualAddress);
    return S_OK;
}

/* The application has released the queue: what it still holds can never be asked for. */
void DestroyQueueWorker(GpuUmdCommandQueue *q)
{
    GpuUmdQueueWorker *w = q->Worker;
    if (!w) return;
    q->Worker = nullptr;
    if (w->Thread) {
        SetEvent(w->Stop);
        WaitForSingleObject(w->Thread, INFINITE);
        CloseHandle(w->Thread);
    }
    while (w->Head) {
        DeferredLists *d = w->Head;
        w->Head = d->Next;
        FreeDeferred(d);
    }
    DestroyFenceObject(q->Device, w->Passed);
    DestroyFenceObject(q->Device, w->Done);
    if (w->Stop) CloseHandle(w->Stop);
    if (w->Work) CloseHandle(w->Work);
    if (w->PassedEvent) CloseHandle(w->PassedEvent);
    if (w->Quiet) CloseHandle(w->Quiet);
    free(w);
}

static GpuUmdQueueWorker *QueueWorker(GpuUmdCommandQueue *q)
{
    if (q->Worker) return q->Worker;
    const auto &cb = q->Device->KTCallbacks;
    if (!cb.pfnWaitForSynchronizationObjectFromGpuCb || !cb.pfnSignalSynchronizationObjectFromCpuCb) return nullptr;
    auto *w = static_cast<GpuUmdQueueWorker *>(calloc(1u, sizeof(GpuUmdQueueWorker)));
    if (!w) return nullptr;
    w->Queue = q;
    InitializeSRWLock(&w->Lock);
    w->Stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    w->Work = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    w->PassedEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    w->Quiet = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    q->Worker = w;
    if (w->Stop && w->Work && w->PassedEvent && w->Quiet &&
        SUCCEEDED(CreateFenceObject(q->Device, &w->Passed, &w->PassedNow)) && w->PassedNow &&
        SUCCEEDED(CreateFenceObject(q->Device, &w->Done, nullptr))) {
        return w;
    }
    TraceFmt(L"sunxi_gpu_d3d12: no fences for the order of the queue");
    DestroyQueueWorker(q);
    return nullptr;
}

/* ---------- For the entry points of the queue ---------- */

bool QueueBusy(GpuUmdCommandQueue *q)
{
    GpuUmdQueueWorker *w = q->Worker;
    if (!w) return false;
    AcquireSRWLockShared(&w->Lock);
    const bool busy = w->Pending != 0u;
    ReleaseSRWLockShared(&w->Lock);
    return busy;
}

/* For operations that cannot be deferred: after all lists that can run now. Lists
 * held by a Wait stay: this thread may be the one that has yet to signal. */
void SettleQueue(GpuUmdCommandQueue *q)
{
    if (q && q->Worker) WaitForSingleObject(q->Worker->Quiet, INFINITE);
}

/* False: run the lists now.
 * The runtime gives the fences of the application to the scheduler and does not tell
 * the driver. So ask the scheduler: a signal on the context of the queue has passed
 * when the call returns, unless the context is behind a Wait. */
bool DeferCommandLists(GpuUmdCommandQueue *q, UINT count, CONST D3D12DDI_HCOMMANDLIST *lists)
{
    GpuUmdQueueWorker *w = QueueWorker(q);
    if (!w) return false;
    const auto &cb = q->Device->KTCallbacks;
    const HANDLE device = q->Device->hRTDevice.handle;
    const bool busy = QueueBusy(q);

    UINT64 passed = w->PassedLast + 1u;
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU sig = {};
    sig.hContext = q->KmtContext;
    sig.ObjectCount = 1u;
    sig.ObjectHandleArray = &w->Passed;
    sig.MonitoredFenceValueArray = &passed;
    const HRESULT hrSignal = cb.pfnSignalSynchronizationObjectFromGpuCb(device, &sig);
    if (SUCCEEDED(hrSignal)) {
        w->PassedLast = passed;
    } else {
        TraceFmt(L"sunxi_gpu_d3d12: signal behind a Wait failed 0x%08lx", hrSignal);
        passed = 0u;
    }
    if (!busy && *w->PassedNow >= passed) return false;
    if (!w->Thread) w->Thread = CreateThread(nullptr, 0u, WorkerMain, w, 0u, nullptr);
    if (!w->Thread) {
        TraceFmt(L"sunxi_gpu_d3d12: no thread for the lists behind a Wait");
        return false;
    }

    auto *d = static_cast<DeferredLists *>(calloc(1u, sizeof(DeferredLists)));
    if (d) {
        d->Count = count;
        d->Lists = static_cast<GpuUmdCommandList *>(calloc(count ? count : 1u, sizeof(GpuUmdCommandList)));
        d->Handles = static_cast<D3D12DDI_HCOMMANDLIST *>(calloc(count ? count : 1u, sizeof(D3D12DDI_HCOMMANDLIST)));
    }
    bool ok = d && d->Lists && d->Handles;
    for (UINT i = 0u; ok && i < count; ++i) {
        auto *cl = static_cast<GpuUmdCommandList *>(lists[i].pDrvPrivate);
        if (!cl || !cl->Ops) continue;
        ok = ShareOps(&d->Lists[i], cl);
        if (ok) d->Handles[i].pDrvPrivate = &d->Lists[i];
    }
    if (ok) {
        const UINT64 next = w->DoneLast + 1u;
        D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {};
        wait.hContext = q->KmtContext;
        wait.ObjectCount = 1u;
        wait.ObjectHandleArray = &w->Done;
        wait.MonitoredFenceValueArray = &next;
        const HRESULT hr = cb.pfnWaitForSynchronizationObjectFromGpuCb(device, &wait);
        ok = SUCCEEDED(hr);
        if (ok) d->Done = w->DoneLast = next;
        else TraceFmt(L"sunxi_gpu_d3d12: wait for deferred lists failed 0x%08lx", hr);
    }
    if (!ok) {
        FreeDeferred(d);
        SettleQueue(q);
        return false;
    }
    d->Passed = passed;
    TraceFmt(L"sunxi_gpu_d3d12: node %u defers lists %llu behind wait %llu", q->NodeOrdinal, d->Done, passed);
    AcquireSRWLockExclusive(&w->Lock);
    if (w->Tail) w->Tail->Next = d;
    else w->Head = d;
    w->Tail = d;
    ++w->Pending;
    if (!w->Held) ResetEvent(w->Quiet);
    ReleaseSRWLockExclusive(&w->Lock);
    SetEvent(w->Work);
    return true;
}

} // namespace sunxi_d3d12

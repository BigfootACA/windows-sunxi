/* SPDX-License-Identifier: GPL-2.0-or-later */
// Linux host test. KMT callbacks store GPU VAs, not a packet snapshot.
// The simulated scheduler fetches the command much later, so premature
// packet reuse corrupts these tests just as it would on a real queue.
#pragma once
#include <atomic>
#include <cstdlib>
#include <deque>
constexpr HRESULT DXGI_ERROR_DEVICE_REMOVED = -5;
#include "../umd12/ordered_queue.h"
struct NpuUmdHeapResource {
    void *CpuBase;
    uint64_t GpuVa;
};
struct D3DDDICB_SUBMITCOMMAND {
    uint64_t Commands;
    unsigned CommandLength, BroadcastContextCount;
    void *BroadcastContext[1];
};
struct D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU {
    void *hContext;
    unsigned ObjectCount;
    const unsigned *ObjectHandleArray;
    const uint64_t *MonitoredFenceValueArray;
};
struct NpuUmdDevice {
    struct { void *handle; } hRTDevice;
    struct {
        HRESULT (*pfnSubmitCommandCb)(void *, const D3DDDICB_SUBMITCOMMAND *);
        HRESULT (*pfnSignalSynchronizationObjectFromGpuCb)(void *, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *);
    } KTCallbacks;
    std::deque<std::array<uint8_t,4096>> memory;
    std::deque<uint64_t> pending;
    uint64_t completed = 0, signaled = 0, waits = 0;
    bool noMemory = false, failedSignal = false, failedSubmit = false;
    void *resolve(uint64_t address) {
        assert(address >= 0x2000000 && !(address % PacketStride));
        return memory.at((address - 0x2000000) / 4096).data() + address%4096;
    }
    SUNXI_NPU_CMD_PACKET take() {
        assert(!pending.empty() && completed < signaled);
        SUNXI_NPU_CMD_PACKET cmd;
        std::memcpy(&cmd, resolve(pending.front()), sizeof(cmd));
        pending.pop_front();
        ++completed;
        return cmd;
    }
};
struct NpuUmdCommandQueue {
    NpuUmdDevice *Device;
    void *KmtContext;
    PacketPage<NpuUmdHeapResource> Command;
    const volatile UINT64 *Progress;
    unsigned Fence;
    UINT64 FenceValue;
    bool Failed;
};
static HRESULT AllocateBuffer(NpuUmdDevice *d, uint64_t bytes, NpuUmdHeapResource *resource)
{
    assert(bytes == GpuPageBytes);
    if (d->noMemory) return E_OUTOFMEMORY;
    resource->GpuVa = 0x2000000 + d->memory.size() * 4096;
    resource->CpuBase = d->memory.emplace_back().data();
    return S_OK;
}
static HRESULT WaitFence(NpuUmdDevice *d, unsigned, uint64_t target)
{
    assert(d->signaled == target && d->pending.size() == 1);
    ++d->waits;
    d->take();
    return S_OK;
}
#define MemoryBarrier() std::atomic_thread_fence(std::memory_order_seq_cst)
#include "../umd12/submit_packet.inl"
#undef MemoryBarrier

struct QueueTest {
    NpuUmdDevice device = {};
    NpuUmdCommandQueue queue = {};
    QueueTest() {
        device.hRTDevice.handle = &device;
        queue.Device = &device;
        queue.KmtContext = &device;
        queue.Progress = &device.completed;
        queue.Fence = 99;
        assert(AllocateBuffer(&device, 4096, &queue.Command.memory) == S_OK);
        device.KTCallbacks.pfnSubmitCommandCb = [](void *p, const D3DDDICB_SUBMITCOMMAND *args) {
            auto &dev = *static_cast<NpuUmdDevice *>(p);
            assert(args->BroadcastContextCount == 1 && args->BroadcastContext[0] == p);
            assert(args->CommandLength == sizeof(SUNXI_NPU_CMD_PACKET));
            assert(std::find(dev.pending.begin(), dev.pending.end(), args->Commands) == dev.pending.end());
            if (dev.failedSubmit) return E_FAIL;
            dev.pending.push_back(args->Commands);
            return S_OK;
        };
        device.KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb =
            [](void *p, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *args) {
            auto &dev = *static_cast<NpuUmdDevice *>(p);
            assert(args->hContext == p && args->ObjectCount == 1 && *args->ObjectHandleArray == 99);
            if (dev.failedSignal) return E_FAIL;
            assert(*args->MonitoredFenceValueArray == ++dev.signaled);
            return S_OK;
        };
    }
    ~QueueTest() {
        while (queue.Command.next) {
            auto *p = queue.Command.next;
            queue.Command.next = p->next;
            std::free(p);
        }
    }
    HRESULT put(const SUNXI_NPU_CMD_PACKET &cmd) { return SubmitPacket(&queue, cmd); }
};

using LONG64 = int64_t;
struct NpuUmdFence { NpuUmdDevice *Device; volatile UINT64 Value; };
struct D3D12DDI_HCOMMANDQUEUE { void *pDrvPrivate; };
struct D3D12DDIARG_FENCE_OPERATION {
    struct { void *pDrvPrivate; } Fence;
    UINT64 Value;
    unsigned PhysicalAdapterMask;
};
static unsigned failures;
static void ReportUnsupported(NpuUmdDevice *) { ++failures; }
#define APIENTRY
#define VOID void
#define InterlockedExchange64(ptr, v) __atomic_exchange_n(ptr, v, __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange64(ptr, v, expected) __atomic_load_n(ptr, __ATOMIC_SEQ_CST)
#include "../umd12/queue_fence.inl"
#undef APIENTRY
#undef VOID
#undef InterlockedExchange64
#undef InterlockedCompareExchange64

static void CheckQueue()
{
    QueueTest consumer;
    auto producer = consumer.queue;
    NpuUmdFence fence = {&consumer.device, 0};
    D3D12DDIARG_FENCE_OPERATION op = {{&fence}, 7, 0};
    CqWaitForFence({&consumer.queue}, &op);
    assert(!consumer.queue.Failed && op.PhysicalAdapterMask == 1 && fence.Value == 0);
    op.PhysicalAdapterMask = 0;
    CqSignalFence({&producer}, &op);
    assert(op.PhysicalAdapterMask == 1 && fence.Value == 0);
    producer.Failed = true;
    CqSignalFence({&producer}, &op);
    assert(!op.PhysicalAdapterMask && fence.Value == 0);
    consumer.queue.Progress = nullptr;
    CqSignalFence({&consumer.queue}, &op);
    assert(fence.Value == 7 && op.PhysicalAdapterMask == 1);
    ++op.Value;
    CqWaitForFence({&consumer.queue}, &op);
    assert(consumer.queue.Failed && failures == 1 && !op.PhysicalAdapterMask);
    puts("PASS DDI adapter masks, pending wait, failed signal suppression and legacy fence");
    QueueTest q;
    SUNXI_NPU_CMD_PACKET cmd = {};
    unsigned taken = 0;
    for (unsigned i = 1; i <= 128; ++i) {
        cmd.Param0 = i;
        assert(q.put(cmd) == S_OK);
        if (i % 8 == 0 && i > 32) {
            for (unsigned k = 0; k < 8; ++k) assert(q.device.take().Param0 == ++taken);
        }
    }
    while (!q.device.pending.empty()) assert(q.device.take().Param0 == ++taken);
    assert(taken == 128 && q.device.memory.size() == 3 && !q.device.waits);
    q.device.failedSignal = true;
    assert(q.put(cmd) == E_FAIL && q.queue.Failed);
    assert(q.put(cmd) == DXGI_ERROR_DEVICE_REMOVED && q.device.pending.size() == 1);
    QueueTest starved;
    starved.device.noMemory = true;
    for (unsigned i = 1; i <= 16; ++i) {
        cmd.Param0 = i;
        assert(starved.put(cmd) == S_OK);
    }
    assert(starved.put(cmd) == E_OUTOFMEMORY && !starved.queue.Command.next);
    for (unsigned i = 1; i <= 16; ++i) assert(starved.device.take().Param0 == i);
    QueueTest lost;
    lost.device.completed = UINT64_MAX;
    assert(lost.put(cmd) == DXGI_ERROR_DEVICE_REMOVED && lost.device.pending.empty());
    QueueTest sync;
    sync.queue.Progress = nullptr;
    for (unsigned i = 0; i < 64; ++i) assert(sync.put(cmd) == S_OK);
    assert(sync.device.waits == 64 && sync.device.memory.size() == 1);
    puts("PASS 128 deferred KMT fetches, page retirement, signal failure, exhaustion and legacy waits");
}

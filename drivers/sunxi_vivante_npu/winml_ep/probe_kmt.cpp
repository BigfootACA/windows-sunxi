/* SPDX-License-Identifier: GPL-2.0-or-later */
// Submit the production GPUVA packets over the public WDDM KMT API.
// This exercises the KMD independently of D3D12 metacommand discovery.
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
typedef LONG NTSTATUS;
#include <d3dkmthk.h>
#include <cstdio>
#include <cstring>
#include "sunxi_npu_ep.h"
#include "gpuva_sample.h"
#include "../umd12/ordered_queue.h"
#include "../umd12/gpu_convolution.inl"

namespace {
struct Failure {};
void require(bool ok, const char *what)
{
    if (ok) return;
    std::fprintf(stderr,"GPUVA %s\n",what);
    throw Failure{};
}

void check(NTSTATUS status, const char *what)
{
    if (status == STATUS_SUCCESS) return;
    std::fprintf(stderr,"GPUVA %s status=0x%08lx\n",what,status);
    throw Failure{};
}

struct ComputeQueue {
    D3DKMT_HANDLE adapter = 0, device = 0, context = 0, fence = 0;
    D3DKMT_CREATEPAGINGQUEUE paging = {};
    struct Buffer {
        D3DKMT_HANDLE allocation = 0;
        uint8_t *cpu = nullptr;
        uint64_t va = 0, size = 0;
    } commands, upload, tensor, readback;
    uint64_t value = 0;
    unsigned packets = 0;
    ComputeQueue() = default;
    ComputeQueue(const ComputeQueue &) = delete;
    ComputeQueue &operator=(const ComputeQueue &) = delete;

    void wait(D3DKMT_HANDLE object, UINT64 target)
    {
        D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w = {};
        w.hDevice = device;
        w.ObjectCount = 1;
        w.ObjectHandleArray = &object;
        w.FenceValueArray = &target;
        HANDLE event = CreateEventW(nullptr,FALSE,FALSE,nullptr);
        require(event != nullptr,"fence event creation failed");
        w.hAsyncEvent = event;
        NTSTATUS status = D3DKMTWaitForSynchronizationObjectFromCpu(&w);
        const DWORD result = status == STATUS_SUCCESS ? WaitForSingleObject(event,10000) : WAIT_FAILED;
        CloseHandle(event);
        check(status,"wait");
        require(result == WAIT_OBJECT_0,"monitored fence timeout");
        MemoryBarrier();
    }

    void allocate(Buffer &buf, unsigned bytes)
    {
        SUNXI_NPU_ALLOC_PRIVATE_DATA data = {};
        data.Magic = SUNXI_NPU_UAPI_MAGIC;
        data.Version = SUNXI_NPU_UAPI_VERSION;
        data.Flags = SUNXI_NPU_ALLOC_FLAG_TENSOR;
        data.Alignment = GpuPageBytes;
        data.SizeBytes = bytes;
        D3DDDI_ALLOCATIONINFO2 info = {};
        info.pPrivateDriverData = &data;
        info.PrivateDriverDataSize = sizeof(data);
        D3DKMT_CREATEALLOCATION a = {};
        a.hDevice = device;
        a.NumAllocations = 1;
        a.pAllocationInfo2 = &info;
        check(D3DKMTCreateAllocation2(&a),"create allocation");
        buf.allocation = info.hAllocation;
        buf.size = bytes;
        D3DDDI_MAPGPUVIRTUALADDRESS map = {};
        map.hPagingQueue = paging.hPagingQueue;
        map.hAllocation = buf.allocation;
        map.SizeInPages = bytes / GpuPageBytes;
        map.MinimumAddress = 0x02000000;
        map.MaximumAddress = 0xffffffff;
        map.Protection.Write = 1;
        NTSTATUS status = D3DKMTMapGpuVirtualAddress(&map);
        if (status != STATUS_PENDING) check(status,"map VA");
        buf.va = map.VirtualAddress;
        if (status == STATUS_PENDING) wait(paging.hSyncObject,map.PagingFenceValue);
        require(SunxiGpuRange(buf.va,bytes) != 0,"invalid VA");
        D3DDDI_MAKERESIDENT live = {};
        live.hPagingQueue = paging.hPagingQueue;
        live.NumAllocations = 1;
        live.AllocationList = &buf.allocation;
        status = D3DKMTMakeResident(&live);
        if (status == STATUS_PENDING) wait(paging.hSyncObject,live.PagingFenceValue);
        else check(status,"make resident");
        D3DKMT_LOCK2 lock = {};
        lock.hDevice = device;
        lock.hAllocation = buf.allocation;
        check(D3DKMTLock2(&lock),"map CPU");
        buf.cpu = static_cast<uint8_t *>(lock.pData);
        require(buf.cpu != nullptr,"missing CPU mapping");
    }

    void open(const SUNXI_NPU_EP_DEVICE_INFO &info)
    {
        D3DKMT_OPENADAPTERFROMLUID selected = {};
        selected.AdapterLuid = {info.AdapterLuidLow,info.AdapterLuidHigh};
        check(D3DKMTOpenAdapterFromLuid(&selected),"open adapter");
        adapter = selected.hAdapter;
        D3DKMT_CREATEDEVICE d = {};
        d.hAdapter = adapter;
        check(D3DKMTCreateDevice(&d),"create device");
        device = d.hDevice;
        paging.hDevice = device;
        check(D3DKMTCreatePagingQueue(&paging),"create paging queue");
        D3DKMT_CREATECONTEXTVIRTUAL c = {};
        c.hDevice = device;
        c.EngineAffinity = 1;
        check(D3DKMTCreateContextVirtual(&c),"create virtual context");
        context = c.hContext;
        D3DKMT_CREATESYNCHRONIZATIONOBJECT2 sync = {};
        sync.hDevice = device;
        sync.Info.Type = D3DDDI_MONITORED_FENCE;
        check(D3DKMTCreateSynchronizationObject2(&sync),"create monitored fence");
        fence = sync.hSyncObject;
        allocate(commands,8*GpuPageBytes);
        allocate(upload,gpuva_sample::Storage);
        allocate(tensor,gpuva_sample::Storage);
        allocate(readback,gpuva_sample::Storage);
    }

    void submit(const SUNXI_NPU_CMD_PACKET &packet)
    {
        require(packets < commands.size/PacketStride,"command pool exhausted");
        const unsigned offset = packets*PacketStride;
        std::memcpy(commands.cpu+offset,&packet,sizeof(packet));
        MemoryBarrier();
        D3DKMT_SUBMITCOMMAND submit = {};
        submit.Commands = commands.va+offset;
        submit.CommandLength = sizeof(packet);
        submit.BroadcastContextCount = 1;
        submit.BroadcastContext[0] = context;
        check(D3DKMTSubmitCommand(&submit),"submit command");
        ++packets;
    }

    unsigned retire()
    {
        D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU signal = {};
        signal.hContext = context;
        signal.ObjectCount = 1;
        signal.ObjectHandleArray = &fence;
        signal.MonitoredFenceValueArray = &value;
        ++value;
        check(D3DKMTSignalSynchronizationObjectFromGpu(&signal),"signal fence");
        wait(fence,value);
        const unsigned count = packets;
        packets = 0;
        return count;
    }

    bool release(Buffer &b)
    {
        if (!b.allocation) return true;
        bool ok = true;
        if (b.cpu) {
            D3DKMT_UNLOCK2 unlock = {};
            unlock.hDevice = device;
            unlock.hAllocation = b.allocation;
            if (D3DKMTUnlock2(&unlock)) ok = false;
        }
        if (b.va) {
            D3DKMT_FREEGPUVIRTUALADDRESS freeVa = {};
            freeVa.hAdapter = adapter;
            freeVa.BaseAddress = b.va;
            freeVa.Size = b.size;
            if (D3DKMTFreeGpuVirtualAddress(&freeVa)) ok = false;
        }
        D3DKMT_DESTROYALLOCATION2 destroy = {};
        destroy.hDevice = device;
        destroy.phAllocationList = &b.allocation;
        destroy.AllocationCount = 1;
        if (D3DKMTDestroyAllocation2(&destroy)) ok = false;
        b = {};
        return ok;
    }

    bool close()
    {
        bool ok = true;
        if (context) {
            D3DKMT_DESTROYCONTEXT desc = {context};
            if (D3DKMTDestroyContext(&desc)) ok = false;
            context = 0;
        }
        if (fence) {
            D3DKMT_DESTROYSYNCHRONIZATIONOBJECT desc = {fence};
            if (D3DKMTDestroySynchronizationObject(&desc)) ok = false;
            fence = 0;
        }
        if (ok) {
            if (!release(readback)) ok = false;
            if (!release(tensor)) ok = false;
            if (!release(upload)) ok = false;
            if (!release(commands)) ok = false;
        }
        if (paging.hPagingQueue) {
            D3DDDI_DESTROYPAGINGQUEUE desc = {paging.hPagingQueue};
            if (D3DKMTDestroyPagingQueue(&desc)) ok = false;
            paging = {};
        }
        if (device) {
            D3DKMT_DESTROYDEVICE desc = {device};
            if (D3DKMTDestroyDevice(&desc)) ok = false;
            device = 0;
        }
        if (adapter) {
            D3DKMT_CLOSEADAPTER desc = {adapter};
            if (D3DKMTCloseAdapter(&desc)) ok = false;
            adapter = 0;
        }
        return ok;
    }
    ~ComputeQueue() { if (adapter) close(); }
};

void run(ComputeQueue &q, SUNXI_NPU_EP_HANDLE ep, const gpuva_sample::Case &sample)
{
    using namespace gpuva_sample;
    sample.init(q.upload.cpu);
    std::memset(q.readback.cpu,0xdd,Storage);
    const uint64_t zeros = 0x02808080ull | (uint64_t(sample.filters-1)<<32) |
        (uint64_t(sample.groups-1)<<43) | (uint64_t(sample.images-1)<<54);
    const SUNXI_QCONV_CREATE op = {sample.w,sample.h,0x3f800000,zeros};
    const SUNXI_QCONV_EXECUTE binding = {q.tensor.va+sample.offset(0),q.tensor.va+sample.offset(3),
        q.tensor.va+sample.offset(6),q.tensor.va+sample.offset(9)};
    SUNXI_GPU_PLAN plan = {};
    require(SunxiGpuPlan(&op,&plan) && SunxiGpuBindings(&plan,&binding),"invalid GPUVA graph");
    auto emit = [&](const SUNXI_NPU_CMD_PACKET &cmd) { q.submit(cmd); return S_OK; };
    SUNXI_NPU_EP_DEVICE_INFO before = {}, after = {};
    require(!SunxiNpuEpQueryDeviceInfo(ep,&before),"missing counters");
    require(SUCCEEDED(RunGpuCopy(q.tensor.va,q.upload.va,Storage,emit)),"upload");
    const uint32_t poison[4] = {0x71,0,0,0};
    require(SUCCEEDED(RunGpuFill(binding.Output,sample.outputs(),1,poison,emit)),"fill");
    require(SUCCEEDED(RunGpuConvolution(op,binding,emit)),"convolution");
    require(SUCCEEDED(RunGpuCopy(q.readback.va,q.tensor.va,Storage,emit)),"readback");
    const unsigned packets = q.retire();
    require(!SunxiNpuEpQueryDeviceInfo(ep,&after),"missing counters");
    const unsigned start = sample.offset(9), finish = start + sample.outputs();
    unsigned differences = 0, outside = 0;
    for (unsigned i = 0; i < Storage; ++i) {
        if (i >= start && i < finish) differences += unsigned(q.readback.cpu[i] != sample.expected(i-start));
        else outside += unsigned(q.readback.cpu[i] != q.upload.cpu[i]);
    }
    const auto jobs = after.JobsCompleted-before.JobsCompleted;
    std::printf("KMT fence=%llu packets=%u tiles=%u outputs=%u mismatches=%u outside=%u completions=%llu\n",
        q.value,packets,plan.Commands,sample.outputs(),differences,outside,jobs);
    require(!differences && !outside && after.AdapterLuidLow == before.AdapterLuidLow &&
            after.AdapterLuidHigh == before.AdapterLuidHigh && before.FaultCount == after.FaultCount &&
            jobs >= 2ull*plan.Commands && after.JobsSubmitted-before.JobsSubmitted == jobs,
            "GPUVA output or accelerator counters differ");
}
} // namespace

extern "C" int CheckKmt(SUNXI_NPU_EP_HANDLE ep, int stress)
{
    try {
        SUNXI_NPU_EP_DEVICE_INFO info = {};
        const unsigned caps = SUNXI_NPU_CAP_MCDM_GPUVA | SUNXI_NPU_CAP_GPUVA_TILES |
                              SUNXI_NPU_CAP_ORDERED_COPY | SUNXI_NPU_CAP_ORDERED_FILL;
        require(!SunxiNpuEpQueryDeviceInfo(ep,&info) && (info.Capabilities & caps) == caps,
                "missing GPUVA capabilities");
        const unsigned batch = stress ? 12 : 1;
        const unsigned epochs = stress ? 4 : 1;
        for (unsigned i = 0; i < epochs; ++i) {
            ComputeQueue queues[12];
            for (unsigned j = 0; j < batch; ++j) queues[j].open(info);
            for (unsigned j = 0; j < batch; ++j) run(queues[j],ep,gpuva_sample::Rgb);
            for (unsigned j = batch; j > 0; --j) {
                auto &q = queues[j-1];
                run(q,ep,gpuva_sample::Tiled);
                require(q.value == 2 && q.close(),"queue teardown");
            }
        }
        std::printf("PASS KMT GPUVA upload, fill, convolution, readback and teardown, "
                    "%u live queues, %u lifetimes, %u output values\n",
                    batch,epochs*batch,epochs*batch*(gpuva_sample::Rgb.outputs()+gpuva_sample::Tiled.outputs()));
        return 0;
    } catch (const Failure &) {
        return 10;
    }
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
// Offline mock of D3D12 method calls and VA translation around production
// tensor lowering, queue expansion, kernel capture and scatter functions.
#include <algorithm>
#include <array>
#include <vector>
#include "offline_provider.cpp"
#include "../winml_ep/directml.cpp"
#include "../winml_ep/gpuva_sample.h"
#include "../umd12/gpu_convolution.inl"
#include "queue_mock.h"

using BOOLEAN = bool;
using PUCHAR = uint8_t *;
using UCHAR = uint8_t;
using NTSTATUS = int;
using std::min;
constexpr NTSTATUS STATUS_SUCCESS = 0, STATUS_INVALID_PARAMETER = -1, STATUS_DEVICE_DATA_ERROR = -2;
constexpr BOOLEAN TRUE = true, FALSE = false;
constexpr size_t PAGE_SIZE = 4096;
#define RtlCopyMemory std::memcpy

// Adjacent VA pages are never adjacent in host memory. Reserve a guard
// page between tensors and deny writes to input, filter and bias.
struct NPU_CONTEXT_OBJ {
    static constexpr uint64_t Base = 0x01000000;
    std::vector<std::vector<uint8_t>> pages;
    std::vector<bool> writable;
    uint64_t add(const std::vector<uint8_t> &data, bool write) {
        const uint64_t start = Base + pages.size() * PAGE_SIZE;
        for (size_t i = 0; i < data.size(); i += PAGE_SIZE) {
            pages.emplace_back(PAGE_SIZE, 0x55);
            std::memcpy(pages.back().data(), &data[i], min(PAGE_SIZE, data.size()-i));
            writable.push_back(write);
        }
        pages.emplace_back();
        writable.push_back(false);
        return start;
    }
    uint8_t at(uint64_t address) const {
        return pages.at((address - Base) / PAGE_SIZE).at(address % PAGE_SIZE);
    }
};

static PUCHAR NpuVaPage(NPU_CONTEXT_OBJ *ctx, uint64_t va, size_t size, BOOLEAN write)
{
    const size_t index = (va - ctx->Base) / PAGE_SIZE;
    const size_t offset = va % PAGE_SIZE;
    if (va < ctx->Base || index >= ctx->pages.size() || ctx->pages[index].empty() ||
        !size || size > PAGE_SIZE - offset || (write && !ctx->writable[index])) return nullptr;
    return &ctx->pages[index][offset];
}
#include "../sunxi_npu_gpuva_io.inl"

static void CheckFills()
{
    for (uint32_t period : {1u,2u,4u,8u,12u,16u}) {
        NPU_CONTEXT_OBJ mem;
        std::vector<uint8_t> bytes(24576,0x7d);
        const auto dst = mem.add(bytes,true) + 4080;
        const uint32_t length = 15000 / period * period;
        uint32_t pattern[4] = {};
        auto *p = reinterpret_cast<uint8_t *>(pattern);
        for (unsigned i = 0; i < period; ++i) p[i] = uint8_t(i+1);
        QueueTest queue;
        auto send = [&](const SUNXI_NPU_CMD_PACKET &cmd) { return queue.put(cmd); };
        assert(RunGpuFill(dst, length, period, pattern, send) == S_OK);
        assert(RunGpuFill(dst, 0, period, pattern, send) == E_INVALIDARG);
        assert(RunGpuFill(dst, length, 0, pattern, send) == E_INVALIDARG);
        assert(RunGpuFill(dst, 8, 3, pattern, send) == E_INVALIDARG);
        assert(RunGpuFill(0xfffffffc, 8, 4, pattern, send) == E_INVALIDARG);
        assert(queue.device.pending.size() == 4);
        uint32_t offset = 0;
        while (!queue.device.pending.empty()) {
            const auto cmd = queue.device.take();
            NPU_VA_COPY copy = {};
            assert(cmd.OutputGpuVa == dst + offset && cmd.DimW % period == 0);
            for (int i = 0; i < 6; ++i) {
                auto bad = cmd;
                switch (i) {
                case 0: bad.InputGpuVa = dst; break;
                case 1: bad.DimW = 4097; break;
                case 2: bad.Param1 = 0; break;
                case 3: bad.Param1 = 15; break;
                case 4: bad.Flags = 1; break;
                case 5: bad.OutputGpuVa = 0xffffffffULL; break;
                }
                assert(NpuCaptureVaFill(&mem,&bad,&copy) == STATUS_INVALID_PARAMETER);
            }
            if (!offset) {
                mem.writable[1] = false;
                assert(NpuCaptureVaFill(&mem,&cmd,&copy) == STATUS_INVALID_PARAMETER);
                mem.writable[1] = true;
                assert(mem.at(dst) == 0x7d);
            }
            assert(NpuCaptureVaFill(&mem,&cmd,&copy) == STATUS_SUCCESS);
            assert(mem.at(dst+offset) == 0x7d);
            NpuWriteSpan(&copy.Dest,copy.Data);
            offset += cmd.DimW;
        }
        assert(offset == length && mem.at(dst-1) == 0x7d && mem.at(dst+offset) == 0x7d);
        for (unsigned i = 0; i < length; ++i) assert(mem.at(dst+i) == p[i%period]);
    }
    std::puts("PASS six GPUVA fill periods, rejected invalid packets and read-only second page");
}

static void CheckCopies()
{
    NPU_CONTEXT_OBJ mem;
    std::vector<uint8_t> src(17000), dst(src.size(), 0xdd);
    for (size_t i = 0; i < src.size(); ++i) src[i] = uint8_t(i + i / 97);
    const auto input = mem.add(src, false) + 4092;
    const auto output = mem.add(dst, true) + 4080;
    QueueTest q;
    auto send = [&](const SUNXI_NPU_CMD_PACKET &cmd) { return q.put(cmd); };
    assert(RunGpuCopy(output, input, 10003, send) == S_OK);
    assert(q.device.pending.size() == 3 && !q.device.waits && mem.at(output) == 0xdd);
    assert(RunGpuCopy(input+1, input, 4097, send) == E_INVALIDARG);
    assert(RunGpuCopy(output, UINT64_MAX-200, 201, send) == E_INVALIDARG);
    assert(RunGpuCopy(output, input, 0, send) == E_INVALIDARG);
    unsigned copied = 0;
    while (!q.device.pending.empty()) {
        auto cmd = q.device.take();
        assert(cmd.DimW == (copied == 8192 ? 1811u : 4096u));
        NPU_VA_COPY copy = {};
        auto bad = cmd;
        bad.Flags = 1;
        assert(NpuCaptureVaCopy(&mem, &bad, &copy) == STATUS_INVALID_PARAMETER);
        bad = cmd;
        bad.DimW = 4097;
        assert(NpuCaptureVaCopy(&mem, &bad, &copy) == STATUS_INVALID_PARAMETER);
        bad = cmd;
        bad.OutputGpuVa = input + 8192;
        assert(NpuCaptureVaCopy(&mem, &bad, &copy) == STATUS_INVALID_PARAMETER);
        const auto page = (cmd.OutputGpuVa - mem.Base) / 4096 + 1;
        mem.writable[page] = false;
        assert(NpuCaptureVaCopy(&mem, &cmd, &copy) == STATUS_INVALID_PARAMETER);
        assert(mem.at(cmd.OutputGpuVa) == 0xdd);
        mem.writable[page] = true;
        assert(NpuCaptureVaCopy(&mem, &cmd, &copy) == STATUS_SUCCESS);
        NpuWriteSpan(&copy.Dest, copy.Data);
        copied += cmd.DimW;
    }
    assert(copied == 10003 && mem.at(output-1) == 0xdd && mem.at(output+copied) == 0xdd);
    for (unsigned i = 0; i < copied; ++i) assert(mem.at(output+i) == src[4092+i]);
    puts("PASS deferred GPUVA copy, split pages, denied tails, overlaps, exact 10003 bytes");
}

static size_t total, submissions;
static _SUNXI_NPU_EP_HANDLE simulated;
#include "test_dml_matrix.inl"

static void Graph(unsigned n, unsigned c, unsigned h, unsigned w, unsigned m, unsigned g, bool bias,
                  const gpuva_sample::Case *sample = nullptr)
{
    const unsigned depth = c/g, oh = h - 2, ow = w - 2;
    UINT sizes[10][4] = {{n,c,h,w},{1,1,1,1},{1,1,1,1},{m,depth,3,3},{1,1,1,1},
                         {1,1,1,1},{1,m,1,1},{1,1,1,1},{1,1,1,1},{n,m,oh,ow}};
    DML_BUFFER_TENSOR_DESC buffers[10] = {};
    DML_TENSOR_DESC tensors[10] = {};
    DML_BUFFER_BINDING views[10] = {};
    DML_BINDING_DESC bindings[10] = {};
    ID3D12Resource resource[10];
    uint8_t *data[10] = {};
    std::vector<uint8_t> fixture;
    if (sample) {
        fixture.resize(gpuva_sample::Storage);
        sample->init(fixture.data());
    }
    for (unsigned i = 0; i < 10; ++i) {
        const size_t offset = sample ? sample->offset(i) : PAGE_SIZE - 4;
        auto &b = buffers[i];
        b.DataType = i == 6 ? DML_TENSOR_DATA_TYPE_INT32 :
            (i == 1 || i == 4 || i == 7) ? DML_TENSOR_DATA_TYPE_FLOAT32 : DML_TENSOR_DATA_TYPE_UINT8;
        b.DimensionCount = 4;
        b.Sizes = sizes[i];
        unsigned bytes = b.DataType == DML_TENSOR_DATA_TYPE_UINT8 ? 1 : 4;
        for (auto value : sizes[i]) bytes *= value;
        b.TotalTensorSizeInBytes = (bytes + 3u) & ~3u;
        tensors[i] = {DML_TENSOR_TYPE_BUFFER, &buffers[i]};
        views[i] = {&resource[i], offset, b.TotalTensorSizeInBytes};
        bindings[i] = {DML_BINDING_TYPE_BUFFER, &views[i]};
        resource[i].data.resize(offset + b.TotalTensorSizeInBytes + 16, 0xdd);
        data[i] = resource[i].data.data() + offset;
        if (b.DataType == DML_TENSOR_DATA_TYPE_FLOAT32) {
            const float scale = i == 4 ? 0.5f : 1.f;
            std::memcpy(data[i], &scale, 4);
        }
    }
    *data[2] = 111;
    *data[5] = 128;
    *data[8] = 117;
    for (size_t i = 0; i < n*c*h*w; ++i)
        data[0][i] = uint8_t(105 + ((i * 31 + i / 13) % 13));
    for (size_t i = 0; i < m*depth*9; ++i) data[3][i] = uint8_t(126 + (i * 3 + i/4) % 5);
    for (unsigned i = 0; i < m; ++i) {
        const int32_t value = 2*int(i) - 7;
        std::memcpy(data[6]+4*i, &value, 4);
    }
    if (sample) {
        for (unsigned i = 0; i < 10; ++i)
            std::memcpy(data[i], fixture.data()+views[i].Offset, views[i].SizeInBytes);
        // Keep the initial output distinct from every valid class score.
        std::memset(data[9], 0xdd, views[9].SizeInBytes);
    }
    if (!bias) bindings[6] = {DML_BINDING_TYPE_NONE, nullptr};
    UINT unit[] = {1,1}, zero[] = {0,0};
    DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC conv = {
        &tensors[0], &tensors[1], &tensors[2], &tensors[3], &tensors[4], &tensors[5],
        bias ? &tensors[6] : nullptr, &tensors[7], &tensors[8], &tensors[9], 2, unit, unit, zero, zero, g};
    DML_OPERATOR_DESC desc = {DML_OPERATOR_QUANTIZED_LINEAR_CONVOLUTION, &conv};

    // Independent reference on full tensors, with no planner, byte pitches
    // or per-tile operations shared with the device implementation.
    std::vector<uint8_t> expected(n*m*oh*ow);
    for (unsigned b = 0; b < n; ++b) for (unsigned f = 0; f < m; ++f)
        for (unsigned y = 0; y < oh; ++y) for (unsigned x = 0; x < ow; ++x) {
            int32_t sum = 0;
            if (bias) std::memcpy(&sum, data[6] + 4*f, 4);
            for (unsigned z = 0; z < depth; ++z) for (unsigned k = 0; k < 9; ++k) {
                unsigned ch = (f/(m/g))*depth + z;
                unsigned xi = ((b*c + ch)*h + y + k/3)*w + x + k%3;
                sum += (data[0][xi] - *data[2]) * (data[3][(f*depth+z)*9+k] - *data[5]);
            }
            expected[((b*m + f)*oh + y)*ow + x] =
                uint8_t(std::clamp(int(std::nearbyint(double(sum)*(sample ? 1.0 : 0.5))) + *data[8], 0, 255));
        }
    if (sample) {
        for (unsigned i = 0; i < sample->outputs(); ++i) assert(expected[i] == sample->expected(i));
    }
    NPU_CONTEXT_OBJ mem;
    for (unsigned i : {0u,3u,6u,9u}) resource[i].address = mem.add(resource[i].data, i == 9);

    uint32_t seq = 0;
    assert(SunxiNpuRunDirectML(&simulated, &desc, 9, bindings, &bindings[9], &seq) == S_OK);
    assert(seq && !std::memcmp(expected.data(), data[9], expected.size()));
    assert(data[9][-1] == 0xdd && data[9][expected.size()] == 0xdd);

    ID3D12Device5 device;
    ID3D12GraphicsCommandList4 list;
    ID3D12MetaCommand *retained = nullptr;
    auto record = [&]() { return SunxiNpuRecordDirectML(&device, &list, &desc, 9, bindings, &bindings[9], &retained); };
    views[9].SizeInBytes--;
    assert(record() == E_INVALIDARG && !retained && !list.recorded);
    views[9].SizeInBytes++;
    const uint64_t old = resource[9].address;
    resource[9].address = resource[0].address + views[0].Offset - views[9].Offset;
    assert(record() == E_INVALIDARG && !retained && !list.recorded);
    resource[9].address = old;
    assert(record() == S_OK && retained == list.init && list.recorded == 1);
    const auto &create = retained->create;
    SUNXI_GPU_PLAN plan;
    assert(SunxiGpuPlan(&create, &plan) && plan.Bytes[3] == expected.size());
    SUNXI_NPU_CMD_PACKET first;
    assert(SunxiGpuPacket(&plan, &list.exec, 0, &first));
    assert(!SunxiGpuPacket(&plan, &list.exec, plan.Commands, &first));
    if (sample) assert(plan.Commands == (sample->images == 1 ? 1u : 48u));
    if (n == 1 && c == 3 && m == 1 && w == 8) assert(!first.Flags && plan.Commands == 1);

    SUNXI_NPU_ESCAPE_WIDE job = {};
    NPU_VA_OUTPUT dst = {};
    // Give the consumer invalid input and only populate it once the
    // producer runs. Readback must remain untouched until compute retires.
    const uint64_t upload = mem.add(resource[0].data, false) + views[0].Offset;
    const uint64_t readback = mem.add(std::vector<uint8_t>(resource[9].data.size(), 0xdd), true) +
                              views[9].Offset;
    for (unsigned i = 0; i < plan.Bytes[0]; ++i) {
        const uint64_t address = list.exec.Input + i;
        const auto page = (address - mem.Base) / PAGE_SIZE;
        mem.writable[page] = true;
        mem.pages[page][address % PAGE_SIZE] = 0xcc;
    }
    const auto initial = mem.pages;
    if (first.DimW - 2u > 4 || first.DimH > 3) {
        const size_t page = (first.OutputGpuVa - mem.Base) / PAGE_SIZE + 1;
        mem.writable[page] = false;
        assert(NpuPrepareVaJob(&mem, &first, &job, &dst) == STATUS_INVALID_PARAMETER);
        mem.writable[page] = true;
        assert(mem.pages == initial);
    }
    if (plan.Commands > 2) {
        unsigned seen = 0;
        auto stop = [&](const SUNXI_NPU_CMD_PACKET &) { return ++seen == 2 ? E_FAIL : S_OK; };
        assert(RunGpuConvolution(create, list.exec, stop) == E_FAIL && seen == 2);
    }

    unsigned done = 0;
    auto submit = [&](const SUNXI_NPU_CMD_PACKET &cmd) -> HRESULT {
        assert(NpuPrepareVaJob(&mem, &cmd, &job, &dst) == STATUS_SUCCESS);
        const unsigned bytes = Vip83OutputBytes(&job.Conv);
        for (unsigned pass = 0; pass < 2; ++pass) {
            auto length = Vip83PrepareCached(simulated.arena, &job.Conv, Event, pass ? 0x5a : 0xa5, &simulated.coeff);
            assert(length);
            Execute(simulated, job.Conv, 1, length);
            const auto *result = reinterpret_cast<uint8_t *>(simulated.arena) + VIP_OUT_OFFSET;
            if (pass) assert(!std::memcmp(job.Output, result, bytes));
            else std::memcpy(job.Output, result, bytes);
        }
        job.Sequence = ++done;
        job.BytesWritten = bytes - 1;
        if (done == 1) {
            assert(NpuPublishVaJob(&dst, &job) == STATUS_DEVICE_DATA_ERROR);
            assert(mem.at(list.exec.Output) == 0xdd);
        }
        job.BytesWritten = bytes;
        assert(NpuPublishVaJob(&dst, &job) == STATUS_SUCCESS);
        return S_OK;
    };
    QueueTest q;
    auto enqueue = [&](const SUNXI_NPU_CMD_PACKET &cmd) { return q.put(cmd); };
    assert(RunGpuConvolution(create, list.exec, enqueue) == S_OK);
    assert(RunGpuCopy(readback, list.exec.Output, plan.Bytes[3], enqueue) == S_OK);
    QueueTest producer;
    auto uploadPacket = [&](const SUNXI_NPU_CMD_PACKET &cmd) { return producer.put(cmd); };
    assert(RunGpuCopy(list.exec.Input, upload, plan.Bytes[0], uploadPacket) == S_OK);
    assert(mem.pages == initial && !done && !q.device.waits && !producer.device.waits);
    auto copyPacket = [&](const SUNXI_NPU_CMD_PACKET &cmd) {
        NPU_VA_COPY copy = {};
        assert(NpuCaptureVaCopy(&mem, &cmd, &copy) == STATUS_SUCCESS);
        NpuWriteSpan(&copy.Dest, copy.Data);
    };
    // The simulated OS releases the waiting consumer only once every
    // upload on the producer has completed. No runtime fence is emulated.
    while (!producer.device.pending.empty()) copyPacket(producer.device.take());
    assert(mem.at(readback) == 0xdd);
    while (!q.device.pending.empty()) {
        auto cmd = q.device.take();
        if (cmd.Op == SunxiNpuCmdCopyBuffer) {
            assert(done == plan.Commands);
            copyPacket(cmd);
        } else assert(submit(cmd) == S_OK);
    }
    assert(done == plan.Commands);
    for (size_t i = 0; i < expected.size(); ++i) assert(mem.at(readback+i) == expected[i]);
    assert(mem.at(readback-1) == 0xdd && mem.at(readback+expected.size()) == 0xdd);
    for (size_t i = 0; i < expected.size(); ++i) assert(mem.at(list.exec.Output + i) == expected[i]);
    assert(mem.at(list.exec.Output - 1) == 0xdd && mem.at(list.exec.Output + expected.size()) == 0xdd);
    for (size_t i = 0; i < mem.pages.size(); ++i) if (!mem.writable[i]) assert(mem.pages[i] == initial[i]);
    total += expected.size();
    submissions += done;
}

int main()
{
    CheckQueue();
    CheckCopies();
    CheckFills();
    ResetOfflineStats(2);
    simulated.Priv.Capabilities = SUNXI_NPU_CAP_TILE_BATCH | SUNXI_NPU_CAP_COMPACT_TILES | SUNXI_NPU_CAP_QCONV3;
    mapped::Test();
    Graph(1,3,8,8,1,1,true);
    Graph(2,6,35,65,4,2,true);
    Graph(3,5,36,39,10,5,false);
    Graph(2,17,15,30,3,1,true);
    Graph(1,160,9,10,2,1,true);
    Graph(1,1,4,4096,2,1,false);
    for (const auto &sample : {gpuva_sample::Rgb, gpuva_sample::Tiled})
        Graph(sample.images, 3*sample.groups, sample.h, sample.w, sample.filters, sample.groups, true, &sample);
    puts("PASS deferred producer upload and consumer convolution + readback in 8 graphs");
    std::printf("PASS DML mapped and GPUVA, 8 graphs, %zu packets, %zu values each path\n", submissions, total);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
// Linux host test only. Never include this in the WDK project. The plugin
// advertises a CPU device under its own name. Nothing here touches hardware.
#if defined(_WIN32) || !defined(VIP_OFFLINE_TEST) || defined(NDEBUG)
#error This file belongs exclusively to the offline CPU test
#endif
#include <atomic>
#include <cassert>
#include <mutex>
#include "../winml_ep/sunxi_npu_ep.h"
#undef SUNXI_NPU_EP_NAME
#define SUNXI_NPU_EP_NAME "SunxiVipOfflineTest"
#define CreateEpFactories ProductionFactory
#include "../winml_ep/ort_provider.cpp"
#ifdef SUNXI_NPU_CAP_NBG_REUSE
#include "../winml_ep/nbg_cache.h"
#endif
#undef CreateEpFactories
extern "C" {
#include "../vip_v83.h"
#include "decode_v83.h"
#ifdef SUNXI_NPU_CAP_COMPACT_TILES
#include "../sunxi_npu_compact.h"
#ifdef SUNXI_NPU_CAP_NBG_TENSORS
#include "nbg_fixture.h"
int MockEscape(SUNXI_NPU_ESCAPE_GRAPH *, uint32_t, uint64_t *);
void MockApprove(const uint8_t *, uint32_t);
void MockSecondary(const uint8_t *, uint32_t);
void MockPermit(unsigned, unsigned);
void MockResetGraph(void);
void MockFault(uint32_t);
#endif
#endif
}

static std::atomic<unsigned> liveHandles{0};
extern "C" unsigned OfflineHandleCount() { return liveHandles.load(); }

struct _SUNXI_NPU_EP_HANDLE {
    _SUNXI_NPU_EP_HANDLE() { ++liveHandles; }
    ~_SUNXI_NPU_EP_HANDLE() { --liveHandles; }
    std::mutex lock;
#ifdef SUNXI_NPU_CAP_NBG_REUSE
    NbgCache Graph;
    uint64_t grant = 0;
#endif
    alignas(4096) uint32_t arena[VIP_ARENA_BYTES / 4] = {};
    VIP_COEFF_CACHE coeff = {};
#ifdef SUNXI_NPU_CAP_COMPACT_TILES
    SUNXI_NPU_ESCAPE_BATCH staging = {};
    SUNXI_NPU_ADAPTER_PRIVATE_DATA Priv = {};
    std::atomic<uint64_t> requestId{0};
#endif
};

namespace {
std::atomic<uint64_t> calls, tiles, batches, passes, packets;
std::atomic<bool> enableBatch;
#ifdef SUNXI_NPU_CAP_COMPACT_TILES
std::atomic<bool> enableCompact;
// A one-shot fault on the next captured request, reserved for sequential tests.
enum Fault { None, Timeout, CorruptTail, StaleReply, ShortWrite, WrongEvent };
std::atomic<int> inject{None};
#endif
constexpr unsigned Event = 7;
constexpr char SimulatedKey[] = "sunxi.offline_token";

unsigned Record(unsigned n, unsigned bytes)
{
    tiles += n;
    batches += n > 1;
    packets += bytes;
    passes += 2;
    return static_cast<unsigned>(++calls);
}

// Decode the actual private coefficient page, descriptor pitches, scales
// and bias on every pass. The original request is an assertion oracle only.
void Execute(_SUNXI_NPU_EP_HANDLE &d, const SUNXI_QCONV_WIDE &op,
             unsigned count, unsigned commandBytes)
{
    const auto *cmd = d.arena + VIP_CMD_OFFSET / 4;
    const auto *desc = d.arena + VIP_DESC_OFFSET / 4;
    auto *base = reinterpret_cast<uint8_t *>(d.arena);
    const unsigned expected = 24 * count + 32 + (count > 1 ? 8 : 0);
    assert(commandBytes == expected);
    assert(cmd[commandBytes / 4 - 3] == (0x40 | Event));
    assert(cmd[commandBytes / 4 - 2] == VIP_FE_OP_END);
    V83_DECODED decoded;
    const unsigned channels = (desc[0] >> 6) & 16383;
    assert(desc[5] == VIP_VA(VIP_COEF_OFFSET) / 64);
    const unsigned coefficientOffset = desc[5]*64 - VIP_CMD_VA + VIP_CMD_OFFSET;
    assert(V83Decode(base+coefficientOffset, VIP_INPUT_OFFSET-VIP_COEF_OFFSET, channels, &decoded));
    assert(V83Matches(&decoded, &op));
    for (unsigned index = 0; index < count; ++index, desc += 48, cmd += 6) {
        const unsigned depth = (desc[0] >> 6) & 16383;
        const unsigned w = (desc[1] >> 6) & 8191;
        const unsigned h = desc[1] >> 19;
        const auto input = desc[6] - VIP_CMD_VA + VIP_CMD_OFFSET;
        const auto output = desc[7] - VIP_CMD_VA + VIP_CMD_OFFSET;
        assert(depth == channels && depth == SUNXI_QCONV_CHANNELS(&op) && w == op.Width);
        assert(h == (depth == 1 && op.Height <= 6 ? 8 : op.Height));
        assert(cmd[4] == VIP_FE_OP_LOAD_STATE(0x10a0, 1));
        assert((cmd[5] & ~1u) == VIP_VA(VIP_DESC_OFFSET) + index * 192);
        assert((cmd[5] & 1) == (count == 1 || index + 1 < count));
        assert(desc[5] == VIP_VA(VIP_COEF_OFFSET) / 64);
        assert(input >= VIP_INPUT_OFFSET && input + depth * w * h <= VIP_ARENA_BYTES);
        assert(output >= VIP_OUT_OFFSET && output + (w-2)*(h-2) <= VIP_OUT_OFFSET + 4096);
        assert(desc[16] == (w | ((w*h) << 16)));
        uint32_t reencoded = ((desc[2] >> 26) & 1) | (((desc[15] >> 22) & 63) << 1) |
            ((desc[17] >> 24) << 7) | (((desc[22] >> 18) & 255) << 15) |
            ((desc[2] >> 27) << 23) | (((desc[15] >> 28) & 7) << 28);
        assert(reencoded == op.ScaleBits);
        float scale;
        std::memcpy(&scale, &reencoded, 4);
        const unsigned outputZero = (desc[22] >> 8) & 255u;
        assert(outputZero == op.OutputZero && (desc[22] & 255u) == 128u);
        assert(((desc[15] >> 2) & 255u) == op.InputZero);
        const unsigned cols = (desc[3] >> 6) & 8191u, rows = desc[3] >> 19;
        const unsigned pitch = desc[16] & 65535, slice = desc[16] >> 16;
        const unsigned outPitch = desc[17] & 65535;
        assert(rows == h-2 && cols == w-2 && outPitch == cols);
        assert((desc[8] >> 16) == cols*rows);
        const uint8_t *x = base + input;
        uint8_t *dst = base + output;
        for (unsigned r = 0; r < rows; ++r) {
            for (unsigned c = 0; c < cols; ++c) {
                int64_t sum = decoded.CenteredBias;
                for (unsigned z = 0; z < depth; ++z) {
                    const auto *patch = x + z*slice + r*pitch + c;
                    const auto *filter = decoded.Weight + z*9;
                    for (unsigned i = 0; i < 3; ++i) {
                        for (unsigned j = 0; j < 3; ++j)
                            sum += (int(patch[pitch*i+j]) - 128) * filter[3*i+j];
                    }
                }
                assert(sum >= INT32_MIN && sum <= INT32_MAX);
                const double y = std::nearbyint(double(sum) * scale) + outputZero;
                dst[r*outPitch+c] = uint8_t(y < 0 ? 0 : y > 255 ? 255 : y);
            }
        }
    }
}
} // namespace

extern "C" void ResetOfflineStats(int batch)
{
    enableBatch = batch != 0;
#ifdef SUNXI_NPU_CAP_COMPACT_TILES
    enableCompact = batch == 2;
    inject = None;
#else
    assert(batch != 2);
#endif
    calls = tiles = batches = passes = packets = 0;
}
extern "C" void GetOfflineStats(uint64_t *fields)
{
    fields[0] = calls;
    fields[1] = tiles;
    fields[2] = batches;
    fields[3] = passes;
    fields[4] = packets;
}

// Real-device discovery deliberately cannot succeed in this test binary.
extern "C" int SunxiNpuEpOpenByLuid(uint64_t, SUNXI_NPU_EP_HANDLE *) { return -1; }
extern "C" int SunxiNpuEpOpen(SUNXI_NPU_EP_HANDLE *) { return -1; }
extern "C" int SunxiNpuEpQueryDeviceInfo(SUNXI_NPU_EP_HANDLE, SUNXI_NPU_EP_DEVICE_INFO *) { return -1; }
extern "C" void SunxiNpuEpClose(SUNXI_NPU_EP_HANDLE h) { delete h; }

#ifdef SUNXI_NPU_CAP_COMPACT_TILES
extern "C" void InjectOfflineFault(int kind)
{
    assert(kind >= Timeout && kind <= WrongEvent);
    inject = kind;
}

static uint64_t NextTileRequestId(SUNXI_NPU_EP_HANDLE h)
{
    return ++h->requestId;
}

#ifdef SUNXI_NPU_CAP_NBG_TENSORS
// The global simulated adapter accepts only the synthetic graphs built
// here. Never mark a real user-provided NBG as executable in a host test.
static std::mutex graphLock;
extern "C" uint32_t OfflineNbgFixture(uint8_t *output, size_t capacity, uint32_t version,
                                       uint32_t inputs, uint32_t outputs)
{
    if (!output || capacity < TEST_NBG_BYTES || (version != 0x1001e && version != 0x10020) ||
        !inputs || inputs > outputs || outputs > VIP_NBG_MAX_PORTS) return 0;
    std::lock_guard<std::mutex> lock(graphLock);
    const uint32_t bytes = MakeFixture(output,version,inputs,outputs);
    MockApprove(output,bytes);
    return bytes;
}

extern "C" uint32_t OfflineSecondFixture(uint8_t *output, size_t capacity)
{
    if (!output || capacity < TEST_NBG_BYTES) return 0;
    std::lock_guard<std::mutex> lock(graphLock);
    const uint32_t bytes = MakeFixture(output,0x10020,2,3);
    for (unsigned i = 0; i < 3; ++i)
        Table(output,6)[192*i+188] = 0x65;
    MockSecondary(output,bytes);
    return bytes;
}

extern "C" void OfflinePermit(unsigned index, unsigned allow)
{
    std::lock_guard<std::mutex> lock(graphLock);
    MockPermit(index,allow);
}

extern "C" void OfflineInvalidateGraph()
{
    std::lock_guard<std::mutex> lock(graphLock);
    MockResetGraph();
}
#endif

// Simulate only the system and device side. The EP chooses the opcode,
// constructs the packet and handles failures via its production functions.
static int InvokeEscape(SUNXI_NPU_EP_HANDLE d, void *data, uint32_t length)
{
    std::lock_guard<std::mutex> lock(d->lock);
    auto *hdr = static_cast<SUNXI_NPU_ESCAPE_HEADER *>(data);
#ifdef SUNXI_NPU_CAP_NBG_TENSORS
    if (hdr->Op == SunxiNpuEscRunNbg || hdr->Op == SunxiNpuEscNbgTensors || hdr->Op == SunxiNpuEscNbgReuse) {
        std::lock_guard<std::mutex> guard(graphLock);
        int rc = MockEscape(static_cast<SUNXI_NPU_ESCAPE_GRAPH *>(data), length, &d->grant);
        return rc == -24 ? int(0xc0000022u) : rc;
    }
#endif
    auto *wire = static_cast<SUNXI_NPU_COMPACT *>(data);
    auto &job = d->staging;
    const bool compact = hdr->Op == SunxiNpuEscCompactTiles;
    assert(compact == enableCompact);
    hdr->Status = 0xc0000001u;
    if (compact ? !SunxiCompactDecode(wire, length, &job) :
                  !SunxiFixedCapture(hdr, length, &job)) return -1;
    const auto &conv = job.First.Conv;
    const unsigned values = Vip83OutputBytes(&conv);
    if (!values) return -1;
    const unsigned seq = Record(job.Count, length);
    const int fault = inject.exchange(None);
    const auto bytes = SunxiBatchPacketBytes(job.Count);
    auto *out = reinterpret_cast<uint8_t *>(d->arena) + VIP_OUT_OFFSET;
    for (unsigned pass = 0; pass < 2; ++pass) {
        const uint8_t poison = pass ? 0x5a : 0xa5;
        const auto n = job.Count == 1 ?
            Vip83PrepareCached(d->arena, &conv, Event, poison, &d->coeff) :
            Vip83PrepareBatch(d->arena, &job, bytes, Event, poison, &d->coeff);
        if (!n) return -2;
        if (pass && fault == Timeout) {
            d->coeff.Count = 0;
            return -2;
        }
        Execute(*d, conv, job.Count, n);
        if (pass && fault == CorruptTail) {
            const unsigned stride = job.Count <= 4 ? 1024u : 512u;
            out[(job.Count - 1) * stride + values - 1] ^= 1;
        }
        if (job.Count == 1) {
            if (!pass) std::memcpy(job.First.Output, out, values);
            else if (std::memcmp(job.First.Output, out, values)) {
                d->coeff.Count = 0;
                return -3;
            }
        } else if (!Vip83ReadBatch(d->arena, &job, bytes, pass != 0)) {
            d->coeff.Count = 0;
            return -3;
        }
    }
    job.First.EventId = Event;
    job.First.IrqStatus = 1u << Event;
    job.First.Sequence = seq;
    job.First.BytesWritten = values * job.Count;
    if (compact) {
        if (!SunxiCompactComplete(wire, length, &job)) return -3;
        if (fault == StaleReply) --wire->RequestId;
        if (fault == ShortWrite) --wire->BytesWritten;
        if (fault == WrongEvent) ++wire->EventId;
    } else {
        if (!SunxiFixedPublish(hdr, length, &job)) return -3;
        auto &first = *static_cast<SUNXI_NPU_ESCAPE_WIDE *>(data);
        if (fault == StaleReply) first.Sequence = 0;
        if (fault == ShortWrite) --first.BytesWritten;
        if (fault == WrongEvent) ++first.EventId;
    }
    hdr->Status = 0;
    return 0;
}

#include "../winml_ep/tile_transport.inl"
#ifdef SUNXI_NPU_CAP_NBG_TENSORS
extern "C" {
#include "../winml_ep/nbg_transport.inl"
}
#endif
#else
// The unmodified r7s reference predates batch and compact transfers.
extern "C" int SunxiNpuEpRunWide(SUNXI_NPU_EP_HANDLE d, const SUNXI_QCONV_WIDE *op,
                                  uint8_t *dst, size_t capacity, uint32_t *seq)
{
    const unsigned bytes = Vip83OutputBytes(op);
    if (!d || !bytes || !dst || bytes > capacity) return -1;
    std::lock_guard<std::mutex> lock(d->lock);
    for (unsigned pass = 0; pass < 2; ++pass) {
        auto n = Vip83PrepareCached(d->arena, op, Event, pass ? 0x5a : 0xa5, &d->coeff);
        if (!n) return -2;
        Execute(*d, *op, 1, n);
        auto *result = reinterpret_cast<uint8_t *>(d->arena) + VIP_OUT_OFFSET;
        if (!pass) std::memcpy(dst, result, bytes);
        else if (std::memcmp(dst, result, bytes)) return -3;
    }
    const auto id = Record(1, sizeof(SUNXI_NPU_ESCAPE_WIDE));
    if (seq) *seq = id;
    return 0;
}
#endif

extern "C" OrtStatus *CreateEpFactories(const char *name, const OrtApiBase *base,
    const OrtLogger *log, OrtEpFactory **factories, size_t capacity, size_t *count)
{
    if (auto *s = ProductionFactory(name, base, log, factories, capacity, count)) return s;
    if (!*count) return nullptr;
    auto *f = factories[0];
    f->GetSupportedDevices = [](OrtEpFactory *factory, const OrtHardwareDevice *const *devices,
            size_t num, OrtEpDevice **out, size_t maxDevices, size_t *used) noexcept -> OrtStatus * {
        const auto *api = static_cast<Factory *>(factory)->api;
        *used = 0;
        for (size_t i = 0; maxDevices && i < num; ++i) {
            if (api->HardwareDevice_Type(devices[i]) != OrtHardwareDeviceType_CPU) continue;
            OrtKeyValuePairs *meta = nullptr;
            api->CreateKeyValuePairs(&meta);
            if (!meta) return api->CreateStatus(ORT_FAIL, "Offline metadata allocation failed");
            api->AddKeyValuePair(meta, SimulatedKey, "simulation");
            auto *status = api->GetEpApi()->CreateEpDevice(factory, devices[i], meta, nullptr, out);
            api->ReleaseKeyValuePairs(meta);
            if (status) return status;
            *used = 1;
            break;
        }
        return nullptr;
    };
    f->CreateEp = [](OrtEpFactory *factory, const OrtHardwareDevice *const *, const OrtKeyValuePairs *const *metadata,
            size_t count, const OrtSessionOptions *, const OrtLogger *, OrtEp **out) noexcept -> OrtStatus * {
        const auto *api = static_cast<Factory *>(factory)->api;
        const auto *token = count == 1 && metadata && metadata[0] ?
                            api->GetKeyValue(metadata[0], SimulatedKey) : nullptr;
        if (!token || std::strcmp(token, "simulation"))
            return api->CreateStatus(ORT_FAIL, "Offline provider lost its device metadata");
        std::unique_ptr<Provider> p(new (std::nothrow) Provider{});
        if (!p || !(p->device = new (std::nothrow) _SUNXI_NPU_EP_HANDLE{}))
            return api->CreateStatus(ORT_FAIL, "Offline test allocation failed");
#ifdef SUNXI_NPU_CAP_COMPACT_TILES
        p->device->Priv.Capabilities = SUNXI_NPU_CAP_QCONV3 | SUNXI_NPU_CAP_WIDE |
            (enableBatch ? SUNXI_NPU_CAP_TILE_BATCH : 0u) |
            (enableCompact ? SUNXI_NPU_CAP_COMPACT_TILES : 0u);
#endif
#ifdef SUNXI_NPU_CAP_NBG_TENSORS
        p->device->Priv.CustomerId = 0x1000003b;
        p->device->Priv.Capabilities |= SUNXI_NPU_CAP_NBG_GRAPH | SUNXI_NPU_CAP_NBG_TENSORS |
                                        SUNXI_NPU_CAP_NBG_REUSE;
        p->capabilities = p->device->Priv.Capabilities;
#endif
        p->api = api;
        p->ort_version_supported = ORT_API_VERSION;
        p->GetName = [](const OrtEp *) noexcept { return SUNXI_NPU_EP_NAME; };
        p->GetCapability = Capability;
        p->Compile = CompileNodes;
        p->ReleaseNodeComputeInfos = ReleaseKernels;
        *out = p.release();
        return nullptr;
    };
    return nullptr;
}

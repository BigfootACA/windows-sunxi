/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <memory>
#include <new>
#include <vector>
#include "../winml_ep/sunxi_npu_ep.h"
#include "../winml_ep/nbg_cache.h"
extern "C" {
#include "nbg_fixture.h"
void MockApprove(const uint8_t *, uint32_t);
void MockFault(uint32_t);
unsigned MockChecks(void);
unsigned MockPrepares(void);
unsigned MockPasses(void);
int MockEscape(SUNXI_NPU_ESCAPE_GRAPH *, uint32_t, uint64_t *);
void MockResetGraph(void);
void MockFreeImages(void);
unsigned MockImages(void);
void MockSetGeneration(uint64_t);
unsigned MockUploads(void);
unsigned MockReferences(void);
unsigned MockMisses(void);
uint64_t MockBytes(void);
}
struct _SUNXI_NPU_EP_HANDLE {
    SUNXI_NPU_ADAPTER_PRIVATE_DATA Priv;
    NbgCache Graph;
    uint64_t grant;
};
static unsigned calls;
static int InvokeEscape(SUNXI_NPU_EP_HANDLE h, void *data, uint32_t bytes)
{
    ++calls;
    auto *p = static_cast<SUNXI_NPU_ESCAPE_GRAPH *>(data);
    assert(p->Header.Magic == SUNXI_NPU_ESCAPE_MAGIC && p->Header.Version == SUNXI_NPU_UAPI_VERSION);
    assert(bytes == p->Header.PayloadBytes + sizeof(p->Header));
    return MockEscape(p, bytes, &h->grant);
}
extern "C" {
#include "../winml_ep/nbg_transport.inl"
}
static uint8_t model[TEST_NBG_BYTES];
static size_t checked, graphs;
static void Case(uint32_t version, unsigned n, unsigned m)
{
    const uint32_t bytes = MakeFixture(model, version, n, m);
    MockApprove(model,bytes);
    _SUNXI_NPU_EP_HANDLE d = {};
    d.Priv.CustomerId = 0x1000003b;
    d.Priv.Capabilities = SUNXI_NPU_CAP_NBG_GRAPH;
    SUNXI_NBG_INFO summary = {};
    assert(SunxiEpParseNbgHeader(model, bytes, &summary));
    assert(summary.InputCount == n && summary.OutputCount == m);
    using Vector = std::vector<uint8_t>;
    Vector input[16], output[16];
    SUNXI_NBG_INPUT src[16];
    SUNXI_NBG_OUTPUT dst[16];
    SUNXI_NBG_TENSOR_INFO t;
    assert(!SunxiEpGetNbgTensorInfo(model, bytes, 0, n, &t));
    assert(!SunxiEpGetNbgTensorInfo(model, bytes, 1, m, &t));
    assert(!SunxiEpGetNbgTensorInfo(model, bytes, 2, 0, &t));
    const unsigned sizes[] = {1,2,1,2,2,2,4,4,8,8,8,1,4};
    for (unsigned i = 0; i < m; ++i) {
        assert(SunxiEpGetNbgTensorInfo(model, bytes, 1, i, &t));
        assert(t.Rank == 2 && t.Dimensions[0] == 6+121*i && t.Dimensions[1] == 1);
        assert(t.Bytes == (6+121*i)*sizes[i%13] && !t.Name[64] && t.Name[0] == 'A'+int(i));
        assert(t.Scale == 0.25f && t.ZeroPoint == 127);
        output[i].assign(t.Bytes, 0xd1);
        dst[i] = {output[i].data(),output[i].size()};
        if (i < n) {
            assert(SunxiEpGetNbgTensorInfo(model, bytes, 0, i, &t));
            assert(t.Bytes == (5+121*i)*sizes[i%13]);
            input[i].resize(t.Bytes);
            for (size_t j = 0; j < t.Bytes; ++j) input[i][j] = uint8_t(i*37 + j);
            src[i] = {input[i].data(),input[i].size()};
        }
    }
    uint32_t seq = 0;
    auto run = [&]() { return SunxiNpuEpRunNbgTensors(&d,model,bytes,src,n,dst,m,&seq); };
    auto valid = [&]() {
        const uint32_t last = seq;
        const unsigned count = MockChecks();
        assert(run() == 0 && seq && seq != last && MockChecks() == count + 1);
        for (unsigned i = 0; i < m; ++i) {
            const auto &y = output[m-1-i], &x = input[(i+1)%n];
            for (size_t j = 0; j < y.size(); ++j) assert(y[j] == uint8_t(x[j%x.size()] ^ (i+19u)));
            checked += y.size();
        }
    };
    const unsigned start = calls;
    if (m > 1) {
        assert(run() == SUNXI_EP_UNSUPPORTED && !seq && calls == start);
        d.Priv.Capabilities |= SUNXI_NPU_CAP_NBG_TENSORS;
        assert(SunxiNpuEpRunNbg(&d, model,bytes,src[0].Data,src[0].Bytes,dst[0].Data,dst[0].Bytes,&seq) == -1);
        auto original = dst[1];
        dst[1].Data = output[0].data()+1;
        assert(run() == -1);
        dst[1] = original;
        --dst[0].Bytes;
        ++dst[1].Bytes;
        assert(run() == -1);
        ++dst[0].Bytes;
        --dst[1].Bytes;
        assert(!seq && calls == start);
    } else {
        assert(SunxiNpuEpRunNbg(&d, model,bytes,src[0].Data,src[0].Bytes,dst[0].Data,dst[0].Bytes,&seq) == 0);
    }
    valid();
    const unsigned preparations = MockPrepares();
    input[0][0] ^= 0x55;
    valid();
    assert(preparations == MockPrepares());
    for (unsigned fault : {1u,2u,3u,4u,5u,6u}) {
        if (fault == 5 && m == 1) continue;
        for (unsigned k = 0; k < m; ++k) std::fill(output[k].begin(), output[k].end(), 0xd1);
        MockFault(fault);
        const int expected[] = {0,-24,-25,-22,-22,-21,-3};
        const unsigned before = MockPasses(), attempts = calls;
        assert(run() == expected[fault] && !seq && calls == attempts+1);
        if (fault == 1 || fault == 5) assert(before == MockPasses());
        for (unsigned k = 0; k < m; ++k) for (uint8_t y : output[k]) assert(y == 0xd1);
        MockFault(0);
        valid();
    }
    ++graphs;
}

static void EquivalentTraffic(uint32_t bytes, uint32_t inputSize, uint32_t outputSize)
{
    // Preserve the packet sizes of the two known models. Pad only the host
    // fixture, with neither a vendor executable nor real weights in this test.
    std::vector<uint8_t> data(bytes);
    assert(MakeFixture(data.data(),0x10020,1,1) < bytes);
    Put32(Table(data.data(),0)+4,inputSize);
    Put32(Table(data.data(),1)+4,outputSize);
    auto *first = Table(data.data(),9)+40;
    Put32(first+120+16,VipNbgSlotBytes(inputSize));
    Put32(first+160+16,VipNbgSlotBytes(outputSize));
    MockApprove(data.data(),bytes);
    _SUNXI_NPU_EP_HANDLE d = {};
    d.Priv.CustomerId = 0x1000003b;
    d.Priv.Capabilities = SUNXI_NPU_CAP_NBG_GRAPH;
    std::vector<uint8_t> src(inputSize,31), dst(outputSize,0xd1);
    uint32_t sequence = 0;
    uint64_t previous = 0;
    for (unsigned mode = 0; mode < 2; ++mode) {
        if (mode) d.Priv.Capabilities |= SUNXI_NPU_CAP_NBG_REUSE;
        const auto before = MockBytes();
        const auto checks = MockChecks(), passes = MockPasses();
        for (unsigned i = 0; i < 100; ++i) {
            src[i%inputSize] ^= 51;
            const auto next = sequence;
            assert(!SunxiNpuEpRunNbg(&d,data.data(),bytes,src.data(),src.size(),dst.data(),dst.size(),&sequence));
            assert(sequence && next != sequence);
            for (size_t j = 0; j < dst.size(); ++j) assert(dst[j] == (src[j % inputSize] ^ 19));
        }
        assert(MockChecks() == checks+100 && MockPasses() == passes+200);
        const auto volume = MockBytes()-before;
        if (!mode) {
            previous = volume;
            assert(volume == 100u*(56u+inputSize+outputSize+bytes));
        } else {
            assert(volume == bytes+100u*(80u+inputSize+outputSize));
            assert(volume < previous);
            std::printf("PASS NBG wire size model=%u input=%u output=%u calls=100 full=%llu reused=%llu\n",
                bytes,inputSize,outputSize,(unsigned long long)previous,(unsigned long long)volume);
        }
    }
}

static void Reused()
{
    static_assert(sizeof(SUNXI_NPU_ESCAPE_GRAPH) == 56 && sizeof(SUNXI_NPU_ESCAPE_REUSE) == 80);
    const uint32_t bytes = MakeFixture(model, 0x10020, 1, 1);
    MockApprove(model,bytes);
    _SUNXI_NPU_EP_HANDLE first = {}, second = {};
    first.Priv.CustomerId = 0x1000003b;
    first.Priv.Capabilities = SUNXI_NPU_CAP_NBG_GRAPH | SUNXI_NPU_CAP_NBG_TENSORS |
                              SUNXI_NPU_CAP_NBG_REUSE;
    second.Priv = first.Priv;
    uint8_t x[5] = {1,2,3,4,5}, y[6];
    uint32_t seq = 88;
    auto run = [&](_SUNXI_NPU_EP_HANDLE &device, int rc) {
        std::memset(y,0xd1,sizeof(y));
        ++x[1];
        const auto old = calls;
        assert(SunxiNpuEpRunNbg(&device,model,bytes,x,sizeof(x),y,sizeof(y),&seq) == rc);
        assert(!rc == !!seq);
        for (size_t i = 0; i < sizeof(y); ++i)
            assert(y[i] == (rc ? 0xd1 : (x[i%5] ^ 19)));
        if (rc) assert(calls == old + 1);
    };
    const auto oldUploads = MockUploads(), oldRefs = MockReferences(), oldChecks = MockChecks();
    const auto oldBytes = MockBytes();
    for (unsigned n = 0; n < 100; ++n) run(first,0);
    assert(first.grant && first.grant == first.Graph.generation);
    assert(MockUploads() == oldUploads+1 && MockReferences() == oldRefs+99);
    assert(MockChecks() == oldChecks+100 && MockBytes() == oldBytes + bytes + 100*(80+5+6));

    SUNXI_NPU_NBG_STATS stats = {};
    assert(!SunxiNpuEpQueryGraphStats(&first,&stats));
    assert(stats.Uploads == 1 && stats.References == 99 && stats.Hits == 99 && !stats.Misses);
    assert(stats.PacketBytes == MockBytes()-oldBytes);

    // A complete, valid reference on another device must not grant use.
    alignas(8) uint8_t data[sizeof(SUNXI_NPU_ESCAPE_REUSE)+11] = {};
    auto *wire = reinterpret_cast<SUNXI_NPU_ESCAPE_REUSE *>(data);
    wire->Graph.Header.Op = SunxiNpuEscNbgReuse;
    wire->RequestId = 1;
    wire->Generation = first.grant;
    wire->Graph.InputBytes = 5;
    wire->Graph.OutputBytes = 6;
    unsigned before = MockPasses();
    assert(MockEscape(&wire->Graph,sizeof(data),&second.grant) == -24);
    assert(MockEscape(&wire->Graph,sizeof(data),nullptr) == -21);
    assert(MockEscape(&wire->Graph,sizeof(data)-1,&first.grant) == -21);
    wire->RequestId = 0;
    assert(MockEscape(&wire->Graph,sizeof(data),&first.grant) == -21);
    wire->RequestId = 1;
    wire->Reserved = 1;
    assert(MockEscape(&wire->Graph,sizeof(data),&first.grant) == -21);
    wire->Reserved = 0;
    wire->Reply = SUNXI_NBG_REUSE_DONE;
    assert(MockEscape(&wire->Graph,sizeof(data),&first.grant) == -21);
    wire->Reply = 0;
    wire->Graph.InputBytes = 4;
    wire->Graph.OutputBytes = 7;
    alignas(8) uint8_t larger[sizeof(data)+1] = {};
    std::memcpy(larger,data,sizeof(data));
    assert(MockEscape(reinterpret_cast<SUNXI_NPU_ESCAPE_GRAPH *>(larger),sizeof(larger),&first.grant) == -21);
    assert(MockPasses() == before);
    run(second,0);
    assert(second.grant == first.grant);

    // Same address and length, different model. No pointer-only cache.
    model[12] ^= 1;
    before = MockPasses();
    const auto uploads = MockUploads();
    run(first,-24);
    assert(MockPasses() == before && MockUploads() == uploads+1 && !first.Graph.generation);
    model[12] ^= 1;
    run(first,0);
    MockFault(1);
    before = MockPasses();
    run(first,-24);
    assert(!first.grant && !first.Graph.generation && MockPasses() == before);
    MockFault(0);
    run(first,0);

    // Cached state lost on reset. Only the explicit miss sends a second
    // packet. Exactly one graph, two writebacks and one authorization.
    const auto prior = calls, checks = MockChecks(), misses = MockMisses();
    const uint64_t oldGeneration = first.grant;
    before = MockPasses();
    MockResetGraph();
    run(first,0);
    assert(calls == prior+2 && MockChecks() == checks+1 && MockPasses() == before+2);
    assert(first.grant != oldGeneration && MockMisses() == misses+1);
    assert(!SunxiNpuEpQueryGraphStats(&first,&stats) && stats.Misses == 1);
    run(second,0);
    assert(MockMisses() == misses+2 && second.grant == first.grant);
    for (unsigned fault : {2u,3u,4u,6u,7u,8u,9u,10u}) {
        MockFault(fault);
        before = MockPasses();
        run(first,fault==2 ? -25 : fault==3 || fault==4 ? -22 : -3);
        assert(MockPasses() == before+2 && !first.Graph.generation);
        MockFault(0);
        run(first,0);
    }

    // A changed generation must not substitute another approved graph.
    model[12] ^= 1;
    MockApprove(model,bytes);
    run(second,0);
    model[12] ^= 1;
    before = MockPasses();
    const auto swaps = MockMisses();
    const auto packets = calls;
    assert(SunxiNpuEpRunNbg(&first,model,bytes,x,sizeof(x),y,sizeof(y),&seq) == -24);
    // The now-revoked first graph is still in standby. The kernel must
    // reject it before swapping the approved active image out.
    assert(!seq && calls == packets+1 && MockMisses()==swaps && MockPasses()==before);
    assert(MockImages() == 2);
    // A third program evicts the oldest grant. Try an evicted program
    // from a device that did not already observe the denial.
    _SUNXI_NPU_EP_HANDLE third = {};
    third.Priv = first.Priv;
    model[12] = 2;
    MockApprove(model,bytes);
    run(third,0);
    assert(MockImages() == 2);
    model[12] = 3;
    MockApprove(model,bytes);
    run(first,0);
    assert(MockImages() == 2);
    model[12] = 1;
    before = MockPasses();
    const auto evictions = MockMisses();
    assert(SunxiNpuEpRunNbg(&second,model,bytes,x,sizeof(x),y,sizeof(y),&seq) == -24);
    assert(!seq && MockMisses() == evictions+1 && MockPasses() == before);
    // Failure to allocate optional pageable storage must not stop the
    // existing direct-to-arena path or lose its single active grant.
    model[12] = 0;
    MockApprove(model,bytes);
    MockResetGraph();
    MockFault(11);
    run(first,0);
    run(first,0);
    assert(!MockImages() && first.grant);
    MockFault(0);
    MockResetGraph();
    MockSetGeneration(UINT64_MAX-1u);
    run(first,0);
    assert(!first.grant && !first.Graph.generation);
    run(first,0);
    assert(!first.grant);
    MockFreeImages();
    assert(MockImages() == 0);
    puts("PASS two NBG images, standby denial, eviction, allocation fallback and cleanup");
    puts("PASS NBG reuse, 100 calls, 1 upload, 99 references, 100 checks, foreign device, revoke, replacement and no replay");
}

static void Rejections()
{
    VIP_NBG_INFO info;
    const uint32_t bytes = MakeFixture(model,0x10020,2,2);
    assert(VipNbgPrepare(model,bytes,0x1000003b,nullptr,&info));
    auto reject = [&](uint8_t *ptr, uint32_t value) {
        const auto saved = VipNbgU32(ptr);
        Put32(ptr,value);
        assert(!VipNbgPrepare(model,bytes,0x1000003b,nullptr,&info));
        Put32(ptr,saved);
    };
    reject(model+84,17);
    reject(model+88,0);
    reject(model+380,116);
    reject(Table(model,0)+116,7);
    reject(Table(model,1)+116+28,14);
    // The second input is 252 bytes, so it occupies the final 256-byte
    // slot. One more byte in the first input spills after alignment.
    auto *extent = Table(model,0)+4;
    const uint32_t original = VipNbgU32(extent);
    Put32(extent,VIP_NBG_IO_MAX-256u);
    assert(VipNbgReadInfo(model,bytes,&info) && info.In[1].Offset == VIP_NBG_IO_MAX-256u);
    Put32(extent,original);
    reject(extent,VIP_NBG_IO_MAX-255u);
    reject(Table(model,1)+116+4,UINT32_MAX);
    auto *patch = Table(model,9)+40;
    reject(patch+40+12,2);
    reject(patch+80+16,254);
    reject(patch+120+12,0);
    reject(patch+160+16,1024);
    reject(patch+160+16,0);
    // Remove one required input by pointing both descriptors at input 0.
    Put32(patch+40+12,0);
    Put32(patch+120+12,0);
    assert(!VipNbgPrepare(model,bytes,0x1000003b,nullptr,&info));
    puts("PASS NBG denied missing ports, bad dimensions, slot overflow, mismatched limits and packed data");
}
int main()
{
    for (unsigned version : {0x1001eu,0x10020u}) {
        Case(version,1,1);
        Case(version,1,3);
        Case(version,2,3);
        Case(version,16,16);
    }
    Rejections();
    std::printf("PASS NBG %zu synthetic graphs, %zu verified bytes, %u authorizations, %u passes\n",
                graphs, checked, MockChecks(), MockPasses());
    EquivalentTraffic(444152,784,20);
    EquivalentTraffic(964224,150528,2);
    Reused();
}

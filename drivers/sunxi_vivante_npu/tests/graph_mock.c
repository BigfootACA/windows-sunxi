/* SPDX-License-Identifier: GPL-2.0-or-later */
// Driver graph path with in-memory authorization and simulated NN output.
// No hardware library, register I/O, or Windows registry access.
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../vip_nbg.h"
#include "../sunxi_npu_mcdm_uapi.h"

typedef int NTSTATUS;
typedef uint32_t UINT, ULONG;
typedef uint8_t UCHAR, *PUCHAR;
typedef bool BOOLEAN;
#define FALSE false
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bbu)
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY (-20)
#define STATUS_INVALID_PARAMETER (-21)
#define STATUS_DEVICE_DATA_ERROR (-22)
#define STATUS_INSUFFICIENT_RESOURCES (-23)
#define STATUS_ACCESS_DENIED (-24)
#define STATUS_IO_TIMEOUT (-25)
#define TRUE true
#define PASSIVE_LEVEL 0
#define KeGetCurrentIrql() 0
#define NT_SUCCESS(s) ((s) >= 0)
#define RtlCopyMemory memcpy
#define RtlCompareMemory(a,b,n) (memcmp((a),(b),(n)) ? 0u : (n))
#define RtlZeroMemory(p,n) memset((p),0,(n))
#define RtlFillMemory(p,n,v) memset((p),(v),(n))
#define ExAllocatePool2(flags,n,tag) ((fault == 11 && (n) >= VIP_NBG_COEFF) ? NULL : malloc(n))
#define ExFreePoolWithTag(p,tag) free(p)
#define KeMemoryBarrier() ((void)0)
#define InterlockedIncrement64(p) (++*(p))
typedef struct NPU_ADAPTER {
    VIP_NBG_INFO GraphInfo;
    bool GraphResume;
    SUNXI_NPU_CHIP_INFO ChipInfo;
    bool V83, DmaOutstanding, NnInitialized;
    uint32_t Sequence;
    uint64_t FaultCount, GraphGeneration, GraphActive;
    VIP_NBG_IMAGE *GraphImage, *GraphStandby;
    uint8_t GraphDigest[32], *Graph;
} NPU_ADAPTER;

static NPU_ADAPTER device;
static uint8_t arena[VIP_NBG_GRAPH_BYTES], approved[VIP_NBG_MAX_BLOB];
static uint32_t approvedBytes, generation, fault, checks, preparations, passes;
static uint8_t secondary[16384];
static uint32_t nextId, secondId, secondBytes;
static bool permitted[2];
static uint32_t uploads, references, misses;
static uint64_t wireBytes;

unsigned MockUploads(void) { return uploads; }
unsigned MockReferences(void) { return references; }
unsigned MockMisses(void) { return misses; }
uint64_t MockBytes(void) { return wireBytes; }
void MockResetGraph(void) { device.GraphInfo.CommandBytes = 0; }
void MockSetGeneration(uint64_t value) { device.GraphGeneration = value; }

void MockApprove(const uint8_t *model, uint32_t length)
{
    assert(model && length && length <= sizeof(approved));
    memcpy(approved, model, length);
    approvedBytes = length;
    generation = ++nextId;
    secondId = secondBytes = 0;
    permitted[0] = true;
    permitted[1] = false;
    device.V83 = true;
    device.ChipInfo.CustomerId = 0x1000003b;
    fault = 0;
}
void MockSecondary(const uint8_t *model, uint32_t length)
{
    assert(model && length && length <= sizeof(secondary));
    memcpy(secondary,model,length);
    secondBytes = length;
    secondId = ++nextId;
    permitted[1] = true;
}
void MockPermit(unsigned index, unsigned allow)
{
    assert(index <= 1);
    permitted[index] = allow != 0;
}
void MockFault(uint32_t kind) { fault = kind; }
unsigned MockChecks(void) { return checks; }
unsigned MockPrepares(void) { return preparations; }
unsigned MockPasses(void) { return passes; }

static bool NpuReady(NPU_ADAPTER *a) { return a == &device; }
static NTSTATUS NpuAuthorizedDigest(NPU_ADAPTER *a, const UCHAR digest[32])
{
    assert(a == &device);
    ++checks;
    uint32_t recorded = 0;
    memcpy(&recorded,digest,sizeof(recorded));
    if (fault == 1 || !recorded ||
        !((recorded == generation && permitted[0]) || (recorded == secondId && permitted[1])))
        return STATUS_ACCESS_DENIED;
    return STATUS_SUCCESS;
}
static NTSTATUS NpuAuthorizeGraph(NPU_ADAPTER *a, PUCHAR model, ULONG bytes, UCHAR digest[32])
{
    assert(a == &device);
    ++checks;
    // The production verifier uses CNG SHA-256 and a per-device allowlist.
    // This mock compares the complete blob to its approved copy.
    if (fault == 1) return STATUS_ACCESS_DENIED;
    uint32_t id;
    if (permitted[0] && approvedBytes == bytes && !memcmp(approved,model,bytes)) id = generation;
    else if (permitted[1] && secondBytes == bytes && !memcmp(secondary,model,bytes)) id = secondId;
    else return STATUS_ACCESS_DENIED;
    memset(digest, 0, 32);
    memcpy(digest, &id, sizeof(id));
    return STATUS_SUCCESS;
}
static NTSTATUS NpuEnsureGraphArena(NPU_ADAPTER *a)
{
    ++preparations;
    a->Graph = arena;
    return STATUS_SUCCESS;
}
static NTSTATUS NpuRunTransaction(NPU_ADAPTER *a, BOOLEAN init, void *op, UCHAR fill,
                                   uint32_t *event, uint32_t *irq)
{
    assert(a->Graph && init && !op && !fill);
    *event = 5;
    *irq = 32;
    return STATUS_SUCCESS;
}
static NTSTATUS NpuSubmitGraph(NPU_ADAPTER *a, const VIP_NBG_INFO *info,
                               SUNXI_NPU_ESCAPE_GRAPH *job, UCHAR poison)
{
    ++passes;
    assert(a->NnInitialized && info->CommandBytes);
    if (poison == 0x5a && fault == 2) {
        a->GraphInfo.CommandBytes = 0;
        return STATUS_IO_TIMEOUT;
    }
    job->EventId = 6;
    job->IrqStatus = poison == 0x5a && fault == 4 ? 32 : 64;
    for (uint32_t i = 0; i < info->Outputs; ++i) {
        const uint32_t j = (i+1u) % info->Inputs, k = info->Outputs-i-1u;
        const VIP_NBG_PORT *src = &info->In[j], *dst = &info->Out[k];
        const uint8_t *desc = a->Graph + VIP_NBG_DESC + 192*i;
        const uint32_t inVA = VipNbgU32(desc + 24), outVA = VipNbgU32(desc + 28);
        assert(inVA == VIP_NBG_GRAPH_VA + VIP_NBG_INPUT + src->Offset);
        assert(outVA == VIP_NBG_GRAPH_VA + VIP_NBG_OUTPUT + dst->Offset);
        assert((VipNbgU32(desc + 84) & 0x03ffffffu)*64u == inVA + VipNbgSlotBytes(src->Bytes));
        assert((VipNbgU32(desc + 76) & 0x03ffffffu)*64u == outVA + VipNbgSlotBytes(dst->Bytes));
        const uint8_t *x = a->Graph + (inVA - VIP_NBG_GRAPH_VA);
        uint8_t *y = a->Graph + (outVA - VIP_NBG_GRAPH_VA);
        for (uint32_t r = src->Bytes; r < VipNbgSlotBytes(src->Bytes); ++r) assert(!x[r]);
        for (uint32_t r = 0; r < VipNbgSlotBytes(dst->Bytes); ++r) assert(y[r] == poison);
        // Byte 188 of our synthetic descriptor distinguishes two models
        // with identical port lengths. The value is read from the KMD arena.
        for (uint32_t r = 0; r < dst->Bytes; ++r)
            y[r] = (uint8_t)(x[r % src->Bytes] ^ (i + 19u) ^ desc[188]);
        if (fault == 3 && poison == 0x5a && k == info->Outputs-1u) y[dst->Bytes-1u] ^= 1u;
    }
    return STATUS_SUCCESS;
}
#include "../npu_graph_cache.inl"
void MockFreeImages(void) { NpuFreeGraphImages(&device); }
unsigned MockImages(void) { return (device.GraphImage != NULL ? 1u : 0u) + (device.GraphStandby != NULL ? 1u : 0u); }
#include "../npu_graph.inl"

int MockEscape(SUNXI_NPU_ESCAPE_GRAPH *job, uint32_t bytes, uint64_t *grant)
{
    // Exercise the real KMD grant lifetime. Header validation and the
    // registry/CNG implementation remain platform-specific.
    SUNXI_NPU_ESCAPE_REUSE *ref = job->Header.Op == SunxiNpuEscNbgReuse ?
        (SUNXI_NPU_ESCAPE_REUSE *)job : NULL;
    wireBytes += bytes;
    if (job->ModelBytes) ++uploads;
    else ++references;
    if (fault == 5) job->Header.Op = SunxiNpuEscRunNbg;
    const NTSTATUS rc = NpuRunGraph(&device, grant, job, bytes);
    if (!rc && ref && ref->Reply == SUNXI_NBG_REUSE_NEED_MODEL) ++misses;
    if (rc) {
        assert(!job->EventId && !job->IrqStatus && !job->Sequence && !job->BytesWritten);
        const uint8_t *dst = (const uint8_t *)job + (ref ? sizeof(*ref) : sizeof(*job)) +
            job->ModelBytes + job->InputBytes;
        for (unsigned i = 0; i < job->OutputBytes; ++i) assert(dst[i] == 0);
    }
    if (fault == 6 && !rc) --job->BytesWritten;
    if (ref && !rc) {
        if (fault == 7) --ref->RequestId;
        if (fault == 8) ++ref->Generation;
        if (fault == 9) ref->Reply = SUNXI_NBG_REUSE_NEED_MODEL;
        if (fault == 10) ref->Reserved = 3;
    }
    return rc;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
// A single virtual range in the VIP MMU, independent common buffers on
// the Windows DMA adapter. Never use a CPU physical address as a DMA VA.
C_ASSERT((VIP_LARGE_TABLES % VIP_LARGE_BLOCK_BYTES) == 0);
C_ASSERT((VIP_LARGE_TABLES % VIP_LARGE_MIN_BLOCK) == 0);
C_ASSERT(VIP_LARGE_MIN_BLOCK >= VIP_NBG_DESC);
C_ASSERT((VIP_LARGE_MIN_BLOCK & (PAGE_SIZE-1u)) == 0);

static NTSTATUS NpuAllocChunk(NPU_ADAPTER *a, VIP_LARGE_BLOCK *b, ULONG bytes)
{
    PHYSICAL_ADDRESS bus = {0};
    PUCHAR cpu = a->Dma->DmaOperations->AllocateCommonBuffer(a->Dma,bytes,&bus,FALSE);
    if (!cpu || bus.QuadPart <= 0 || (bus.LowPart & (PAGE_SIZE-1u)) ||
        bus.QuadPart > 0x100000000LL - bytes) {
        if (cpu) a->Dma->DmaOperations->FreeCommonBuffer(a->Dma,bytes,bus,cpu,FALSE);
        ++a->Memory.DmaFailures;
        a->Memory.FailedDmaBytes = bytes;
        return cpu ? STATUS_CONFLICTING_ADDRESSES : STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(cpu,bytes);
    b->Cpu = cpu;
    b->Bus = (uint64_t)bus.QuadPart;
    return STATUS_SUCCESS;
}

static void NpuFreeChunk(NPU_ADAPTER *a, VIP_LARGE_BLOCK *b, ULONG bytes)
{
    if (!b->Cpu) return;
    PHYSICAL_ADDRESS bus;
    bus.QuadPart = (LONGLONG)b->Bus;
    a->Dma->DmaOperations->FreeCommonBuffer(a->Dma,bytes,bus,b->Cpu,FALSE);
    b->Cpu = NULL;
    b->Bus = 0;
}

static void NpuFreeDataChunks(NPU_ADAPTER *a, VIP_LARGE_MAP *map)
{
    while (map->Count) NpuFreeChunk(a,&map->Blocks[--map->Count],map->BlockBytes);
}

void NpuFreeLargeMap(NPU_ADAPTER *a, VIP_LARGE_MAP *map)
{
    NpuFreeDataChunks(a,map);
    NpuFreeChunk(a,&map->Tables,VIP_LARGE_TABLE_BYTES);
    ExFreePoolWithTag(map,NPU_POOL_TAG);
}

static NTSTATUS NpuAllocLargeMap(NPU_ADAPTER *a)
{
    VIP_LARGE_MAP *map = ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*map),NPU_POOL_TAG);
    if (!map) {
        ++a->Memory.ModelFailures;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    NTSTATUS st = NpuAllocChunk(a,&map->Tables,VIP_LARGE_TABLE_BYTES);
    if (!NT_SUCCESS(st)) {
        NpuFreeLargeMap(a,map);
        return st;
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        map->BlockBytes = pass ? VIP_LARGE_MIN_BLOCK : VIP_LARGE_BLOCK_BYTES;
        const unsigned n = VIP_LARGE_TABLES/map->BlockBytes;
        while (map->Count < n) {
#ifdef SUNXI_NPU_BOARD_VERIFY
            // Fail after a nonempty prefix. Case 4 exercises rollback
            // and the 64 KiB tier, case 5 declines both allocations.
            if (map->Count == 7 && (a->TestCase == 5u || (a->TestCase == 4u && !pass))) {
                ++a->Memory.DmaFailures;
                a->Memory.FailedDmaBytes = map->BlockBytes;
                st = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
#endif
            st = NpuAllocChunk(a,&map->Blocks[map->Count],map->BlockBytes);
            if (!NT_SUCCESS(st)) break;
            ++map->Count;
        }
        if (map->Count == n) {
            a->LargeGraph = map;
            a->Memory.BlockBytes = map->BlockBytes;
            a->Memory.BlockCount = map->Count;
            a->Memory.TableBytes = VIP_LARGE_TABLE_BYTES;
            if (pass) ++a->Memory.Fallbacks;
            return STATUS_SUCCESS;
        }
        // The map is still private. No page table points to a chunk.
        NpuFreeDataChunks(a,map);
    }
    NpuFreeLargeMap(a,map);
    return st;
}

typedef enum _NPU_LARGE_OP {
    NpuLargeWrite, NpuLargeFill, NpuLargeRead, NpuLargeVerify
} NPU_LARGE_OP;

static BOOLEAN NpuLargeTransfer(const VIP_LARGE_MAP *map, NPU_LARGE_OP op,
    ULONG offset, PUCHAR data, ULONG bytes, UCHAR value)
{
    if (!VipLargeLayout(map) || offset > VIP_LARGE_TABLES || bytes > VIP_LARGE_TABLES-offset ||
        (op != NpuLargeFill && !data)) return FALSE;
    while (bytes) {
        const unsigned index = offset/map->BlockBytes;
        const unsigned pos = offset%map->BlockBytes;
        const unsigned remaining = map->BlockBytes-pos;
        const unsigned n = bytes < remaining ? bytes : remaining;
        if (index >= map->Count || !map->Blocks[index].Cpu) return FALSE;
        PUCHAR page = map->Blocks[index].Cpu+pos;
        if (op == NpuLargeFill) RtlFillMemory(page,n,value);
        else {
            if (op == NpuLargeWrite) RtlCopyMemory(page,data,n);
            else if (!Vip83ReadResult(page,data,n,op == NpuLargeVerify)) return FALSE;
            data += n;
        }
        bytes -= n;
        offset += n;
    }
    return TRUE;
}

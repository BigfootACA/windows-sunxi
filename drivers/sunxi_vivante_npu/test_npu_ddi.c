/* SPDX-License-Identifier: GPL-2.0-or-later */
/* WDK host test, link with /Gy /OPT:REF and npu_hw.c. Hardware is never opened. */
#include <ntddk.h>
#include <dispmprt.h>
#include <stdio.h>
#include <assert.h>

#undef MmGetSystemAddressForMdlSafe
static PVOID MapTestPages(PMDL mdl, ULONG priority)
{
    assert(priority & MdlMappingNoExecute);
    return mdl->MappedSystemVa;
}
#define MmGetSystemAddressForMdlSafe MapTestPages
// Host callbacks model register side effects and complete the transaction
// through the production ISR. No WDK kernel routines execute in user space.
static ULONG regs[1024];
static ULONG injectedIrq;
static BOOLEAN timeoutNext, stuckReset, corruptAnswer;
static BOOLEAN emulateBatch, corruptBatch;
static ULONGLONG ticks;
static NTSTATUS WaitTest(PVOID object, PLARGE_INTEGER timeout);
static ULONG ReadTest(volatile ULONG *p)
{
    ULONG value = *p;
    if (p == regs + 4) *p = 0;
    return value;
}
static void WriteTest(volatile ULONG *p, ULONG value)
{
    *p = value;
    if (p == regs + 0x3a8 / 4 && value == 1 && !stuckReset) regs[0x388 / 4] = 0;
}
#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#undef KeQueryInterruptTime
#undef KeStallExecutionProcessor
#undef KeClearEvent
#undef KeWaitForSingleObject
#undef KeDelayExecutionThread
#undef KeReleaseMutex
#define READ_REGISTER_ULONG(p) ReadTest(p)
#define WRITE_REGISTER_ULONG(p, v) WriteTest(p, v)
#define KeQueryInterruptTime() (++ticks)
#define KeStallExecutionProcessor(us) ((void)(ticks += (us) * 10))
#define KeClearEvent(event) ((void)(event))
#define KeWaitForSingleObject(obj, reason, mode, alert, time) WaitTest(obj, time)
#define KeDelayExecutionThread(mode, alert, time) (ticks -= (time)->QuadPart)
#define KeReleaseMutex(mutex, wait) ((void)(mutex))
// Keep the unused kernel entrypoint local so the host linker drops all OS imports.
#define DRIVER_INITIALIZE static DRIVER_INITIALIZE
#include "driver.c"
#undef DRIVER_INITIALIZE

static int synchronized;
static unsigned noticeCount;
static unsigned dpcCount;
static DXGKARGCB_NOTIFY_INTERRUPT_DATA lastNotice;
static NTSTATUS APIENTRY Synchronize(HANDLE device, PKSYNCHRONIZE_ROUTINE routine,
    PVOID context, ULONG message, PBOOLEAN result)
{
    assert(device && !message && !synchronized);
    synchronized = 1;
    *result = routine(context);
    synchronized = 0;
    return STATUS_SUCCESS;
}

static void APIENTRY Notify(HANDLE device, DXGKARGCB_NOTIFY_INTERRUPT_DATA *notice)
{
    assert(device && synchronized);
    lastNotice = *notice;
    ++noticeCount;
}

static BOOLEAN APIENTRY Queue(HANDLE device)
{
    assert(device && synchronized);
    ++dpcCount;
    return TRUE;
}

static NTSTATUS WaitTest(PVOID object, PLARGE_INTEGER timeout)
{
    if (!timeout) return STATUS_SUCCESS;
    NPU_ADAPTER *a = CONTAINING_RECORD(object, NPU_ADAPTER, IrqEvent);
    assert(a->DmaOutstanding && a->PendingMask && !synchronized);
    if (timeoutNext) {
        timeoutNext = FALSE;
        return STATUS_TIMEOUT;
    }
    // Reference only for the known-answer transactions. Read packed input
    // from the private DMA arena and the channel count from the descriptor.
    if (a->CommandBytes == 56) {
        PUCHAR base = a->Buffer;
        const ULONG *desc = (const ULONG *)(base + VIP_DESC_OFFSET);
        const unsigned depth = (desc[0] >> 6) & 0x3fffu;
        assert(depth > 0 && depth <= SUNXI_WIDE_CHANNELS && depth == SUNXI_QCONV_CHANNELS(&a->VerifyTile));
        const unsigned side = (desc[1] >> 6) & 0x1fff, span = side - 2;
        assert(side >= 3 && side <= 8 && side * side * depth <= SUNXI_QCONV_MAX_INPUT);
        for (unsigned i = 0; i < span * span; ++i) {
            int sum = 128;
            for (unsigned c = 0; c < depth; ++c) {
                for (unsigned j = 0; j < 9; ++j) {
                    unsigned x = i % span + j % 3, y = i / span + j / 3;
                    sum += (base[VIP_INPUT_OFFSET + c * side * side + y * side + x] - 128) *
                        (a->VerifyTile.Filter[c * 9 + j] - 128);
                }
            }
            base[VIP_OUT_OFFSET + i] = (UCHAR)sum;
        }
        if (corruptAnswer) base[VIP_OUT_OFFSET + span * span - 1] ^= 1;
    }
    if (emulateBatch && a->CommandBytes == 8 * 24 + 40) {
        PUCHAR base = a->Buffer;
        BOOLEAN second = base[VIP_OUT_OFFSET] == 0x5a;
        for (unsigned i = 0; i < 8; ++i) {
            const ULONG *desc = (const ULONG *)(base + VIP_DESC_OFFSET + 192 * i);
            const ULONG src = desc[6] - VIP_CMD_VA + VIP_CMD_OFFSET;
            const ULONG dst = desc[7] - VIP_CMD_VA + VIP_CMD_OFFSET;
            assert(dst == VIP_OUT_OFFSET + i * 512 && src + 64 <= VIP_ARENA_BYTES);
            for (unsigned j = 0; j < 36; ++j)
                base[dst+j] = base[src+9+(j/6)*8+j%6];
        }
        if (corruptBatch && second) base[VIP_OUT_OFFSET + 7*512 + 35] ^= 1;
    }
    regs[VIP_REG_INTR_ACKNOWLEDGE / 4] = injectedIrq ? injectedIrq : (ULONG)a->PendingMask;
    injectedIrq = 0;
    synchronized = 1;
    assert(NpuDdiInterruptRoutine(a, 0));
    synchronized = 0;
    return STATUS_SUCCESS;
}

static void CheckTileBatch(NPU_ADAPTER *a)
{
    static SUNXI_NPU_ESCAPE_BATCH job;
    DXGKARG_ESCAPE req = {0};
    req.pPrivateDriverData = &job;
    req.PrivateDriverDataSize = sizeof(job);
    req.Flags.HardwareAccess = 1;
    job.First.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    job.First.Header.Version = SUNXI_NPU_UAPI_VERSION;
    job.First.Header.Op = SunxiNpuEscTileBatch;
    job.First.Header.PayloadBytes = sizeof(job) - sizeof(job.First.Header);
    SUNXI_QCONV_WIDE *op = &job.First.Conv;
    op->ScaleBits = 0x3f800000;
    op->InputZero = op->FilterZero = op->OutputZero = 128;
    RtlFillMemory(op->Filter, sizeof(op->Filter), 128);
    op->Filter[4] = 129;
    const LONG64 before = a->JobsSubmitted;
    job.Count = 7; // exact length is checked, including a surplus slot
    op->Width = op->Height = 8;
    assert(NpuDdiEscape(a, &req) == STATUS_INVALID_PARAMETER);
    job.Count = 8;
    op->Width = op->Height = 32; // only four large outputs fit
    assert(NpuDdiEscape(a, &req) == STATUS_INVALID_PARAMETER);
    assert(a->JobsSubmitted == before && !job.First.Sequence && !job.First.BytesWritten);
    op->Width = op->Height = 8;
    RtlFillMemory(op->Input, 64, 17);
    for (unsigned i = 0; i < 7; ++i)
        RtlFillMemory(job.Extra[i].Input, 64, (UCHAR)(18 + i));
    emulateBatch = TRUE;
    assert(NpuDdiEscape(a, &req) == STATUS_SUCCESS && a->JobsSubmitted == before + 2);
    assert(job.First.BytesWritten == 288 && job.First.Sequence && job.First.Output[0] == 17);
    assert(job.First.IrqStatus == (1u << job.First.EventId));
    for (unsigned i = 0; i < 7; ++i) assert(job.Extra[i].Output[35] == 18 + i);
    const ULONG last = job.First.Sequence;
    RtlFillMemory(job.First.Output, sizeof(job.First.Output), 0x37);
    RtlFillMemory(job.Extra[6].Output, sizeof(job.Extra[6].Output), 0x71);
    corruptBatch = TRUE;
    assert(NpuDdiEscape(a, &req) == STATUS_DEVICE_DATA_ERROR);
    assert(!job.First.BytesWritten && !job.First.Sequence && !a->VerifiedDepths[0]);
    assert(a->JobsSubmitted == before + 4 && a->Sequence == last);
    assert(job.First.Output[0] == 0x37 && job.Extra[6].Output[35] == 0x71);
    corruptBatch = FALSE;
    assert(NpuDdiEscape(a, &req) == STATUS_SUCCESS && job.First.Sequence == last + 1);
    assert(a->JobsSubmitted == before + 8); // two self-checks and two batch passes
    timeoutNext = TRUE;
    assert(NpuDdiEscape(a, &req) == STATUS_IO_TIMEOUT);
    assert(!job.First.BytesWritten && !job.First.Sequence && a->JobsSubmitted == before + 9);
    assert(NpuReady(a) && !a->DmaOutstanding);
    static SUNXI_COMPACT_PACKET packet;
    static UCHAR original[SUNXI_COMPACT_PAYLOAD_MAX];
    req.pPrivateDriverData = &packet;
    req.PrivateDriverDataSize = SunxiCompactEncode(&packet.Prefix, sizeof(packet), op, &job, 99);
    assert(req.PrivateDriverDataSize && req.PrivateDriverDataSize < sizeof(job));
    const ULONG payload = req.PrivateDriverDataSize - sizeof(packet.Prefix);
    RtlCopyMemory(original, packet.Data, payload);
    const LONG64 start = a->JobsSubmitted;
    packet.Prefix.Count = 9;
    assert(NpuDdiEscape(a, &req) == STATUS_INVALID_PARAMETER && a->JobsSubmitted == start);
    packet.Prefix.Count = 8;
    corruptBatch = TRUE;
    assert(NpuDdiEscape(a, &req) == STATUS_DEVICE_DATA_ERROR);
    assert(!packet.Prefix.BytesWritten && !packet.Prefix.Sequence);
    assert(!memcmp(original, packet.Data, payload));
    corruptBatch = FALSE;
    assert(NpuDdiEscape(a, &req) == STATUS_SUCCESS);
    assert(packet.Prefix.BytesWritten == 288 && packet.Prefix.RequestId == 99);
    assert(SunxiCompactReceive(&packet.Prefix, req.PrivateDriverDataSize, op, &job, NULL, 0, 99));
    assert(job.First.Output[0] == 17 && job.Extra[6].Output[35] == 24);
    assert(NpuDdiEscape(a, &req) == STATUS_INVALID_PARAMETER); // already completed
    puts("PASS: compact shape rejection, no partial result, recovery and stale packet");
    emulateBatch = FALSE;
    puts("PASS: atomic batch, damaged last tile, depth recheck and timeout without replay");
}

static void CheckRecovery(NPU_ADAPTER *a)
{
    a->Regs = (PUCHAR)regs;
    a->RegBytes = sizeof(regs);
    regs[VIP_REG_CHIP_ID/4] = 0x9000;
    regs[VIP_REG_CHIP_REV/4] = 0x9202;
    regs[VIP_REG_CHIP_CUSTOMER_ID/4] = 0x1000003b;
    regs[VIP_REG_HI_IDLE/4] = 0x7fffffff;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    SunxiNpuHwProbe(&io, &a->ChipInfo);
    assert(NpuRecover(a) == STATUS_SUCCESS);
    DXGKARG_ESCAPE request = {0};
    SUNXI_NPU_ESCAPE_PING ping = {0};
    SUNXI_NPU_ESCAPE_HEADER *hdr = (SUNXI_NPU_ESCAPE_HEADER *)&ping;
    hdr->Magic = SUNXI_NPU_ESCAPE_MAGIC;
    hdr->Version = SUNXI_NPU_UAPI_VERSION;
    hdr->Op = SunxiNpuEscPingFe;
    hdr->PayloadBytes = sizeof(ping) - sizeof(*hdr);
    request.Flags.HardwareAccess = 1;
    request.pPrivateDriverData = &ping;
    request.PrivateDriverDataSize = sizeof(ping);
    timeoutNext = TRUE;
    assert(NpuDdiEscape(a, &request) == STATUS_IO_TIMEOUT);
    assert(NpuReady(a) && !a->NnInitialized && !a->DmaOutstanding);
    assert(a->JobsSubmitted == 1 && a->JobsCompleted == 0);
    assert(NpuDdiEscape(a, &request) == STATUS_SUCCESS && a->NnInitialized);
    assert(a->JobsSubmitted == 3 && a->JobsCompleted == 2);
    assert(NpuDdiEscape(a, &request) == STATUS_SUCCESS && a->JobsCompleted == 3);
    corruptAnswer = TRUE;
    assert(NpuVerifyConv(a, 3) == STATUS_DEVICE_DATA_ERROR && !a->VerifiedDepths[0]);
    corruptAnswer = FALSE;
    for (unsigned depth = 1; depth <= 16; ++depth)
        assert(NpuVerifyConv(a, depth) == STATUS_SUCCESS);
    assert(a->VerifiedDepths[0] == 0xffff);
    for (unsigned depth = 17; depth <= SUNXI_WIDE_CHANNELS; ++depth)
        assert(NpuVerifyConv(a, depth) == STATUS_SUCCESS);
    assert(NpuVerifyConv(a, SUNXI_WIDE_CHANNELS + 1) == STATUS_INVALID_PARAMETER);
    assert(a->VerifiedDepths[4] == 0xffffffffu);
    CheckTileBatch(a);
    puts("PASS: depth gate 1..160 and overflow rejection");
    puts("PASS: per-depth gate, cancellation before requantization, incorrect result rejected");
    injectedIrq = VIP_INTR_MMU_EXCEPTION;
    regs[VIP_REG_MMU_STATUS/4] = 3;
    regs[VIP_REG_MMU_FAULT_ADDRESS/4] = 0x01005000;
    assert(NpuDdiEscape(a, &request) == STATUS_IO_DEVICE_ERROR);
    regs[VIP_REG_MMU_FAULT_ADDRESS/4] = 0;
    SUNXI_NPU_FAULT_DIAG snapshot;
    assert(NpuReadSnapshot(a, &snapshot) && snapshot.MmuExcepAddr == 0x01005000);
    assert(a->MmuFaults == 1 && !a->AxiFaults && !a->NnInitialized && !a->VerifiedDepths[0]);
    injectedIrq = VIP_INTR_AXI_BUS_ERROR;
    stuckReset = TRUE;
    assert(NpuDdiEscape(a, &request) == STATUS_IO_DEVICE_ERROR);
    assert(a->AxiFaults == 1 && a->Faulted && a->DmaOutstanding);
    assert(NpuPowerDown(a) == STATUS_IO_DEVICE_ERROR && a->DmaOutstanding);
    stuckReset = FALSE;
    assert(NpuRecover(a) == STATUS_SUCCESS);
    assert(NpuDdiEscape(a, &request) == STATUS_SUCCESS && a->NnInitialized);
    assert(NpuPowerDown(a) == STATUS_SUCCESS && !a->DmaOutstanding);
    assert(!a->VerifiedDepths[4]);
    puts("PASS: ISR, init once per reset, escape timeout, distinct fault snapshots, blocked DMA reuse");
}

static void CheckPaging(NPU_ADAPTER *a)
{
    static ULONG storage[NPU_BUFFER_BYTES / sizeof(ULONG)];
    static ULONG pages[PAGE_SIZE * 2 / sizeof(ULONG)];
    a->Buffer = storage;
    a->BusAddress.QuadPart = 0x10000;
    const LONGLONG start = a->BusAddress.QuadPart + VIP_ARENA_BYTES;
    DXGK_QUERYSEGMENTOUT4 segments = {0};
    DXGKARG_QUERYADAPTERINFO q = {0};
    DXGK_SEGMENTDESCRIPTOR4 desc[2];
    q.Type = DXGKQAITYPE_QUERYSEGMENT4;
    q.pOutputData = &segments;
    q.OutputDataSize = sizeof(segments);
    assert(NpuDdiQueryAdapterInfo(a, &q) == STATUS_SUCCESS);
    assert(segments.NbSegment == 2 && segments.PagingBufferSegmentId == 2);
    assert(segments.SegmentDescriptorStride == sizeof(desc[0]));
    segments.pSegmentDescriptor = (BYTE *)desc;
    segments.NbSegment = 1;
    assert(NpuDdiQueryAdapterInfo(a, &q) == STATUS_BUFFER_TOO_SMALL);
    segments.NbSegment = 2;
    assert(NpuDdiQueryAdapterInfo(a, &q) == STATUS_SUCCESS);
    assert(!desc[0].Flags.Aperture && desc[0].BaseAddress.QuadPart == start);
    assert(desc[1].Flags.Aperture && desc[1].Flags.CpuVisible && desc[1].CommitLimit);
    assert(segments.PagingBufferSegmentId == 2 && segments.PagingBufferSize <= desc[1].Size);
    assert(NpuDdiDispatchIoRequest(NULL, 0, NULL) == STATUS_NOT_SUPPORTED);
    DXGKARG_BUILDPAGINGBUFFER aperture = {0};
    aperture.Operation = DXGK_OPERATION_MAP_APERTURE_SEGMENT;
    aperture.MapApertureSegment.SegmentId = 2;
    aperture.MapApertureSegment.OffsetInPages = desc[1].Size / PAGE_SIZE - 1;
    aperture.MapApertureSegment.NumberOfPages = 1;
    assert(NpuDdiBuildPagingBuffer(a, &aperture) == STATUS_SUCCESS);
    aperture.MapApertureSegment.NumberOfPages = 2;
    assert(NpuDdiBuildPagingBuffer(a, &aperture) == STATUS_INVALID_PARAMETER);
    aperture.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    aperture.UnmapApertureSegment.NumberOfPages = 1;
    assert(NpuDdiBuildPagingBuffer(a, &aperture) == STATUS_SUCCESS);
    aperture.UnmapApertureSegment.SegmentId = 1;
    assert(NpuDdiBuildPagingBuffer(a, &aperture) == STATUS_INVALID_PARAMETER);
    DXGKARG_BUILDPAGINGBUFFER b = {0};
    b.Operation = DXGK_OPERATION_FILL;
    b.Fill.Destination.SegmentId = 1;
    b.Fill.Destination.SegmentAddress.QuadPart = start;
    b.Fill.FillPattern = 0x12345678;
    b.Fill.FillSize = PAGE_SIZE;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(storage[0] == 0 && storage[VIP_ARENA_BYTES / 4] == b.Fill.FillPattern);
    b.Fill.Destination.SegmentAddress.QuadPart = start - PAGE_SIZE;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_INVALID_PARAMETER);
    assert(!storage[0]);

    MDL mdl = {0};
    mdl.MappedSystemVa = pages;
    mdl.ByteCount = sizeof(pages);
    pages[PAGE_SIZE / 4] = 0xabcd;
    RtlZeroMemory(&b, sizeof(b));
    b.Operation = DXGK_OPERATION_TRANSFER;
    b.Transfer.Source.pMdl = &mdl;
    b.Transfer.Destination.SegmentId = 1;
    b.Transfer.Destination.SegmentAddress.QuadPart = start;
    b.Transfer.MdlOffset = 1;
    b.Transfer.TransferOffset = 2 * PAGE_SIZE;
    b.Transfer.TransferSize = PAGE_SIZE;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(storage[(VIP_ARENA_BYTES + 2 * PAGE_SIZE) / 4] == 0xabcd && storage[VIP_ARENA_BYTES / 4] == 0x12345678);
    b.Transfer.Source.SegmentId = 1;
    b.Transfer.Source.SegmentAddress.QuadPart = start;
    b.Transfer.Destination.SegmentId = 0;
    b.Transfer.Destination.pMdl = &mdl;
    b.Transfer.MdlOffset = 0;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS && pages[0] == 0xabcd);
    b.Operation = DXGK_OPERATION_FLUSH_TLB;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_NOT_SUPPORTED);
}

static void CheckGpuVa(NPU_ADAPTER *a)
{
    a->VidMmVa = TRUE;
    NPU_PROCESS process = {0};
    NPU_DEVICE_OBJ device = {0};
    NPU_CONTEXT_OBJ ctx = {0};
    process.Adapter = device.Adapter = a;
    device.Process = &process;
    ctx.Device = &device;
    DXGKARG_SETROOTPAGETABLE root = {0};
    root.hContext = &ctx;
    root.Address.SegmentId = 1;
    root.NumEntries = 256;
    NpuDdiSetRootPageTable(a, &root);
    assert(ctx.RootEntries == 256);
    PUCHAR memory = (PUCHAR)a->Buffer + VIP_ARENA_BYTES;
    DXGK_PTE entries[4] = {0};
    for (UINT i = 0; i < 4; ++i) {
        entries[i].Valid = 1;
        entries[i].Segment = 1;
        entries[i].PageAddress = 4;
    }
    DXGKARG_BUILDPAGINGBUFFER b = {0};
    b.Operation = DXGK_OPERATION_UPDATE_PAGE_TABLE;
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u = &b.UpdatePageTable;
    u->UpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    u->PageTableAddress.CpuVirtual = memory;
    u->PageTableLevel = 1;
    u->StartIndex = 2;
    u->NumPageTableEntries = 1;
    u->pPageTableEntries = entries;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    u->PageTableAddress.CpuVirtual = memory + 4 * PAGE_SIZE;
    u->PageTableLevel = 0;
    // Windows 26100: InitPagingProcessVaSpace updates 16 read-only
    // segment-zero PTEs starting at slot 4, with PFNs above 4 GiB.
    DXGK_PTE sys[16] = {0};
    for (UINT i = 0; i < 16; ++i) {
        sys[i].Flags = 9;
        sys[i].PageAddress = 0x1b9792 + i;
    }
    u->StartIndex = 4;
    u->NumPageTableEntries = 16;
    u->pPageTableEntries = sys;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    UINT32 *leaf = (UINT32 *)u->PageTableAddress.CpuVirtual;
    assert(leaf[4] == 0x01b97929 && leaf[19] == 0x01b97a19);
    assert(!NpuVaPage(&ctx, 0x02004000, 4, FALSE));
    sys[0].ReadOnly = 0;
    sys[15].PageAddress = 0x10000000;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_NOT_SUPPORTED);
    assert(leaf[4] == 0x01b97929);
    sys[15].PageAddress = 0x1b97a1;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(!NpuVaPage(&ctx, 0x02004000, 4, TRUE));
    u->pPageTableEntries = entries;
    u->StartIndex = 0;
    u->NumPageTableEntries = 4;
    u->Flags.Repeat = 1;
    entries[0].PageAddress = 8;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(NpuVaPage(&ctx, 0x02001000, 64, FALSE) == memory + 8 * PAGE_SIZE);
    u->Flags.Repeat = 0;
    for (UINT i = 0; i < 4; ++i) entries[i].PageAddress = 8 + i;
    entries[0].ReadOnly = 1;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(!NpuVaPage(&ctx, 0x02000000, 64, TRUE));
    // Windows 26100 uses a virtual fill when creating the command page.
    DXGKARG_BUILDPAGINGBUFFER fill = {0};
    fill.Operation = DXGK_OPERATION_VIRTUAL_FILL;
    fill.hSystemContext = &ctx;
    fill.FillVirtual.FillSizeInBytes = PAGE_SIZE;
    fill.FillVirtual.DestinationVirtualAddress = 0x02001000;
    RtlFillMemory(memory + 9 * PAGE_SIZE, PAGE_SIZE, 0xcd);
    assert(NpuDdiBuildPagingBuffer(a, &fill) == STATUS_SUCCESS);
    for (UINT i = 0; i < PAGE_SIZE; ++i) assert(!memory[9 * PAGE_SIZE + i]);
    fill.FillVirtual.DestinationVirtualAddress = 0x02001ffc;
    fill.FillVirtual.FillSizeInBytes = 8;
    fill.FillVirtual.FillPattern = 0x12345678;
    assert(NpuDdiBuildPagingBuffer(a, &fill) == STATUS_SUCCESS);
    assert(*(PULONG)(memory + 10 * PAGE_SIZE - 4) == 0x12345678);
    assert(*(PULONG)(memory + 10 * PAGE_SIZE) == 0x12345678);
    fill.FillVirtual.DestinationVirtualAddress = 0x02003ffc;
    *(PULONG)(memory + 12 * PAGE_SIZE - 4) = 0;
    assert(NpuDdiBuildPagingBuffer(a, &fill) == STATUS_INVALID_PARAMETER);
    assert(!*(PULONG)(memory + 12 * PAGE_SIZE - 4));
    fill.FillVirtual.DestinationVirtualAddress = 0x02000000;
    assert(NpuDdiBuildPagingBuffer(a, &fill) == STATUS_INVALID_PARAMETER);
    fill.FillVirtual.DestinationVirtualAddress = 0xfffffffc;
    assert(NpuDdiBuildPagingBuffer(a, &fill) == STATUS_INVALID_PARAMETER);
    assert(!NpuVaPage(&ctx, 0x02000ffe, 4, FALSE));
    assert(!NpuVaPage(&ctx, 0x01000000, 4, TRUE));
    SUNXI_NPU_CMD_PACKET cmd = {0};
    cmd.Magic = SUNXI_NPU_CMD_MAGIC;
    cmd.Op = SunxiNpuCmdDmlConv;
    cmd.DimN = cmd.DimC = 1;
    cmd.DimW = cmd.DimH = 8;
    cmd.Param0 = 0x3f800000;
    cmd.Param1 = 0x808080;
    cmd.InputGpuVa = 0x02000000u;
    cmd.WeightGpuVa = 0x02001000u;
    cmd.OutputGpuVa = 0x02002000u;
    cmd.AuxGpuVa = 0x02003000u;
    memory[8 * PAGE_SIZE + 7] = 97;
    memory[9 * PAGE_SIZE + 4] = 129;
    SUNXI_NPU_ESCAPE_WIDE job = {0};
    NPU_VA_OUTPUT output = {0};
    assert(NpuPrepareVaJob(&ctx, &cmd, &job, &output) == STATUS_SUCCESS);
    assert(output.Rows[0].First == memory + 10 * PAGE_SIZE && job.Conv.Input[7] == 97 && job.Conv.Filter[4] == 129);
    entries[2].Valid = 0;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(NpuPrepareVaJob(&ctx, &cmd, &job, &output) == STATUS_INVALID_PARAMETER);
    // Cross-page views use discontiguous backing pages. A read-only or
    // unmapped second output page must reject the whole job before writing.
    entries[1].PageAddress = 14;
    entries[2].Valid = 1;
    entries[3].PageAddress = 19;
    entries[3].ReadOnly = 1;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    cmd.InputGpuVa = 0x02000ffcu;
    cmd.OutputGpuVa = 0x02002ff0u;
    cmd.AuxGpuVa = 0;
    memory[9 * PAGE_SIZE - 4] = 33;
    memory[14 * PAGE_SIZE] = 94;
    memory[14 * PAGE_SIZE + 187] = 191;
    memory[14 * PAGE_SIZE + 26] = 132;
    cmd.DimC = 3;
    memory[11 * PAGE_SIZE - 1] = 0x77;
    assert(NpuPrepareVaJob(&ctx, &cmd, &job, &output) == STATUS_INVALID_PARAMETER);
    assert(memory[11 * PAGE_SIZE - 1] == 0x77);
    entries[3].ReadOnly = 0;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    assert(NpuPrepareVaJob(&ctx, &cmd, &job, &output) == STATUS_SUCCESS);
    assert(job.Conv.Input[0] == 33 && job.Conv.Input[4] == 94);
    assert(job.Conv.ExtraChannels == 2 && job.Conv.Input[191] == 191 && job.Conv.Filter[26] == 132);
    cmd.DimC = 17;
    assert(NpuPrepareVaJob(&ctx, &cmd, &job, &output) == STATUS_INVALID_PARAMETER);
    cmd.DimC = 3;
    assert(output.Rows[0].Head == 16 && output.Rows[0].Size == 36 && output.Rows[0].Second == memory + 19 * PAGE_SIZE);
    for (unsigned i = 0; i < 36; ++i) job.Output[i] = (UCHAR)(i + 1);
    job.Sequence = 1;
    job.BytesWritten = 36;
    assert(NpuPublishVaJob(&output, &job) == STATUS_SUCCESS);
    assert(memory[11 * PAGE_SIZE - 1] == 16 && memory[19 * PAGE_SIZE] == 17);
    assert(memory[19 * PAGE_SIZE + 19] == 36 && !memory[11 * PAGE_SIZE]);
    assert(!NpuResolveSpan(&ctx, 0xfffffffeULL, 4, FALSE, &output.Rows[0]));
    assert(!NpuResolveSpan(&ctx, 0x02000000u, PAGE_SIZE + 1, FALSE, &output.Rows[0]));
    // Submit a copy via the actual DXGK entrypoint. Its command occupies
    // slot 1 of a page. Both tensor views cross discontiguous mappings.
    SUNXI_NPU_CMD_PACKET transfer = {0};
    transfer.Magic = SUNXI_NPU_CMD_MAGIC;
    transfer.Op = SunxiNpuCmdCopyBuffer;
    transfer.InputGpuVa = cmd.InputGpuVa;
    transfer.OutputGpuVa = cmd.OutputGpuVa;
    transfer.DimW = 36;
    RtlCopyMemory(memory + 8*PAGE_SIZE + 256, &transfer, sizeof(transfer));
    DXGKARG_SUBMITCOMMANDVIRTUAL submission = {0};
    submission.hContext = &ctx;
    submission.DmaBufferVirtualAddress = 0x02000100u;
    submission.DmaBufferSize = sizeof(transfer);
    submission.SubmissionFenceId = 9;
    BOOLEAN previous = a->V83;
    a->V83 = TRUE;
    assert(NpuDdiSubmitCommandVirtual(a, &submission) == STATUS_SUCCESS);
    assert(lastNotice.InterruptType == DXGK_INTERRUPT_DMA_COMPLETED);
    assert(lastNotice.DmaCompleted.SubmissionFenceId == 9 && !a->PacketActive);
    assert(memory[11*PAGE_SIZE - 16] == 33 && memory[11*PAGE_SIZE - 12] == 94);
    assert(!memcmp(memory + 19*PAGE_SIZE, memory + 14*PAGE_SIZE + 12, 20));
    memory[11*PAGE_SIZE - 16] = 0x78;
    entries[3].Valid = 0;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    submission.SubmissionFenceId = 10;
    assert(NpuDdiSubmitCommandVirtual(a, &submission) == STATUS_INVALID_PARAMETER);
    assert(noticeCount == 1 && dpcCount == 1 && memory[11*PAGE_SIZE - 16] == 0x78);
    a->V83 = previous;
    puts("PASS: ordered GPUVA copy, command offset, invalidated tail and scheduler fence");
    assert(NpuPrepareVaJob(&ctx, &cmd, &job, &output) == STATUS_INVALID_PARAMETER);
    puts("PASS: split VA spans, discontiguous pages, permissions and range wrap");
    b.Operation = DXGK_OPERATION_FLUSH_TLB;
    assert(NpuDdiBuildPagingBuffer(a, &b) == STATUS_SUCCESS);
    a->VidMmVa = FALSE;
    puts("PASS: VidMm root, repeat, translation, job binding, read-only and invalidated pages");
}

int main(void)
{
    NPU_ADAPTER a = {0};
    a.Started = 1;
    a.Dxgk.DeviceHandle = &a;
    a.Dxgk.DxgkCbSynchronizeExecution = Synchronize;
    a.Dxgk.DxgkCbNotifyInterrupt = Notify;
    a.Dxgk.DxgkCbQueueDpc = Queue;
    CheckPaging(&a);
    CheckGpuVa(&a);
    noticeCount = dpcCount = 0;

    DXGKARG_QUERYADAPTERINFO query = {0};
    DXGK_DRIVERCAPS caps = {0};
    query.Type = DXGKQAITYPE_DRIVERCAPS;
    query.pOutputData = &caps;
    query.OutputDataSize = sizeof(caps);
    assert(NpuDdiQueryAdapterInfo(&a, &query) == STATUS_SUCCESS);
    assert(caps.MiscCaps.ComputeOnly && !caps.MemoryManagementCaps.GpuMmuSupported);
    assert(!caps.SchedulingCaps.CancelCommandAware && caps.SchedulingCaps.PreemptionAware);
    query.Type = DXGKQAITYPE_DEVICE_TYPE_CAPS;
    assert(NpuDdiQueryAdapterInfo(&a, &query) == STATUS_NOT_SUPPORTED);

    DXGKARG_SUBMITCOMMAND cmd = {0};
    cmd.SubmissionFenceId = 12;
    assert(NpuDdiSubmitCommand(&a, &cmd) == STATUS_SUCCESS);
    assert(lastNotice.InterruptType == DXGK_INTERRUPT_DMA_COMPLETED);
    assert(lastNotice.DmaCompleted.SubmissionFenceId == 12);
    cmd.SubmissionFenceId = 13;
    cmd.DmaBufferSubmissionEndOffset = 4;
    assert(NpuDdiSubmitCommand(&a, &cmd) == STATUS_SUCCESS);
    assert(lastNotice.InterruptType == DXGK_INTERRUPT_DMA_FAULTED && a.LastCompletedFence == 12);
    assert(lastNotice.DmaFaulted.FaultedFenceId == 13);
    DXGKARG_PREEMPTCOMMAND preempt = {0};
    preempt.PreemptionFenceId = 14;
    assert(NpuDdiPreemptCommand(&a, &preempt) == STATUS_SUCCESS);
    assert(lastNotice.DmaPreempted.LastCompletedFenceId == 12);
    assert(lastNotice.InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED && !synchronized);
    assert(noticeCount == 3 && dpcCount == 3);
    NPU_NOTICE active = {0};
    active.Adapter = &a;
    active.Data.DmaCompleted.SubmissionFenceId = 15;
    assert(NpuSynchronize(&a, NpuBeginPacket, &active) == STATUS_SUCCESS);
    preempt.PreemptionFenceId = 16;
    assert(NpuDdiPreemptCommand(&a, &preempt) == STATUS_SUCCESS && noticeCount == 3);
    assert(a.PacketActive && a.PreemptPending && a.LastSubmittedFence == 15);
    active.Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    assert(NpuSynchronize(&a, NpuNotifyScheduler, &active) == STATUS_SUCCESS);
    assert(!a.PacketActive && !a.PreemptPending && noticeCount == 5);
    assert(lastNotice.InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED);
    assert(lastNotice.DmaPreempted.LastCompletedFenceId == 15);
    assert(lastNotice.DmaPreempted.PreemptionFenceId == 16);
    CheckRecovery(&a);
    puts("PASS: WDK DDI paging, offsets, caps, synchronized fences, fault and preemption");
    return 0;
}

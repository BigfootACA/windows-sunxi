/* SPDX-License-Identifier: GPL-2.0-or-later */
// Host-only transport test. Compile with npu_ep_core.c and SUNXI_NPU_EP_BUILD_DLL.
#include <assert.h>
#include "sunxi_npu_ep.cpp"

#define main SunxiProbeMain
#include "sunxi_npu_probe.c"
#undef main

int CheckDml(SUNXI_NPU_EP_HANDLE, int) { return 8; }
int CheckGpuVa(SUNXI_NPU_EP_HANDLE) { return 8; } // Exercised separately on a board.

enum class Response { QueryFailed, PingFailed, DeviceError, WrongEvent, Valid, Conv, BadOutput, ShortWrite, StaleSequence, MissingJobs };
static Response response;
static unsigned pingCount, jobs, sequence, batchCalls;

static NTSTATUS APIENTRY MockEscape(const D3DKMT_ESCAPE *request)
{
    assert(request->Flags.HardwareAccess);
    auto *hdr = static_cast<SUNXI_NPU_ESCAPE_HEADER *>(request->pPrivateDriverData);
    assert(hdr->PayloadBytes + sizeof(*hdr) == request->PrivateDriverDataSize);
    if (hdr->Op == SunxiNpuEscQueryChip) {
        if (response == Response::QueryFailed) return STATUS_DEVICE_NOT_READY;
        auto *info = reinterpret_cast<SUNXI_NPU_ESCAPE_CHIP_INFO *>(hdr);
        info->ChipId = 1;
        info->ChipRev = 2;
        info->CustomerId = 3;
        info->Capabilities = SUNXI_NPU_CAP_FE_PING | SUNXI_NPU_CAP_QCONV3;
        info->JobsCompleted = response == Response::MissingJobs ? 0 : jobs;
        hdr->Status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }
    if (hdr->Op == SunxiNpuEscCompactTiles) {
        ++batchCalls;
        auto *wire = reinterpret_cast<SUNXI_NPU_COMPACT *>(hdr);
        SUNXI_NPU_ESCAPE_BATCH work = {};
        assert(SunxiCompactDecode(wire, request->PrivateDriverDataSize, &work));
        assert(work.Count == 1 || work.Count == 8);
        if (response == Response::PingFailed) return STATUS_IO_TIMEOUT;
        work.First.EventId = 1;
        work.First.IrqStatus = 2;
        work.First.BytesWritten = 36 * work.Count;
        work.First.Sequence = 501;
        memset(work.First.Output, 17, 36);
        if (work.Count == 8) memset(work.Extra[6].Output, 24, 36);
        assert(SunxiCompactComplete(wire, request->PrivateDriverDataSize, &work));
        hdr->Status = STATUS_SUCCESS;
        if (response == Response::StaleSequence) --wire->RequestId;
        if (response == Response::ShortWrite) --wire->BytesWritten;
        if (response == Response::WrongEvent) ++wire->EventId;
        return STATUS_SUCCESS;
    }
    if (hdr->Op == SunxiNpuEscTileBatch) {
        ++batchCalls;
        auto *batch = reinterpret_cast<SUNXI_NPU_ESCAPE_BATCH *>(hdr);
        auto &first = batch->First;
        assert(request->PrivateDriverDataSize == SunxiBatchPacketBytes(batch->Count));
        assert(batch->Count == 8 && first.Conv.Width == 8 && first.Conv.Height == 8);
        if (response == Response::PingFailed) return STATUS_IO_TIMEOUT;
        hdr->Status = response == Response::DeviceError ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
        first.BytesWritten = response == Response::ShortWrite ? 287 : 288;
        first.Sequence = response == Response::StaleSequence ? 0 : 240;
        first.EventId = 29;
        first.IrqStatus = response == Response::WrongEvent ? 1 : (1u << 29);
        if (response == Response::BadOutput) --batch->Count;
        return STATUS_SUCCESS;
    }
    if (hdr->Op == SunxiNpuEscQConv3) {
        auto *job = reinterpret_cast<SUNXI_NPU_ESCAPE_QCONV3 *>(hdr);
        const auto &c = job->Conv;
        assert(c.Width == 8 && c.Height == 8 && c.ScaleBits == 0x3f000000u);
        for (unsigned i = 0; i < 36; ++i) {
            int sum = static_cast<int>(c.BiasBits);
            for (unsigned j = 0; j < 9; ++j) {
                unsigned index = (i / 6 + j / 3) * 8 + i % 6 + j % 3;
                sum += (c.Input[index] - c.InputZero) * (c.Filter[j] - c.FilterZero);
            }
            job->Output[i] = static_cast<uint8_t>(c.OutputZero + sum / 2);
        }
        if (response == Response::BadOutput) job->Output[35] ^= 1;
        job->Sequence = response == Response::StaleSequence ? 1 : ++sequence;
        job->EventId = 12;
        job->IrqStatus = 1u << 12;
        job->BytesWritten = response == Response::ShortWrite ? 35 : 36;
        jobs += 2;
        hdr->Status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }
    assert(hdr->Op == SunxiNpuEscPingFe);
    ++jobs;
    ++pingCount;
    if (response == Response::PingFailed) return STATUS_IO_TIMEOUT;
    auto *ping = reinterpret_cast<SUNXI_NPU_ESCAPE_PING *>(hdr);
    ping->EventId = 4;
    ping->IrqStatus = response == Response::WrongEvent ? 8 : 16;
    hdr->Status = response == Response::DeviceError ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

int main()
{
    _SUNXI_NPU_EP_HANDLE device = {};
    device.Kmt.Escape = MockEscape;
    device.Priv.ChipId = 1;
    device.Priv.ChipRev = 2;
    device.Priv.CustomerId = 3;
    device.Priv.Capabilities = SUNXI_NPU_CAP_FE_PING;
    response = Response::QueryFailed;
    assert(CheckDevice(&device, false) == 3 && pingCount == 0);
    response = Response::PingFailed;
    assert(CheckDevice(&device, false) == 4);
    response = Response::DeviceError;
    assert(CheckDevice(&device, false) == 4);
    response = Response::WrongEvent;
    assert(CheckDevice(&device, true) == 4);
    response = Response::Valid;
    assert(CheckDevice(&device, true) == 0);
    assert(CheckDevice(&device, false) == 5 && pingCount == 5);

    float x = 2, result = -1;
    SUNXI_EP_GEMM_PARAMS params = {1, 1, 1, 1, 0, false, false, false};
    assert(SunxiNpuEpRunGemmFp32(&device, &params, &x, &x, nullptr, &result) == SUNXI_EP_UNSUPPORTED);
    assert(result == -1 && pingCount == 5);
    assert(SunxiNpuEpRunGemmFp32(nullptr, &params, &x, &x, nullptr, &result) == 0 && result == 4);
    const uint8_t graph[] = {1};
    uint32_t eventId = 99;
    assert(SunxiNpuEpSubmitNbg(&device, graph, sizeof(graph), &eventId) == SUNXI_EP_UNSUPPORTED);
    assert(eventId == 0 && pingCount == 5);
    device.Priv.Capabilities |= SUNXI_NPU_CAP_QCONV3;
    response = Response::Conv;
    assert(CheckDevice(&device, false) == 0 && sequence == 3);
    response = Response::ShortWrite;
    assert(CheckDevice(&device, false) == 5);
    response = Response::StaleSequence;
    assert(CheckDevice(&device, false) == 5);
    response = Response::BadOutput;
    assert(CheckDevice(&device, false) == 6);
    response = Response::MissingJobs;
    assert(CheckDevice(&device, false) == 7);
    SUNXI_NPU_ESCAPE_BATCH batch = {};
    batch.Count = 8;
    batch.First.Conv.Width = batch.First.Conv.Height = 8;
    assert(!sunxi::SupportsTileBatch(&device));
    assert(sunxi::SubmitTiles(&device, batch) == SUNXI_EP_UNSUPPORTED && !batchCalls);
    device.Priv.Capabilities |= SUNXI_NPU_CAP_TILE_BATCH;
    assert(sunxi::SupportsTileBatch(&device));
    batch.First.Conv.Width = batch.First.Conv.Height = 32;
    assert(sunxi::SubmitTiles(&device, batch) == -1 && !batchCalls);
    batch.First.Conv.Width = batch.First.Conv.Height = 8;
    response = Response::Valid;
    assert(!sunxi::SubmitTiles(&device, batch) && batch.First.Sequence == 240);
    response = Response::ShortWrite;
    assert(sunxi::SubmitTiles(&device, batch) == -3);
    response = Response::StaleSequence;
    assert(sunxi::SubmitTiles(&device, batch) == -3);
    response = Response::WrongEvent;
    assert(sunxi::SubmitTiles(&device, batch) == -3);
    response = Response::DeviceError;
    assert(sunxi::SubmitTiles(&device, batch) == -2);
    response = Response::PingFailed;
    assert(sunxi::SubmitTiles(&device, batch) == -2);
    response = Response::BadOutput;
    assert(sunxi::SubmitTiles(&device, batch) == -3 && batchCalls == 7);
    puts("PASS: tile-batch capability, size, sequence, short write, IRQ and transport errors");
    device.Priv.Capabilities |= SUNXI_NPU_CAP_COMPACT_TILES;
    batch.Count = 8;
    batch.First.Conv.FilterZero = 128;
    batch.First.Conv.ScaleBits = 0x3f800000u;
    batch.First.Output[0] = 0x5a;
    response = Response::StaleSequence;
    assert(sunxi::SubmitTiles(&device, batch) == -3 && !batch.First.Sequence);
    assert(batch.First.Output[0] == 0x5a);
    response = Response::ShortWrite;
    assert(sunxi::SubmitTiles(&device, batch) == -3 && !batch.First.BytesWritten);
    response = Response::WrongEvent;
    assert(sunxi::SubmitTiles(&device, batch) == -3);
    response = Response::PingFailed;
    assert(sunxi::SubmitTiles(&device, batch) == -2 && batchCalls == 11);
    response = Response::Valid;
    assert(!sunxi::SubmitTiles(&device, batch) && batch.First.Sequence == 501);
    assert(batch.First.Output[0] == 17 && batch.Extra[6].Output[35] == 24);
    uint8_t small[36] = {};
    uint32_t serial = 0;
    assert(SunxiNpuEpRunWide(&device, &batch.First.Conv, small, 35, &serial) == -1);
    assert(!serial && batchCalls == 12);
    assert(!SunxiNpuEpRunWide(&device, &batch.First.Conv, small, 36, &serial));
    assert(serial == 501 && small[35] == 17 && batchCalls == 13);
    puts("PASS: compact single/batched transfer, bounds, request ID and no replay");
    size_t count = 1;
    OrtEpFactory *factory = nullptr;
    assert(!CreateEpFactories("test", nullptr, nullptr, &factory, 1, &count));
    assert(count == 0 && !factory);
    puts("PASS: query, transport, device error, IRQ identity, ping-only, 108 outputs, malformed completions, hardware/CPU separation, NBG and ORT");
    return 0;
}

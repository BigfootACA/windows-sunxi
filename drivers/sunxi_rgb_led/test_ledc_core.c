/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ledc_core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const LEDC_PROFILE Example = {
    .PixelCount = 1024,
    .Order = LedcGrb,
    .ClockHz = {23760000, 24000000, 24240000},
    .ZeroHighNs = {300, 333, 380}, .ZeroLowNs = {850, 917, 980},
    .OneHighNs = {650, 708, 760}, .OneLowNs = {490, 542, 590},
    .ZeroCellNs = {1180, 1250, 1320}, .OneCellNs = {1180, 1250, 1320},
    .ResetNs = {300000, 303000, 325000},
    .HostGuardNs = 1000000,
};

static void TestTiming(void)
{
    LEDC_PROFILE profile = Example;
    LEDC_FRAME_PLAN plan;
    assert(LedcBuildPlan(&profile, &plan) == LedcOk);
    assert(plan.PixelCount == 1024 && plan.StorageBytes == 4096 && plan.Order == LedcGrb);
    assert(plan.ZeroHighTicks == 8 && plan.ZeroLowTicks == 22 &&
           plan.OneHighTicks == 17 && plan.OneLowTicks == 13 && plan.ResetTicks == 7272);
    const uint64_t scaled = (UINT64_C(1024) * 24u * 30u + 7272u) * 1000000000u;
    assert((plan.WireNs - 1) * profile.ClockHz.Minimum < scaled);
    assert(plan.WireNs * profile.ClockHz.Minimum >= scaled);
    assert(plan.DeadlineNs == plan.WireNs + profile.HostGuardNs);

    // Both cells have exactly one legal total under the full clock margin.
    profile.ZeroCellNs = profile.OneCellNs = (LEDC_RANGE){1275, 1291, 1305};
    assert(LedcBuildPlan(&profile, &plan) == LedcOk);
    assert(plan.ZeroHighTicks + plan.ZeroLowTicks == 31);
    assert(plan.OneHighTicks + plan.OneLowTicks == 31);

    profile.ZeroCellNs = (LEDC_RANGE){1450, 1500, 1600};
    assert(LedcBuildPlan(&profile, &plan) == LedcNoTiming && !plan.StorageBytes);
    profile = Example;
    profile.ZeroHighNs = (LEDC_RANGE){330, 333, 335};
    assert(LedcBuildPlan(&profile, &plan) == LedcNoTiming);
    profile = Example;
    profile.ResetNs = (LEDC_RANGE){1000000, 1000000, 1001000};
    assert(LedcBuildPlan(&profile, &plan) == LedcNoTiming);
    profile = Example;
    profile.HostGuardNs = UINT64_MAX;
    assert(LedcBuildPlan(&profile, &plan) == LedcOverflow && !plan.DeadlineNs);
    profile = Example;
    profile.PixelCount = LEDC_MAX_PIXELS + 1;
    assert(LedcBuildPlan(&profile, &plan) == LedcInvalid);
    profile = Example;
    profile.ClockHz.Maximum = profile.ClockHz.Minimum;
    assert(LedcBuildPlan(&profile, &plan) == LedcInvalid);
}

static void TestDistinctWaveforms(void)
{
    const LEDC_RANGE exactHigh = {329, 333, 338};
    const LEDC_RANGE exactLow = {907, 917, 927};
    LEDC_FRAME_PLAN plan;
    LEDC_PROFILE profile = Example;

    // One can change, so preserve the preferred Zero waveform.
    profile.ZeroHighNs = exactHigh;
    profile.ZeroLowNs = exactLow;
    profile.OneHighNs = Example.ZeroHighNs;
    profile.OneLowNs = Example.ZeroLowNs;
    assert(LedcBuildPlan(&profile, &plan) == LedcOk);
    assert(plan.ZeroHighTicks == 8 && plan.ZeroLowTicks == 22);
    assert(plan.OneHighTicks == 8 && plan.OneLowTicks == 21);

    // Now only Zero can change.
    profile.ZeroHighNs = Example.ZeroHighNs;
    profile.ZeroLowNs = Example.ZeroLowNs;
    profile.OneHighNs = exactHigh;
    profile.OneLowNs = exactLow;
    assert(LedcBuildPlan(&profile, &plan) == LedcOk);
    assert(plan.OneHighTicks == 8 && plan.OneLowTicks == 22);
    assert(plan.ZeroHighTicks == 8 && plan.ZeroLowTicks == 21);

    // A single shared waveform does not encode two bit values.
    profile.ZeroHighNs = exactHigh;
    profile.ZeroLowNs = exactLow;
    assert(LedcBuildPlan(&profile, &plan) == LedcNoTiming);
    assert(!plan.StorageBytes && !plan.DeadlineNs);
    LEDC_QUEUE queue = {0};
    assert(LedcInitQueue(&queue, 1, &profile) == LedcNoTiming);
    assert(!queue.Epoch && !queue.Plan.StorageBytes);
}

static void TestFrame(void)
{
    static const uint8_t expected[][3] = {
        {0x12,0x34,0x56}, {0x12,0x56,0x34}, {0x34,0x12,0x56},
        {0x34,0x56,0x12}, {0x56,0x12,0x34}, {0x56,0x34,0x12}
    };
    static const LEDC_PIXEL input[] = {{0x12,0x34,0x56}, {0xff,0x00,0x01}};
    static const LEDC_ORDER orders[] = {LedcRgb, LedcRbg, LedcGrb, LedcGbr, LedcBrg, LedcBgr};
    LEDC_PROFILE profile = Example;
    profile.PixelCount = 2;
    LEDC_FRAME_PLAN plan;
    uint32_t words[2] = {0, 0};
    for (size_t i = 0; i < sizeof(orders) / sizeof(orders[0]); ++i) {
        uint8_t wire[3];
        profile.Order = orders[i];
        assert(LedcBuildPlan(&profile, &plan) == LedcOk);
        assert(LedcPreviewWire(input[0], orders[i], wire) == LedcOk);
        assert(memcmp(wire, expected[i], sizeof(wire)) == 0);
        assert(LedcEncodeFrame(&plan, input, 2, words, 2) == LedcOk);
        assert(words[0] == 0x123456 && words[1] == 0xff0001);
    }
    assert(LedcEncodeFrame(&plan, input, 1, words, 2) == LedcInvalid);
    assert(LedcEncodeFrame(&plan, input, 2, words, 1) == LedcInvalid);
    union { LEDC_PIXEL Pixels[2]; uint32_t Words[2]; } overlapping;
    assert(LedcEncodeFrame(&plan, overlapping.Pixels, 2, overlapping.Words, 2) == LedcInvalid);

    profile.PixelCount = LEDC_FIFO_WORDS;
    assert(LedcBuildPlan(&profile, &plan) == LedcOk && plan.StorageBytes == 128);
    profile.PixelCount++;
    assert(LedcBuildPlan(&profile, &plan) == LedcOk && plan.StorageBytes == 132);
}

static void TestQueue(void)
{
    LEDC_QUEUE queue = {0};
    LEDC_COOKIE id, next, rejected;
    LEDC_WORK work;
    LEDC_COMPLETE done;
    LEDC_BUFFER_VIEW buffer = {10, 12, 8192, 4096, LedcDmaRetainedFrame};
    assert(LedcInitQueue(&queue, 10, &Example) == LedcOk);
    buffer.OffsetBytes = UINT64_MAX - 3u;
    buffer.CapacityBytes = UINT64_MAX;
    assert(LedcEnqueue(&queue, &buffer, &id) == LedcInvalid);
    buffer.OffsetBytes = 4095;
    buffer.CapacityBytes = 8192;
    assert(LedcEnqueue(&queue, &buffer, &id) == LedcInvalid);
    buffer.OffsetBytes = 4096;
    buffer.CapacityBytes--;
    assert(LedcEnqueue(&queue, &buffer, &id) == LedcInvalid);
    buffer.CapacityBytes++;
    buffer.OwnerEpoch++;
    assert(LedcEnqueue(&queue, &buffer, &id) == LedcInvalid);
    buffer.OwnerEpoch--;

    assert(LedcEnqueue(&queue, &buffer, &id) == LedcOk);
    assert(LedcEnqueue(&queue, &buffer, &rejected) == LedcBusy && !rejected.Ticket);
    assert(LedcRetire(&queue, id, LedcFrameLatched, &done) == LedcBusy && !done.BackingId);
    assert(LedcCancel(&queue, id, &done) == LedcOk && done.Termination == LedcCancelled);
    assert(done.BackingId == buffer.BackingId);
    assert(LedcCancel(&queue, id, &done) == LedcNotFound && !done.BackingId);

    assert(LedcEnqueue(&queue, &buffer, &next) == LedcOk && next.Ticket != id.Ticket);
    assert(LedcBegin(&queue, id, &work) == LedcNotFound);
    assert(LedcBegin(&queue, next, &work) == LedcOk && work.Buffer.BackingId == buffer.BackingId);
    assert(LedcRetire(&queue, next, LedcTransportDrained, &done) == LedcOk);
    assert(done.Termination == LedcFailed);

    assert(LedcEnqueue(&queue, &buffer, &next) == LedcOk);
    assert(LedcBegin(&queue, next, &work) == LedcOk);
    assert(LedcRetire(&queue, next, LedcFrameLatched, &done) == LedcOk);
    assert(done.Termination == LedcFinished);
    assert(LedcRetire(&queue, next, LedcFrameLatched, &done) == LedcNotFound);

    assert(LedcEnqueue(&queue, &buffer, &next) == LedcOk);
    assert(LedcBegin(&queue, next, &work) == LedcOk);
    assert(LedcClose(&queue, &done) == LedcPending && !done.BackingId);
    assert(LedcInitQueue(&queue, 11, &Example) == LedcBusy);
    assert(LedcEnqueue(&queue, &buffer, &rejected) == LedcClosed);
    assert(LedcRetire(&queue, next, LedcNoProof, &done) == LedcBusy && !done.BackingId);
    assert(queue.Buffer.BackingId == buffer.BackingId);
    id = next;
    id.Epoch++;
    assert(LedcRetire(&queue, id, LedcTransportDrained, &done) == LedcNotFound);
    assert(LedcRetire(&queue, next, LedcTransportDrained, &done) == LedcOk);
    assert(done.Termination == LedcCancelled && done.BackingId == buffer.BackingId);
    assert(LedcClose(&queue, &done) == LedcOk && !done.BackingId);
    assert(LedcInitQueue(&queue, 10, &Example) == LedcInvalid);
    assert(LedcInitQueue(&queue, 11, &Example) == LedcOk);
    assert(LedcEnqueue(&queue, &buffer, &id) == LedcInvalid);
    buffer.OwnerEpoch = 11;
    assert(LedcEnqueue(&queue, &buffer, &id) == LedcOk);
    assert(LedcBegin(&queue, next, &work) == LedcNotFound);
    assert(LedcClose(&queue, &done) == LedcOk && done.Termination == LedcCancelled);
}

int main(void)
{
    TestTiming();
    TestDistinctWaveforms();
    TestFrame();
    TestQueue();
    puts("PASS: LEDC clock windows, six colour orders, buffer bounds and drained retirement");
}

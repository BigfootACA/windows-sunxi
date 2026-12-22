/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ledc_core.h"
#include <string.h>

#define NANOSECONDS UINT64_C(1000000000)

typedef struct { uint32_t First, Target, Last; } LEDC_TICKS;

static uint64_t CeilDivide(uint64_t value, uint64_t divisor)
{
    return value / divisor + (value % divisor != 0);
}

static uint32_t Clamp(uint64_t value, uint32_t first, uint32_t last)
{
    if (value < first)
        return first;
    return value > last ? last : (uint32_t)value;
}

static int ValidRange(LEDC_RANGE range)
{
    return range.Minimum && range.Nominal >= range.Minimum && range.Maximum >= range.Nominal;
}

static LEDC_RESULT TickWindow(LEDC_RANGE nanos, LEDC_RANGE hz, uint32_t limit, LEDC_TICKS *ticks)
{
    if (!ValidRange(nanos))
        return LedcInvalid;
    uint64_t first = CeilDivide((uint64_t)nanos.Minimum * hz.Maximum, NANOSECONDS);
    uint64_t last = (uint64_t)nanos.Maximum * hz.Minimum / NANOSECONDS;
    if (last > limit)
        last = limit;
    if (first > last)
        return LedcNoTiming;

    uint64_t nominal = (uint64_t)nanos.Nominal * hz.Nominal;
    uint64_t target = nominal / NANOSECONDS + (nominal % NANOSECONDS >= NANOSECONDS / 2);
    ticks->First = (uint32_t)first;
    ticks->Last = (uint32_t)last;
    ticks->Target = Clamp(target, ticks->First, ticks->Last);
    return LedcOk;
}

static uint32_t Distance(uint32_t first, uint32_t second)
{
    return first > second ? first - second : second - first;
}

static LEDC_RESULT SolveCell(LEDC_RANGE highNs, LEDC_RANGE lowNs, LEDC_RANGE cellNs,
    LEDC_RANGE hz, uint32_t highLimit, uint32_t lowLimit, uint32_t excludedHigh,
    uint32_t excludedLow, uint32_t *highTicks, uint32_t *lowTicks)
{
    LEDC_TICKS high, low, cell;
    LEDC_RESULT result = TickWindow(highNs, hz, highLimit, &high);
    if (result != LedcOk)
        return result;
    result = TickWindow(lowNs, hz, lowLimit, &low);
    if (result != LedcOk)
        return result;
    result = TickWindow(cellNs, hz, highLimit + lowLimit, &cell);
    if (result != LedcOk)
        return result;

    uint32_t best = UINT32_MAX;
    for (uint32_t h = high.First; h <= high.Last && h < cell.Last; ++h) {
        uint32_t first = low.First, last = low.Last;
        if (cell.First > h && cell.First - h > first)
            first = cell.First - h;
        if (cell.Last - h < last)
            last = cell.Last - h;
        if (first > last)
            continue;

        // For this high pulse both targets constrain the low pulse.
        uint32_t cellTarget = cell.Target > h ? cell.Target - h : 0;
        uint32_t l = Clamp(cellTarget, first, last);
        if (h == excludedHigh && l == excludedLow) {
            if (first == last)
                continue;
            // The adjacent tick toward the low target minimizes the remaining score.
            if (l > first && (l == last || low.Target <= l))
                --l;
            else
                ++l;
        }
        uint32_t score = Distance(h, high.Target) + Distance(l, low.Target) +
            Distance(h + l, cell.Target);
        if (score < best) {
            best = score;
            *highTicks = h;
            *lowTicks = l;
        }
    }
    return best == UINT32_MAX ? LedcNoTiming : LedcOk;
}

static int ValidPlan(const LEDC_FRAME_PLAN *plan)
{
    return plan->PixelCount && plan->PixelCount <= LEDC_MAX_PIXELS &&
        plan->StorageBytes == plan->PixelCount * sizeof(uint32_t);
}

LEDC_RESULT LedcBuildPlan(const LEDC_PROFILE *profile, LEDC_FRAME_PLAN *plan)
{
    LEDC_FRAME_PLAN frame = {0};
    memset(plan, 0, sizeof(*plan));
    if (!profile || !profile->PixelCount || profile->PixelCount > LEDC_MAX_PIXELS ||
        (unsigned)profile->Order > LedcBgr || !ValidRange(profile->ClockHz))
        return LedcInvalid;

    LEDC_RESULT result = SolveCell(profile->ZeroHighNs, profile->ZeroLowNs,
        profile->ZeroCellNs, profile->ClockHz, 32, 64, 0, 0,
        &frame.ZeroHighTicks, &frame.ZeroLowTicks);
    if (result != LedcOk)
        return result;
    result = SolveCell(profile->OneHighNs, profile->OneLowNs,
        profile->OneCellNs, profile->ClockHz, 64, 32, 0, 0,
        &frame.OneHighTicks, &frame.OneLowTicks);
    if (result != LedcOk)
        return result;

    if (frame.ZeroHighTicks == frame.OneHighTicks && frame.ZeroLowTicks == frame.OneLowTicks) {
        // Keep Zero's preferred waveform if One has another legal waveform.
        result = SolveCell(profile->OneHighNs, profile->OneLowNs, profile->OneCellNs,
            profile->ClockHz, 64, 32, frame.ZeroHighTicks, frame.ZeroLowTicks,
            &frame.OneHighTicks, &frame.OneLowTicks);
        if (result == LedcNoTiming) {
            result = SolveCell(profile->ZeroHighNs, profile->ZeroLowNs, profile->ZeroCellNs,
                profile->ClockHz, 32, 64, frame.OneHighTicks, frame.OneLowTicks,
                &frame.ZeroHighTicks, &frame.ZeroLowTicks);
        }
        if (result != LedcOk)
            return result;
    }

    LEDC_TICKS reset;
    result = TickWindow(profile->ResetNs, profile->ClockHz, 8192, &reset);
    if (result != LedcOk)
        return result;

    frame.PixelCount = profile->PixelCount;
    frame.Order = profile->Order;
    frame.ResetTicks = reset.Target;
    frame.StorageBytes = frame.PixelCount * (uint32_t)sizeof(uint32_t);
    uint32_t zero = frame.ZeroHighTicks + frame.ZeroLowTicks;
    uint32_t one = frame.OneHighTicks + frame.OneLowTicks;
    uint64_t ticks = (uint64_t)frame.PixelCount * 24u * (zero > one ? zero : one) + frame.ResetTicks;
    frame.WireNs = CeilDivide(ticks * NANOSECONDS, profile->ClockHz.Minimum);
    if (profile->HostGuardNs > UINT64_MAX - frame.WireNs)
        return LedcOverflow;
    frame.DeadlineNs = frame.WireNs + profile->HostGuardNs;
    *plan = frame;
    return LedcOk;
}

LEDC_RESULT LedcPreviewWire(LEDC_PIXEL pixel, LEDC_ORDER order, uint8_t bytes[3])
{
    static const uint8_t permutation[][3] = {
        {0,1,2}, {0,2,1}, {1,0,2}, {1,2,0}, {2,0,1}, {2,1,0}
    };
    if ((unsigned)order > LedcBgr)
        return LedcInvalid;
    const uint8_t channels[] = {pixel.Red, pixel.Green, pixel.Blue};
    for (unsigned i = 0; i < 3; ++i)
        bytes[i] = channels[permutation[order][i]];
    return LedcOk;
}

LEDC_RESULT LedcEncodeFrame(const LEDC_FRAME_PLAN *plan, const LEDC_PIXEL *pixels,
    size_t count, uint32_t *words, size_t wordCapacity)
{
    if (!plan || !ValidPlan(plan) || count != plan->PixelCount || wordCapacity < count ||
        !pixels || !words || (uintptr_t)words % sizeof(*words))
        return LedcInvalid;
    uintptr_t source = (uintptr_t)pixels, destination = (uintptr_t)words;
    if (source <= destination ? destination - source < count * sizeof(*pixels) :
        source - destination < plan->StorageBytes)
        return LedcInvalid;
    for (size_t i = 0; i < count; ++i) {
        const LEDC_PIXEL pixel = pixels[i];
        words[i] = ((uint32_t)pixel.Red << 16) | ((uint32_t)pixel.Green << 8) | pixel.Blue;
    }
    return LedcOk;
}

LEDC_RESULT LedcValidateView(const LEDC_FRAME_PLAN *plan, uint64_t epoch,
    const LEDC_BUFFER_VIEW *buffer)
{
    if (!plan || !ValidPlan(plan) || !buffer || !epoch || buffer->OwnerEpoch != epoch ||
        !buffer->BackingId || (buffer->Storage != LedcCpuFrame && buffer->Storage != LedcDmaRetainedFrame) ||
        buffer->OffsetBytes % sizeof(uint32_t) || buffer->OffsetBytes > buffer->CapacityBytes ||
        plan->StorageBytes > buffer->CapacityBytes - buffer->OffsetBytes)
        return LedcInvalid;
    return LedcOk;
}

LEDC_RESULT LedcInitQueue(LEDC_QUEUE *queue, uint64_t epoch, const LEDC_PROFILE *profile)
{
    if (!epoch || epoch == queue->Epoch)
        return LedcInvalid;
    if (queue->State != LedcIdle || (queue->Epoch && !queue->Closed))
        return LedcBusy;
    LEDC_FRAME_PLAN plan;
    LEDC_RESULT result = LedcBuildPlan(profile, &plan);
    if (result != LedcOk)
        return result;
    memset(queue, 0, sizeof(*queue));
    queue->Epoch = epoch;
    queue->Plan = plan;
    return LedcOk;
}

static int IsCurrent(const LEDC_QUEUE *queue, LEDC_COOKIE cookie)
{
    return queue->State != LedcIdle && cookie.Epoch == queue->Epoch &&
        cookie.Ticket && cookie.Ticket == queue->LastTicket;
}

LEDC_RESULT LedcEnqueue(LEDC_QUEUE *queue, const LEDC_BUFFER_VIEW *buffer, LEDC_COOKIE *cookie)
{
    *cookie = (LEDC_COOKIE){0};
    if (!queue->Epoch || queue->Closed)
        return LedcClosed;
    if (queue->State != LedcIdle)
        return LedcBusy;
    LEDC_RESULT result = LedcValidateView(&queue->Plan, queue->Epoch, buffer);
    if (result != LedcOk)
        return result;
    if (queue->LastTicket == UINT64_MAX)
        return LedcOverflow;
    queue->Buffer = *buffer;
    queue->State = LedcQueued;
    *cookie = (LEDC_COOKIE){queue->Epoch, ++queue->LastTicket};
    return LedcOk;
}

LEDC_RESULT LedcBegin(LEDC_QUEUE *queue, LEDC_COOKIE cookie, LEDC_WORK *work)
{
    memset(work, 0, sizeof(*work));
    if (!IsCurrent(queue, cookie))
        return LedcNotFound;
    if (queue->Closed)
        return LedcClosed;
    if (queue->State != LedcQueued)
        return LedcBusy;
    queue->State = LedcSubmitted;
    *work = (LEDC_WORK){cookie, queue->Plan, queue->Buffer};
    return LedcOk;
}

static void CompleteFrame(LEDC_QUEUE *queue, LEDC_TERMINATION status, LEDC_COMPLETE *complete)
{
    *complete = (LEDC_COMPLETE){{queue->Epoch, queue->LastTicket}, queue->Buffer.BackingId, status};
    memset(&queue->Buffer, 0, sizeof(queue->Buffer));
    queue->State = LedcIdle;
}

LEDC_RESULT LedcCancel(LEDC_QUEUE *queue, LEDC_COOKIE cookie, LEDC_COMPLETE *complete)
{
    memset(complete, 0, sizeof(*complete));
    if (!IsCurrent(queue, cookie))
        return LedcNotFound;
    if (queue->State == LedcQueued) {
        CompleteFrame(queue, LedcCancelled, complete);
        return LedcOk;
    }
    queue->State = LedcCancelling;
    return LedcPending;
}

LEDC_RESULT LedcClose(LEDC_QUEUE *queue, LEDC_COMPLETE *complete)
{
    queue->Closed = 1;
    memset(complete, 0, sizeof(*complete));
    if (queue->State == LedcIdle)
        return LedcOk;
    return LedcCancel(queue, (LEDC_COOKIE){queue->Epoch, queue->LastTicket}, complete);
}

LEDC_RESULT LedcRetire(LEDC_QUEUE *queue, LEDC_COOKIE cookie, LEDC_PROOF proof,
    LEDC_COMPLETE *complete)
{
    memset(complete, 0, sizeof(*complete));
    if (!IsCurrent(queue, cookie))
        return LedcNotFound;
    if (queue->State == LedcQueued || (proof != LedcTransportDrained && proof != LedcFrameLatched))
        return LedcBusy;

    LEDC_TERMINATION status = LedcFailed;
    if (queue->State == LedcCancelling)
        status = LedcCancelled;
    else if (proof == LedcFrameLatched)
        status = LedcFinished;
    CompleteFrame(queue, status, complete);
    return LedcOk;
}

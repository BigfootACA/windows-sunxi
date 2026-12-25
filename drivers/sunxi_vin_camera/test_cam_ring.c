/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of cam_ring.c with a model of the writer: F0_BUFA is latched at VS (TRM p.1051),
 * the frame is written into the latched slot until FD. The model fails if the writer ever
 * writes the slot DEQUEUE/AcquireFrame is holding. The same model runs the previous scheme
 * (2 slots, register flipped at FD) to show the overrun it had. Build:
 *   gcc -std=c11 -Wall -Wextra -Werror -I. -fsanitize=address,undefined test_cam_ring.c cam_ring.c
 */
#include <stdio.h>
#include <string.h>
#include "cam_ring.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static uint32_t rng = 12345u;
static uint32_t Rand(uint32_t n) { rng = rng * 1103515245u + 12345u; return (rng >> 16) % n; }

/*
 * One run: frames of 8 "lines"; the consumer takes a ready frame at a random line and
 * holds it for copyLines lines. lateIsr: the VS of some frames is serviced only together
 * with the next FD (ISR latency), FD processed first as the driver does.
 * Returns the number of lines written into the slot being held by CPU.
 */
static uint32_t RunNew(uint32_t slots, uint32_t frames, uint32_t copyLines, int lateIsr,
                       uint32_t *delivered, uint32_t *droppedOut)
{
    CAM_RING r;
    uint32_t reg, latched = CAM_RING_NONE, overrun = 0u, cpuLeft = 0u, cpuSlot = CAM_RING_NONE, lastSeq = 0u;
    int pendingVs = 0;
    CHECK(CamRingInit(&r, slots));
    reg = r.Prog;
    *delivered = 0u;
    for (uint32_t f = 0u; f < frames; ++f) {
        /* VS: hardware latches the register. */
        latched = reg;
        if (lateIsr && Rand(4u) == 0u) {
            pendingVs = 1;
        } else {
            bool changed = false;
            reg = CamRingOnVsync(&r, &changed);
        }
        for (uint32_t line = 0u; line < 8u; ++line) {
            if (cpuSlot == CAM_RING_NONE && Rand(3u) == 0u) {
                uint32_t s, seq;
                if (CamRingTake(&r, &s, &seq)) {
                    CHECK(seq > lastSeq);
                    lastSeq = seq;
                    cpuSlot = s; cpuLeft = copyLines; ++*delivered;
                }
            }
            if (cpuSlot != CAM_RING_NONE && latched == cpuSlot) ++overrun;   /* writer hits borrowed slot */
            if (cpuSlot != CAM_RING_NONE && --cpuLeft == 0u) {
                CHECK(CamRingReleaseCpu(&r, cpuSlot));
                CHECK(!CamRingReleaseCpu(&r, cpuSlot)); /* idempotent double release */
                cpuSlot = CAM_RING_NONE;
            }
        }
        /* FD (and a late VS serviced with it: FD first). */
        (void)CamRingOnFrameDone(&r);
        if (pendingVs) {
            bool changed = false;
            reg = CamRingOnVsync(&r, &changed);
            pendingVs = 0;
        }
    }
    if (droppedOut) *droppedOut = r.Dropped;
    return overrun;
}

/* The previous driver: 2 slots, at FD the finished slot is Ready and the register flips. */
static uint32_t RunOld(uint32_t frames, uint32_t copyLines)
{
    uint32_t reg = 0u, latched, active = 0u, ready = CAM_RING_NONE, cpuSlot = CAM_RING_NONE, cpuLeft = 0u, overrun = 0u;
    for (uint32_t f = 0u; f < frames; ++f) {
        latched = reg;
        for (uint32_t line = 0u; line < 8u; ++line) {
            if (cpuSlot == CAM_RING_NONE && ready != CAM_RING_NONE && Rand(3u) == 0u) {
                cpuSlot = ready; ready = CAM_RING_NONE; cpuLeft = copyLines;
            }
            if (cpuSlot != CAM_RING_NONE && latched == cpuSlot) ++overrun;
            if (cpuSlot != CAM_RING_NONE && --cpuLeft == 0u) cpuSlot = CAM_RING_NONE;
        }
        ready = active;
        active ^= 1u;
        reg = active;
    }
    return overrun;
}

int main(void)
{
    uint32_t got = 0u, drops3 = 0u, drops4 = 0u;

    /* Step by step: 3 slots, a slow consumer. */
    {
        CAM_RING r;
        bool ch = false;
        uint32_t s = 99u, seq = 0u;
        CHECK(CamRingInit(&r, 3u) && r.Prog == 0u);
        CHECK(!CamRingOnFrameDone(&r));                         /* FD before any VS: nothing */
        CHECK(CamRingOnVsync(&r, &ch) == 1u && ch && r.Write == 0u);
        CHECK(!CamRingTake(&r, &s, &seq));
        CHECK(CamRingOnFrameDone(&r) && r.Ready == 0u);
        CHECK(CamRingTake(&r, &s, &seq) && s == 0u && seq == 1u && r.Cpu == 0u);
        CHECK(CamRingOnVsync(&r, &ch) == 2u && r.Write == 1u);  /* not 0: it is being copied */
        CHECK(CamRingOnFrameDone(&r) && r.Ready == 1u);
        CHECK(CamRingOnVsync(&r, &ch) == 1u && r.Write == 2u);  /* 0 copied, 2 written: frame 2 (slot 1) dropped */
        CHECK(r.Ready == CAM_RING_NONE && r.Dropped == 1u);
        CHECK(!CamRingTake(&r, &s, &seq));                      /* a slot is still out */
        CamRingRelease(&r, 0u);
        CHECK(CamRingOnFrameDone(&r) && r.Ready == 2u);
        CHECK(CamRingTake(&r, &s, &seq) && s == 2u && seq == 3u);
        CamRingRelease(&r, 2u);
        CHECK(CamRingOnVsync(&r, &ch) == 2u && r.Write == 1u);  /* free slot 2 preferred over nothing */
        CHECK(!CamRingInit(&r, 0u) && !CamRingInit(&r, CAM_RING_MAX_SLOTS + 1u));
    }

    /* Step by step: 4-slot zero-copy borrow keeps Ready alive across VS (0 drops!). */
    {
        CAM_RING r;
        bool ch = false;
        uint32_t s = 99u, seq = 0u;
        CHECK(CamRingInit(&r, 4u) && r.Prog == 0u);
        CHECK(CamRingOnVsync(&r, &ch) == 1u && ch && r.Write == 0u);
        CHECK(CamRingOnFrameDone(&r) && r.Ready == 0u);
        /* Borrow slot 0 for zero-copy ISP processing. */
        CHECK(CamRingTake(&r, &s, &seq) && s == 0u && seq == 1u && r.Cpu == 0u);
        /* Frame 2 starts into slot 1, programs slot 2. */
        CHECK(CamRingOnVsync(&r, &ch) == 2u && r.Write == 1u);
        CHECK(CamRingOnFrameDone(&r) && r.Ready == 1u);
        /* Frame 3 starts into slot 2 while slot 0 is STILL borrowed and slot 1 is Ready:
         * with 4 slots, slot 3 is free -> slot 1 is NOT dropped! */
        CHECK(CamRingOnVsync(&r, &ch) == 3u && r.Write == 2u);
        CHECK(r.Ready == 1u && r.Dropped == 0u);
        /* Idempotency and invalid-slot release checks. */
        CHECK(!CamRingReleaseCpu(&r, 1u));                      /* wrong slot */
        CHECK(!CamRingReleaseCpu(&r, 4u));                      /* out-of-range */
        CHECK(!CamRingReleaseCpu(&r, CAM_RING_NONE));
        CHECK(r.Cpu == 0u);
        CHECK(CamRingReleaseCpu(&r, 0u) && r.Cpu == CAM_RING_NONE);
        CHECK(!CamRingReleaseCpu(&r, 0u));                      /* second release is a no-op */
        /* Immediately acquire frame 2 (slot 1) with zero drops! */
        CHECK(CamRingTake(&r, &s, &seq) && s == 1u && seq == 2u);
        /* Concurrent StopStream simulation: ring re-init while slot 1 was out, then late release. */
        CHECK(CamRingInit(&r, 1u));
        CHECK(!CamRingReleaseCpu(&r, 1u));
        CHECK(r.Cpu == CAM_RING_NONE);
    }

    /* Fewer than 3 slots: a frame latched again is never handed out. */
    {
        CAM_RING r;
        bool ch = false;
        uint32_t s, seq;
        CHECK(CamRingInit(&r, 1u));
        CHECK(CamRingOnVsync(&r, &ch) == 0u && !ch);
        CHECK(CamRingOnFrameDone(&r));
        CHECK(!CamRingTake(&r, &s, &seq));                      /* slot 0 is Prog again */
    }

    /* Randomised: never an overrun with 3 or 4 slots, also with late ISRs and slow copies. */
    for (uint32_t copy = 1u; copy <= 20u; ++copy) {
        CHECK(RunNew(3u, 2000u, copy, 0, &got, &drops3) == 0u);
        CHECK(got > 0u);
        CHECK(RunNew(3u, 2000u, copy, 1, &got, &drops3) == 0u);
        CHECK(RunNew(4u, 2000u, copy, 1, &got, &drops4) == 0u);
        CHECK(got > 0u);
    }
    /* A consumer holding each slot for ~7/8 of a frame drops fewer frames on 4 slots than 3. */
    rng = 77777u;
    CHECK(RunNew(3u, 4000u, 7u, 0, &got, &drops3) == 0u);
    rng = 77777u;
    CHECK(RunNew(4u, 4000u, 7u, 0, &got, &drops4) == 0u);
    CHECK(drops4 < drops3);
    /* A consumer faster than the frame rate gets frames continuously. */
    CHECK(RunNew(4u, 1000u, 4u, 0, &got, &drops4) == 0u && got > 500u);

    {
        uint32_t oldOverrun = RunOld(2000u, 6u);
        printf("previous 2-slot scheme: %u lines written into the slot being copied (copy = 6/8 frame)\n", oldOverrun);
        CHECK(oldOverrun > 0u);                                 /* the bug this ring removes */
    }

    if (failures) {
        printf("test_cam_ring FAIL (%d)\n", failures);
        return 1;
    }
    printf("test_cam_ring PASS\n");
    return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "vin_hw.h"     /* uint32_t / bool for kernel and host builds */

/*
 * Frame slot bookkeeping of a streaming VIN DMA (PLAN.md, "Frame ring").
 *
 * The writer latches F0/F1_BUFA at vsync for the frame that starts (TRM p.1051, VS_INT_EN:
 * "at this time load the buffer address for the coming frame"), so an address written after
 * a VS takes effect one frame later. A slot therefore moves:
 *   Prog (in the address registers) -VS-> Write (being written) -FD-> Ready -Take-> Cpu
 *   -Release-> free.
 * At each VS the next slot is chosen among the slots that are neither Write nor Cpu,
 * preferring a free one over the Ready one, so the DMA never writes the slot being read
 * by the CPU (with 3 slots there is always one; with 4 slots a Ready frame can stay intact
 * while a previous slot is borrowed for zero-copy ISP processing). A Ready frame that has
 * to be reused is dropped at that VS, before it can be taken.
 *
 * Not thread safe: the driver calls everything under the interrupt spin lock.
 */

#define CAM_RING_MAX_SLOTS  4u
#define CAM_RING_NONE       0xFFFFFFFFu

typedef struct {
    uint32_t Slots;
    uint32_t Prog;          /* slot in the address registers, latched at the next VS */
    uint32_t Write;         /* slot latched at the last VS, NONE before the first one */
    uint32_t Ready;         /* newest finished frame not taken yet, or NONE */
    uint32_t Cpu;           /* slot borrowed by CPU / DEQUEUE, or NONE */
    uint32_t Sequence;      /* frames finished */
    uint32_t ReadySequence; /* Sequence of the Ready frame */
    uint32_t Dropped;       /* finished frames reused before anyone took them */
} CAM_RING;

/* slots 1..CAM_RING_MAX_SLOTS; slot 0 is the first Prog (program it before starting). */
bool CamRingInit(CAM_RING *r, uint32_t slots);
/* VS. Returns the slot to put in the address registers now; *changed: it differs from before. */
uint32_t CamRingOnVsync(CAM_RING *r, bool *changed);
/* FD. true when the frame of Write became Ready (false without a VS seen first). */
bool CamRingOnFrameDone(CAM_RING *r);
/* DEQUEUE / AcquireFrame: takes the Ready frame (it becomes Cpu). false if none or a slot is still out. */
bool CamRingTake(CAM_RING *r, uint32_t *slot, uint32_t *sequence);
/* Release borrowed Cpu slot (idempotent; returns true if slot was Cpu and is now freed). */
bool CamRingReleaseCpu(CAM_RING *r, uint32_t slot);
/* Legacy void wrapper around CamRingReleaseCpu. */
void CamRingRelease(CAM_RING *r, uint32_t slot);

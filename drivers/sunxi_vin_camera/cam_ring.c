/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cam_ring.h"

bool CamRingInit(CAM_RING *r, uint32_t slots)
{
    if (!r || slots == 0u || slots > CAM_RING_MAX_SLOTS) return false;
    r->Slots = slots;
    r->Prog = 0u;
    r->Write = CAM_RING_NONE;
    r->Ready = CAM_RING_NONE;
    r->Cpu = CAM_RING_NONE;
    r->Sequence = 0u;
    r->ReadySequence = 0u;
    r->Dropped = 0u;
    return true;
}

uint32_t CamRingOnVsync(CAM_RING *r, bool *changed)
{
    uint32_t next = CAM_RING_NONE;
    if (changed) *changed = false;
    if (!r || r->Slots == 0u) return 0u;

    /* The frame that starts now is written to what the registers held. */
    r->Write = r->Prog;

    /* A free slot (not written, not copied, not holding the Ready frame), round robin. */
    for (uint32_t i = 1u; i <= r->Slots && next == CAM_RING_NONE; ++i) {
        const uint32_t s = (r->Write + i) % r->Slots;
        if (s != r->Write && s != r->Cpu && s != r->Ready) next = s;
    }
    /* Else the Ready frame's slot: that frame is dropped now, before anyone can take it. */
    if (next == CAM_RING_NONE && r->Ready != CAM_RING_NONE && r->Ready != r->Write && r->Ready != r->Cpu) {
        next = r->Ready;
        r->Ready = CAM_RING_NONE;
        r->Dropped++;
    }
    /* Else (fewer than 3 slots) the next frame goes where this one goes. */
    if (next == CAM_RING_NONE) next = r->Write;

    if (changed) *changed = (next != r->Prog);
    r->Prog = next;
    return next;
}

bool CamRingOnFrameDone(CAM_RING *r)
{
    if (!r || r->Write == CAM_RING_NONE) return false;
    if (r->Ready != CAM_RING_NONE) r->Dropped++;    /* replaced by a newer frame, untaken */
    r->Ready = r->Write;
    r->Write = CAM_RING_NONE;                       /* one FD per VS */
    r->Sequence++;
    r->ReadySequence = r->Sequence;
    return true;
}

bool CamRingTake(CAM_RING *r, uint32_t *slot, uint32_t *sequence)
{
    if (!r || !slot || r->Ready == CAM_RING_NONE || r->Cpu != CAM_RING_NONE) return false;
    /* Latched again at the next VS (only possible with fewer than 3 slots): not safe to copy. */
    if (r->Ready == r->Prog) return false;
    r->Cpu = r->Ready;
    r->Ready = CAM_RING_NONE;
    *slot = r->Cpu;
    if (sequence) *sequence = r->ReadySequence;
    return true;
}

bool CamRingReleaseCpu(CAM_RING *r, uint32_t slot)
{
    if (!r || slot == CAM_RING_NONE || slot >= r->Slots || slot != r->Cpu) return false;
    r->Cpu = CAM_RING_NONE;
    return true;
}

void CamRingRelease(CAM_RING *r, uint32_t slot)
{
    (void)CamRingReleaseCpu(r, slot);
}

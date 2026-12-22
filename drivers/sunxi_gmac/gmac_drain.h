/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

typedef enum {
    GmacPaused,
    GmacRunning,
    GmacDraining
} GMAC_PHASE;

typedef enum {
    GmacPauseIdle,
    GmacPauseInCallback,
    GmacPausePending
} GMAC_PAUSE_STATE;

// Protected by the adapter's packet lock, including calls from Return and DPC.
// Sends counts accepted NBLs through the end of their completion call.
// Receives counts copies offered to NDIS through MiniportReturnNetBufferLists.
// Upcalls also protects against synchronous Return reentering an indication.
// DmaSafe governs freeing Common DMA storage. It does not govern completion
// of an NBL because the MAC can access only the private bounce storage.
typedef struct {
    GMAC_PHASE Phase;
    unsigned Sends;
    unsigned Receives;
    unsigned Upcalls;
    GMAC_BOOL DmaSafe;
    GMAC_PAUSE_STATE Pause;
    GMAC_BOOL WantRunning;
    GMAC_U64 Epoch;
} GMAC_DRAIN;

static inline GMAC_U64 GmacRunIntent(GMAC_DRAIN *state, GMAC_BOOL running)
{
    if (state->Epoch != ~(GMAC_U64)0) ++state->Epoch;
    state->WantRunning = running && state->Epoch != ~(GMAC_U64)0;
    return state->Epoch;
}

static inline GMAC_BOOL GmacRunAllowed(const GMAC_DRAIN *state, GMAC_U64 epoch)
{
    return state->WantRunning && state->Epoch == epoch;
}

static inline void GmacDrainBegin(GMAC_DRAIN *state)
{
    state->Phase = GmacDraining;
    state->DmaSafe = 0;
}

static inline GMAC_BOOL GmacDrainReady(const GMAC_DRAIN *state)
{
    return state->Phase == GmacDraining &&
        !state->Sends && !state->Receives && !state->Upcalls;
}

static inline void GmacOpenPause(GMAC_DRAIN *state)
{
    state->Pause = GmacPauseInCallback;
    (void)GmacRunIntent(state, 0);
}

// Called only by MiniportPause, under the lock, at its final return decision.
// Drains that occur inline have no right to call NdisMPauseComplete.
static inline GMAC_BOOL GmacClosePauseCallback(GMAC_DRAIN *state, GMAC_BOOL resetQueued)
{
    if (!resetQueued && GmacDrainReady(state)) {
        state->Phase = GmacPaused;
        state->Pause = GmacPauseIdle;
        return 1;
    }
    state->Pause = GmacPausePending;
    return 0;
}

static inline void GmacSetPausedWithoutRequest(GMAC_DRAIN *state)
{
    if (state->Pause == GmacPauseIdle) state->Phase = GmacPaused;
}

static inline GMAC_BOOL GmacDrainClaimPause(GMAC_DRAIN *state)
{
    if (state->Pause != GmacPausePending || !GmacDrainReady(state)) return 0;
    state->Pause = GmacPauseIdle;
    state->Phase = GmacPaused;
    return 1;
}

static inline GMAC_BOOL GmacDrainCanRelease(const GMAC_DRAIN *state)
{
    return state->Phase == GmacPaused && state->Pause == GmacPauseIdle &&
        !state->Sends && !state->Receives && !state->Upcalls;
}

static inline GMAC_BOOL GmacDrainCanFreeDma(const GMAC_DRAIN *state)
{
    return GmacDrainCanRelease(state) && state->DmaSafe;
}

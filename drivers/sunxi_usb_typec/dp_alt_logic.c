/* SPDX-License-Identifier: MIT */
/*
 * Portable USB-C DisplayPort Alternate Mode state machine and callback slot
 * registry.
 */
#include "dp_alt_logic.h"

static void DpAltSetSafeState(DPALT_LOGIC_STATE *st)
{
    st->Orientation = DpAltOrientationNone;
    st->PinAssignment = DpAltPinNone;
    st->HpdHigh = 0u;
    st->HpdIrq = 0u;
    st->MultiFunction = 0u;
}

static int DpAltStateEqual(const DPALT_LOGIC_STATE *a, const DPALT_LOGIC_STATE *b)
{
    return (a->Orientation == b->Orientation &&
            a->PinAssignment == b->PinAssignment &&
            a->HpdHigh == b->HpdHigh &&
            a->HpdIrq == b->HpdIrq &&
            a->MultiFunction == b->MultiFunction) ? 1 : 0;
}

static int DpAltIsSafeState(const DPALT_LOGIC_STATE *st)
{
    return (st->Orientation == DpAltOrientationNone &&
            st->PinAssignment == DpAltPinNone &&
            st->HpdHigh == 0u &&
            st->HpdIrq == 0u &&
            st->MultiFunction == 0u) ? 1 : 0;
}

static DPALT_ORIENTATION DpAltOrientationForCc(TYPEC_U8 cc2)
{
    return cc2 ? DpAltOrientationReverse : DpAltOrientationNormal;
}

int DpAltSmIsMultiFunction(DPALT_PIN pin)
{
    return (pin == DpAltPinD || pin == DpAltPinF) ? 1 : 0;
}

void DpAltSmInit(DPALT_STATE_MACHINE *sm)
{
    if (!sm) {
        return;
    }
    DpAltSetSafeState(&sm->State);
    sm->Cc2 = 0u;
    sm->Entered = 0u;
}

int DpAltSmSetPlugOrientation(DPALT_STATE_MACHINE *sm, int cc2)
{
    TYPEC_U8 nextCc2;

    if (!sm) {
        return 0;
    }

    nextCc2 = cc2 ? 1u : 0u;
    if (sm->Cc2 != nextCc2) {
        sm->Cc2 = nextCc2;
        if (sm->Entered) {
            DPALT_ORIENTATION nextOrient = DpAltOrientationForCc(sm->Cc2);
            if (sm->State.Orientation != nextOrient) {
                sm->State.Orientation = nextOrient;
                return 1;
            }
        }
    }
    return 0;
}

int DpAltSmAltModeEntered(DPALT_STATE_MACHINE *sm, TYPEC_U16 svid)
{
    DPALT_LOGIC_STATE prev;
    TYPEC_U8 wasEntered;

    if (!sm || svid != DPALT_SVID_DISPLAYPORT) {
        return 0;
    }
    if (sm->Entered) {
        return 0;
    }

    prev = sm->State;
    wasEntered = sm->Entered;

    /* Lanes stay in the safe state until DP Configure names a pin assignment. */
    DpAltSetSafeState(&sm->State);
    sm->Entered = 1u;
    sm->State.Orientation = DpAltOrientationForCc(sm->Cc2);

    return (!wasEntered || !DpAltStateEqual(&prev, &sm->State)) ? 1 : 0;
}

int DpAltSmAltModeExited(DPALT_STATE_MACHINE *sm, TYPEC_U16 svid)
{
    int hadActiveState;

    if (!sm || svid != DPALT_SVID_DISPLAYPORT) {
        return 0;
    }

    hadActiveState = (sm->Entered != 0u || !DpAltIsSafeState(&sm->State)) ? 1 : 0;
    sm->Entered = 0u;
    DpAltSetSafeState(&sm->State);
    return hadActiveState;
}

int DpAltSmDisplayPortConfigured(DPALT_STATE_MACHINE *sm, DPALT_PIN pin)
{
    DPALT_LOGIC_STATE prev;
    TYPEC_U8 wasEntered;

    if (!sm) {
        return 0;
    }

    prev = sm->State;
    wasEntered = sm->Entered;

    sm->Entered = 1u;
    sm->State.Orientation = DpAltOrientationForCc(sm->Cc2);
    sm->State.PinAssignment = pin;
    sm->State.MultiFunction = (TYPEC_U8)DpAltSmIsMultiFunction(pin);
    sm->State.HpdIrq = 0u;

    return (!wasEntered || !DpAltStateEqual(&prev, &sm->State)) ? 1 : 0;
}

int DpAltSmHpdStatusChanged(DPALT_STATE_MACHINE *sm, int hpdHigh)
{
    TYPEC_U8 nextHigh;

    if (!sm) {
        return 0;
    }

    nextHigh = hpdHigh ? 1u : 0u;
    if (sm->State.HpdHigh != nextHigh) {
        sm->State.HpdHigh = nextHigh;
        sm->State.HpdIrq = 0u;
        return 1;
    }
    return 0;
}

int DpAltSmDisplayOutStatusChanged(DPALT_STATE_MACHINE *sm, int displayOutOn, DPALT_PIN pin)
{
    DPALT_LOGIC_STATE prev;
    TYPEC_U8 wasEntered;

    if (!sm) {
        return 0;
    }

    prev = sm->State;
    wasEntered = sm->Entered;

    if (displayOutOn) {
        sm->Entered = 1u;
        sm->State.Orientation = DpAltOrientationForCc(sm->Cc2);
        sm->State.PinAssignment = pin;
        sm->State.MultiFunction = (TYPEC_U8)DpAltSmIsMultiFunction(pin);
        sm->State.HpdIrq = 0u;
    } else {
        sm->State.PinAssignment = DpAltPinNone;
        sm->State.MultiFunction = 0u;
        sm->State.HpdHigh = 0u;
        sm->State.HpdIrq = 0u;
    }

    return ((displayOutOn && !wasEntered) || !DpAltStateEqual(&prev, &sm->State)) ? 1 : 0;
}

int DpAltSmReset(DPALT_STATE_MACHINE *sm)
{
    int hadActiveState;

    if (!sm) {
        return 0;
    }

    hadActiveState = (sm->Entered != 0u || !DpAltIsSafeState(&sm->State)) ? 1 : 0;
    sm->Entered = 0u;
    DpAltSetSafeState(&sm->State);
    return hadActiveState;
}

void DpAltCbInit(DPALT_CB_TABLE *table)
{
    TYPEC_SIZE i;

    if (!table) {
        return;
    }
    for (i = 0u; i < DPALT_MAX_CALLBACKS; ++i) {
        table->Slots[i].Callback = NULL;
        table->Slots[i].Context = NULL;
    }
}

DPALT_CB_STATUS DpAltCbRegister(DPALT_CB_TABLE *table, void *callback, void *context)
{
    TYPEC_SIZE i;
    TYPEC_SIZE freeIdx = DPALT_MAX_CALLBACKS;

    if (!table || !callback) {
        return DpAltCbInvalid;
    }

    for (i = 0u; i < DPALT_MAX_CALLBACKS; ++i) {
        if (table->Slots[i].Callback == callback && table->Slots[i].Context == context) {
            return DpAltCbDuplicate;
        }
        if (table->Slots[i].Callback == NULL && freeIdx == DPALT_MAX_CALLBACKS) {
            freeIdx = i;
        }
    }

    if (freeIdx == DPALT_MAX_CALLBACKS) {
        return DpAltCbFull;
    }

    table->Slots[freeIdx].Callback = callback;
    table->Slots[freeIdx].Context = context;
    return DpAltCbOk;
}

int DpAltCbUnregister(DPALT_CB_TABLE *table, void *callback, void *context)
{
    TYPEC_SIZE i;
    int removed = 0;

    if (!table || !callback) {
        return 0;
    }

    for (i = 0u; i < DPALT_MAX_CALLBACKS; ++i) {
        if (table->Slots[i].Callback == callback && table->Slots[i].Context == context) {
            table->Slots[i].Callback = NULL;
            table->Slots[i].Context = NULL;
            removed++;
        }
    }

    return removed;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "clock_gate.h"
#include <stdio.h>
#include <stdlib.h>

struct fake {
    unsigned Word, Writes, Failures;
    int Lost, Corrupt;
};

static unsigned Read(void *context)
{
    struct fake *f = context;
    return f->Lost ? ~0u : f->Word;
}

static void Write(void *context, unsigned value)
{
    struct fake *f = context;
    ++f->Writes;
    if (f->Failures) {
        --f->Failures;
        return;
    }
    f->Word = f->Corrupt ? value ^ 0x8000u : value;
}

static void Expect(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

int main(void)
{
    struct fake f = {0x12340001u, 0, 0, 0, 0};
    SUNXI_GATE_IO io = {&f, 1u, 0u, Read, Write};
    SUNXI_GATE_STATE state = {0};

    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateRefused && !f.Writes,
           "refuse F1 before start/D0");
    state.Started = state.D0 = 1;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateRefused && !f.Writes,
           "no hardware transition before consumer enrollment");
    state.Enrolled = 1;
    Expect(PepGateTransition(&state, &io, 2, 1) == SunxiGateRefused && !f.Writes,
           "unsupported Fx causes no write");
    Expect(PepGateTransition(&state, &io, 1, 0) == SunxiGateUnchanged && !f.Writes,
           "F1 pre does not gate before driver idle completion");
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateComplete &&
           f.Word == 0x12340000u && state.OwnsOff && f.Writes == 1,
           "F1 post gates bit 0 and preserves the rest");
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateUnchanged && f.Writes == 1,
           "F1 post is idempotent");
    Expect(PepGateTransition(&state, &io, 0, 1) == SunxiGateRefused && f.Writes == 1,
           "F0 post cannot be the first restore");
    Expect(PepGateTransition(&state, &io, 0, 0) == SunxiGateComplete &&
           f.Word == 0x12340001u && !state.OwnsOff && f.Writes == 2,
           "F0 pre restores and verifies before driver callback");
    Expect(PepGateTransition(&state, &io, 0, 0) == SunxiGateUnchanged && f.Writes == 2,
           "F0 is physically and logically idempotent");

    f.Failures = 2;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateRefused &&
           f.Word == 0x12340001u && state.Blocked && !state.OwnsOff && f.Writes == 4,
           "failed gate-clear retains F0 and blocks subsequent gating");
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateRefused && f.Writes == 4,
           "declined gate is not retried in a later F1");
    state.Blocked = 0;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateComplete, "next fixture gates");
    f.Failures = 2;
    Expect(PepGateTransition(&state, &io, 0, 0) == SunxiGateRecover && state.OwnsOff,
           "a failed F0 pre does not report success");
    Expect(PepGateQueueRestore(&state) && !PepGateQueueRestore(&state),
           "only one RequestWorker for a pending F0");
    Expect(PepGateNextWork(&state, &io) == SunxiGateIdleComplete && !state.OwnsOff,
           "worker verifies restore and exposes one idle completion");
    Expect(PepGateNextWork(&state, &io) == SunxiGateNoWork,
           "duplicate worker cannot complete the same idle notification twice");

    state.Blocked = 0;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateComplete, "loss fixture gates");
    unsigned writes = f.Writes;
    f.Lost = 1;
    Expect(PepGateRestore(&state, &io) == SunxiGateRecover &&
           state.OwnsOff && state.Blocked && f.Writes == writes,
           "unreadable clock receives no write or successful completion");
    Expect(PepGateQueueRestore(&state) &&
           PepGateNextWork(&state, &io) == SunxiGateClockFault &&
           PepGateNextWork(&state, &io) == SunxiGateNoWork && !state.Enrolled,
           "terminal restore emits exactly one separate fault, never an idle completion");
    io.Context = NULL;
    Expect(PepGateRestore(&state, &io) == SunxiGateRecover && f.Writes == writes,
           "no MMIO after removal");
    PepGateRetire(&state);
    Expect(PepGateNextWork(&state, &io) == SunxiGateNoWork,
           "retirement drains the pending generation");
    io.Context = &f;
    state = (SUNXI_GATE_STATE){0};
    state.D0 = state.Started = state.Enrolled = 1;
    io.GateBit = 0;
    f.Lost = 0;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateFault && f.Writes == writes,
           "missing gate cannot be operated");

    io.GateBit = 1u;
    io.RequiredBits = 1u << 16;
    state.Blocked = 0;
    f.Word = 0x12340001u;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateFault && f.Writes == writes,
           "asserted reset witness forbids the gate write");
    f.Word |= io.RequiredBits;
    state.Blocked = 0;
    Expect(PepGateTransition(&state, &io, 1, 1) == SunxiGateComplete &&
           (f.Word & io.RequiredBits) && !(f.Word & 1u),
           "clock change preserves the reset witness");
    Expect(PepGateQueueRestore(&state), "queue a pending recovery before unregister");
    PepGateRetire(&state);
    Expect(PepGateNextWork(&state, &io) == SunxiGateNoWork && state.OwnsOff,
           "a stale worker cannot act after unregister");

    /* D-state profile (bus gate only, reset witness preserved). */
    struct fake g = {0x00010001u, 0, 0, 0, 0};
    SUNXI_GATE_IO dx = {&g, 1u, 1u << 16, Read, Write};
    SUNXI_GATE_STATE ds = {0};
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateRefused && !g.Writes,
           "Dx: no gate before the device started");
    ds.Started = 1;
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateComplete && g.Word == 0x00010000u &&
           ds.OwnsOff && g.Writes == 1, "Dx: D3 clears only the bus gate");
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateUnchanged && g.Writes == 1,
           "Dx: repeated D3 is idempotent");
    Expect(PepGateRestore(&ds, &dx) == SunxiGateComplete && g.Word == 0x00010001u &&
           !ds.OwnsOff && g.Writes == 2, "Dx: D0 restores and verifies the gate");
    Expect(PepGateRestore(&ds, &dx) == SunxiGateUnchanged && g.Writes == 2,
           "Dx: restore without ownership writes nothing");
    g.Word = 0x00000001u;
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateFault && ds.Blocked && g.Writes == 2,
           "Dx: asserted reset forbids the gate write");
    ds = (SUNXI_GATE_STATE){0};
    ds.Started = 1;
    g.Word = 0x00010000u;
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateFault && !ds.OwnsOff && g.Writes == 2,
           "Dx: a gate already off is not claimed");
    ds = (SUNXI_GATE_STATE){0};
    ds.Started = 1;
    g.Word = 0x00010001u;
    g.Failures = 2;
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateRefused && ds.Blocked && !ds.OwnsOff &&
           g.Word == 0x00010001u, "Dx: failed clear stays on and blocks");
    Expect(PepGateDxOff(&ds, &dx) == SunxiGateRefused, "Dx: blocked device is not retried");
    puts("PASS: PEP F0/F1 ordering, verification, exactly-once worker, removal, reset witness and Dx gate");
    return EXIT_SUCCESS;
}

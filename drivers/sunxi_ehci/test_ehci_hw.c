/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test: cc -I. test_ehci_hw.c ehci_hw.c ehci_iso.c -o test_ehci_hw && ./test_ehci_hw */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ehci_iso.h"

typedef struct {
    uint32_t regs[0x40];
    uint32_t halted;
    uint32_t portWrites, lastPortWrite;
    bool deferPortWrite;
} MOCK_EHCI;

static uint32_t MockRead32(void *ctx, uint32_t off)
{
    MOCK_EHCI *m = (MOCK_EHCI *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x40u);
    if (off == 0x10u + EHCI_OP_USBSTS) {
        return m->regs[off / 4u] | ((m->regs[(0x10u + EHCI_OP_USBCMD) / 4u] & EHCI_CMD_RS) ? 0u : EHCI_STS_HCHALTED);
    }
    return m->regs[off / 4u];
}

static void MockWrite32(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_EHCI *m = (MOCK_EHCI *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x40u);
    if (off == 0x10u + EHCI_OP_USBCMD) val &= ~EHCI_CMD_HCRESET;   /* reset completes at once */
    if (off == 0x10u + EHCI_OP_USBSTS) { m->regs[off / 4u] &= ~val; return; }
    if (off == 0x10u + EHCI_OP_PORTSC(0)) {
        uint32_t old = m->regs[off / 4u];
        m->lastPortWrite = val;
        ++m->portWrites;
        if (m->deferPortWrite) return;
        val = (val & ~EHCI_PORT_RWC) | (old & EHCI_PORT_RWC & ~val);
        if ((old & EHCI_PORT_FPR) && !(val & EHCI_PORT_FPR)) val &= ~EHCI_PORT_SUSP;
    }
    m->regs[off / 4u] = val;
}

static void MockDelay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static void TestQh(void)
{
    EHCI_EP_DESC hsBulk = { 5, 2, EHCI_QH_EPS_HIGH, false, false, 512, 1, 0, 0, 0 };
    assert(EhciQhEpChar(&hsBulk) == (5u | (2u << 8) | (2u << 12) | (512u << 16) | (4u << 28)));
    assert(EhciQhEpCaps(&hsBulk) == (1u << 30));

    EHCI_EP_DESC fsCtrl = { 7, 0, EHCI_QH_EPS_FULL, true, false, 64, 1, 0, 3, 2 };
    assert(EhciQhEpChar(&fsCtrl) == (7u | (64u << 16) | EHCI_QH_DTC | EHCI_QH_CTRL_EP));
    assert(EhciQhEpCaps(&fsCtrl) == ((3u << 16) | (2u << 23) | (1u << 30)));

    EHCI_EP_DESC hsInt = { 1, 1, EHCI_QH_EPS_HIGH, false, true, 64, 1, 4, 0, 0 };
    assert((EhciQhEpChar(&hsInt) >> 28) == 0u);
    assert((EhciQhEpCaps(&hsInt) & 0xFFFFu) == 0x01u);
    hsInt.Interval = 1;
    assert((EhciQhEpCaps(&hsInt) & 0xFFu) == 0xFFu);

    EHCI_EP_DESC lsInt = { 9, 1, EHCI_QH_EPS_LOW, false, true, 8, 1, 10, 4, 1 };
    assert((EhciQhEpCaps(&lsInt) & 0xFFFFu) == 0x1C01u);
}

static void TestQtd(void)
{
    EHCI_QTD td;
    EhciInitQtd(&td, EHCI_TD_PID_IN, true, true, 0x40001000u, 0x4000u, 0x50u, EHCI_LINK_T);
    assert(td.Buffer[0] == 0x40001000u && td.Buffer[1] == 0x40002000u && td.Buffer[4] == 0x40005000u);
    assert(EhciQtdRemaining(&td) == 0x4000u);
    assert(td.Token & EHCI_TD_ACTIVE && td.Token & EHCI_TD_IOC && td.Token & EHCI_TD_DT);
    assert((td.Token & (3u << 8)) == EHCI_TD_PID_IN);

    EhciInitQtd(&td, EHCI_TD_PID_SETUP, false, false, 0x40000200u, 8u, 0x60u, 0x70u);
    assert(td.Buffer[0] == 0x40000200u && td.Buffer[1] == 0x40001000u);
    assert(!(td.Token & EHCI_TD_DT) && !(td.Token & EHCI_TD_IOC));
}

static void TestPortStatus(void)
{
    /* High-speed device after reset: connected, enabled, powered. */
    uint32_t s = EhciHubPortStatus(EHCI_PORT_CCS | EHCI_PORT_PE | EHCI_PORT_PP | EHCI_PORT_CSC, true, 0x10u);
    assert((s & 0xFFFFu) == (0x0001u | 0x0002u | 0x0400u | 0x0100u));
    assert((s >> 16) == (0x0001u | 0x0010u));

    /* Low-speed device before reset. */
    s = EhciHubPortStatus(EHCI_PORT_CCS | EHCI_PORT_PP | EHCI_PORT_LS_K, true, 0u);
    assert((s & 0xFFFFu) == (0x0001u | 0x0200u | 0x0100u));

    /* Handed to the companion: reads as empty but the disconnect change shows. */
    s = EhciHubPortStatus(EHCI_PORT_CCS | EHCI_PORT_OWNER | EHCI_PORT_CSC, false, 0u);
    assert((s & 0xFFFFu) == 0x0100u && (s >> 16) == 0x0001u);

    assert(EhciPortWrite(EHCI_PORT_PE | EHCI_PORT_CSC | EHCI_PORT_PP, EHCI_PORT_PR, EHCI_PORT_PE) ==
           (EHCI_PORT_PP | EHCI_PORT_PR));
}

/* No connection change is necessary: FPR from a suspended device alone
 * raises USBSTS.PCD. The interrupt can be acknowledged before the DPC. */
static void TestRemoteResume(void)
{
    const uint32_t op = 0x10u, reg = op + EHCI_OP_PORTSC(0);
    const uint32_t wake = EHCI_PORT_WKCN | EHCI_PORT_WKDS | EHCI_PORT_WKOC;
    const uint32_t idle = EHCI_PORT_CCS | EHCI_PORT_PE | EHCI_PORT_PP;
    const uint32_t k = idle | EHCI_PORT_SUSP | EHCI_PORT_FPR;
    MOCK_EHCI m = {0};
    EHCI_HW_IO io = { &m, MockRead32, MockWrite32, MockDelay };
    EHCI_PORT_STATE port = {0};
    const uint64_t now = 0xfffffff0ull;  /* cross a 32-bit tick boundary */
    const uint64_t due = now + 200000u;
    m.regs[(op + EHCI_OP_USBCMD) / 4u] = EHCI_CMD_RS;
    m.regs[(op + EHCI_OP_USBSTS) / 4u] = EHCI_STS_PCD;
    m.regs[reg / 4u] = k;
    assert(EHCI_INTR_ENABLE & EHCI_STS_PCD);
    MockWrite32(&m, op + EHCI_OP_USBSTS, EHCI_STS_PCD);
    assert(!MockRead32(&m, op + EHCI_OP_USBSTS));
    assert((EhciHubPortStatus(k, true, 0) >> 16) == 0u);
    assert(EhciBeginResume(&port, MockRead32(&m, reg), true, false, now));
    assert(port.Op == PortOpResume && port.Due == due);
    assert(!EhciBeginResume(&port, k, true, false, now + 50u));
    assert(!EhciBeginResume(&port, k, true, true, now + 100u));
    assert(port.Due == due && !port.Change);
    assert(!EhciFinishResume(&port, &io, op, 0u, true, due - 1u));
    assert(!m.portWrites && !port.Change);

    /* Unrelated sticky changes and existing wake policy must survive. */
    m.regs[reg / 4u] |= wake | EHCI_PORT_RWC;
    port.Change = SOFT_C_RESET;
    assert(EhciFinishResume(&port, &io, op, 0u, true, due));
    assert(m.portWrites == 1u && m.lastPortWrite == (idle | wake));
    assert(MockRead32(&m, reg) == (idle | wake | EHCI_PORT_RWC));
    assert(port.Op == PortOpNone && port.Change == (SOFT_C_RESET | SOFT_C_SUSPEND));
    uint32_t status = EhciHubPortStatus(MockRead32(&m, reg), true, port.Change);
    assert(!(status & 4u) && (status >> 16) == 0x1fu);
    port.Change = (uint16_t)(port.Change & ~SOFT_C_SUSPEND);
    assert(!EhciFinishResume(&port, &io, op, 0u, true, due + 1u));
    assert(port.Change == SOFT_C_RESET && m.portWrites == 1u);

    const uint32_t invalid[] = {
        k | EHCI_PORT_OWNER, k | EHCI_PORT_PR, k | EHCI_PORT_OCA,
        k & ~EHCI_PORT_CCS, k & ~EHCI_PORT_PE, k & ~EHCI_PORT_PP, 0xffffffffu
    };
    for (unsigned i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(!EhciBeginResume(&port, invalid[i], true, false, now));
        assert(EhciBeginResume(&port, k, true, false, now));
        m.regs[reg / 4u] = invalid[i];  /* disconnect/handoff during resume */
        assert(!EhciFinishResume(&port, &io, op, 0u, true, due));
        assert(port.Op == PortOpNone && m.portWrites == 1u && port.Change == SOFT_C_RESET);
    }
    assert(!EhciBeginResume(&port, idle | EHCI_PORT_FPR, true, false, now));
    assert(!EhciBeginResume(&port, idle | EHCI_PORT_SUSP, true, false, now));
    assert(!EhciBeginResume(&port, idle, true, true, now));
    port.Op = PortOpReset;
    assert(!EhciBeginResume(&port, k, true, false, now));
    assert(!EhciFinishResume(&port, &io, op, 0u, true, due));
    assert(port.Op == PortOpReset && m.portWrites == 1u);
    port.Op = PortOpNone;

    /* Host resume without PPC, with a delayed FPR transition. */
    port.Change = 0u;
    assert(EhciBeginResume(&port, (k & ~(EHCI_PORT_PP | EHCI_PORT_FPR)), false, true, now));
    m.regs[reg / 4u] = k & ~EHCI_PORT_PP;
    m.deferPortWrite = true;
    assert(!EhciFinishResume(&port, &io, op, 0u, false, due));
    assert(port.Op == PortOpResumeCheck && port.Due == due + 20000u && !port.Change);
    assert(m.portWrites == 2u);
    m.regs[reg / 4u] &= ~(EHCI_PORT_FPR | EHCI_PORT_SUSP);
    assert(EhciFinishResume(&port, &io, op, 0u, false, port.Due));
    assert(port.Change == SOFT_C_SUSPEND && m.portWrites == 2u);

    /* Stuck K must neither report success nor keep restarting timers. */
    port.Change = 0u;
    m.regs[reg / 4u] = k;
    assert(EhciBeginResume(&port, k, true, false, now));
    assert(!EhciFinishResume(&port, &io, op, 0u, true, due));
    assert(!EhciFinishResume(&port, &io, op, 0u, true, port.Due));
    assert(port.Op == PortOpResumeFailed && !port.Change && m.portWrites == 3u);
    assert(!EhciBeginResume(&port, k, true, false, port.Due));
    assert(!EhciBeginResume(&port, idle, true, false, port.Due));
    assert(port.Op == PortOpNone);

    /* The controller must be running before terminating the K state. */
    m.regs[(op + EHCI_OP_USBCMD) / 4u] = 0u;
    assert(EhciBeginResume(&port, k, true, false, now));
    assert(!EhciFinishResume(&port, &io, op, 0u, true, due));
    assert(port.Op == PortOpResumeFailed && m.portWrites == 3u && !port.Change);
}

static void TestScan(void)
{
    EHCI_QTD t[4];
    const EHCI_QTD *p[4] = { &t[0], &t[1], &t[2], &t[3] };
    uint32_t lens[4] = { 0x4000u, 0x4000u, 0x1000u, 0u };
    EHCI_SCAN r;

    for (int i = 0; i < 3; ++i) EhciInitQtd(&t[i], EHCI_TD_PID_IN, false, i == 2, 0x1000u, lens[i], 0, 0);
    EhciScan(p, lens, 3, 0, 2, false, &r);
    assert(!r.Done);

    /* First data qTD complete, second short: bulk is done with 0x4000 + 0x100. */
    t[0].Token &= ~(EHCI_TD_ACTIVE | (EHCI_TD_BYTES_MASK << EHCI_TD_BYTES_SHIFT));
    t[1].Token = (t[1].Token & ~(EHCI_TD_ACTIVE | (EHCI_TD_BYTES_MASK << EHCI_TD_BYTES_SHIFT))) |
                 (0x3F00u << EHCI_TD_BYTES_SHIFT);
    EhciScan(p, lens, 3, 0, 2, false, &r);
    assert(r.Done && r.Short && !r.Error && r.DataBytes == 0x4100u);

    /* Control: setup, short data, status still active -> in flight; then done. */
    uint32_t clens[3] = { 8u, 0x100u, 0u };
    EhciInitQtd(&t[0], EHCI_TD_PID_SETUP, false, false, 0x200u, 8u, 0, 0);
    EhciInitQtd(&t[1], EHCI_TD_PID_IN, true, false, 0x1000u, 0x100u, 0, 0);
    EhciInitQtd(&t[2], EHCI_TD_PID_OUT, true, true, 0u, 0u, 0, 0);
    t[0].Token &= ~(EHCI_TD_ACTIVE | (EHCI_TD_BYTES_MASK << EHCI_TD_BYTES_SHIFT));
    t[1].Token = (t[1].Token & ~(EHCI_TD_ACTIVE | (EHCI_TD_BYTES_MASK << EHCI_TD_BYTES_SHIFT))) |
                 (0xEEu << EHCI_TD_BYTES_SHIFT);
    EhciScan(p, clens, 3, 1, 1, true, &r);
    assert(!r.Done);
    t[2].Token &= ~EHCI_TD_ACTIVE;
    EhciScan(p, clens, 3, 1, 1, true, &r);
    assert(r.Done && !r.Error && r.DataBytes == 0x12u);

    /* Stall on the data stage. */
    t[1].Token = (t[1].Token & ~EHCI_TD_ACTIVE) | EHCI_TD_HALTED;
    t[2].Token |= EHCI_TD_ACTIVE;
    EhciScan(p, clens, 3, 1, 1, true, &r);
    assert(r.Done && r.Error && r.TokenStatus == EHCI_TD_HALTED);
}

/*
 * A controller that looks at the queue head whenever the driver lets it: at
 * every barrier. It follows EHCI 4.10: advance when the overlay is neither
 * Active nor Halted, by the alternate pointer after a short qTD.
 */
enum { SIM_TDS = 3 };   /* two data qTDs and the stop qTD */
static struct {
    bool     on;
    EHCI_QH  qh;
    EHCI_QTD td[SIM_TDS];
    uint32_t ran[SIM_TDS];
} g_sim;

static uint32_t SimPa(uint32_t i) { return 0x1000u + i * 0x40u; }

static void SimVisit(void)
{
    EHCI_QH *q = &g_sim.qh;
    if (q->Token & (EHCI_TD_ACTIVE | EHCI_TD_HALTED)) return;
    bool rest = ((q->Token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK) != 0u;
    uint32_t next = rest && !(q->AltNext & EHCI_LINK_T) ? q->AltNext : q->Next;
    if (next & EHCI_LINK_T) return;
    uint32_t i = (next - SimPa(0)) / 0x40u;
    assert(i < SIM_TDS);
    if (!(g_sim.td[i].Token & EHCI_TD_ACTIVE)) return;
    q->Current = next;
    q->Next = g_sim.td[i].Next;
    q->AltNext = g_sim.td[i].AltNext;
    q->Token = (g_sim.td[i].Token & ~EHCI_TD_DT) | (q->Token & EHCI_TD_DT);
}

/* The device sends len bytes: the overlay's qTD ends. */
static void SimData(uint32_t len)
{
    EHCI_QH *q = &g_sim.qh;
    if (!(q->Token & EHCI_TD_ACTIVE)) return;
    uint32_t i = (q->Current - SimPa(0)) / 0x40u;
    uint32_t size = (q->Token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK;
    assert(len <= size);
    q->Token = (q->Token & ~(EHCI_TD_ACTIVE | (EHCI_TD_BYTES_MASK << EHCI_TD_BYTES_SHIFT))) |
               ((size - len) << EHCI_TD_BYTES_SHIFT);
    q->Token ^= EHCI_TD_DT;
    g_sim.td[i].Token = q->Token;
    ++g_sim.ran[i];
}

static bool g_ring_on(void);
static void RingStep(void);
void EhciDmaBarrier(void)
{
    if (g_sim.on) SimVisit();
    if (g_ring_on()) RingStep();
}

static void SimFill(void)
{
    memset(&g_sim.td[2], 0, sizeof(g_sim.td[2]));
    g_sim.td[2].Next = g_sim.td[2].AltNext = EHCI_LINK_T;
    EhciDmaBarrier();
    EhciInitQtd(&g_sim.td[0], EHCI_TD_PID_IN, false, false, 0x10000u, 0x4000u, SimPa(1), SimPa(2));
    EhciDmaBarrier();
    EhciInitQtd(&g_sim.td[1], EHCI_TD_PID_IN, false, true, 0x14000u, 0x1000u, EHCI_LINK_T, SimPa(2));
    EhciDmaBarrier();
}

/* The order used up to 1.0.0.1: the status is cleared after the qTD is hung in. */
static void SimOldStart(void)
{
    SimFill();
    g_sim.qh.Next = SimPa(0);
    g_sim.qh.AltNext = EHCI_LINK_T;
    EhciDmaBarrier();
    g_sim.qh.Token = g_sim.qh.Token & (EHCI_TD_DT | 1u);
    EhciDmaBarrier();
}

static bool SimTransfer(bool old, uint32_t len)
{
    if (old) {
        SimOldStart();
    } else {
        EhciParkQh(&g_sim.qh);
        SimFill();
        EhciArmQh(&g_sim.qh, SimPa(0));
    }
    SimVisit();
    uint32_t before = g_sim.ran[0];
    SimData(len > 0x4000u ? 0x4000u : len);
    SimVisit();
    if (len > 0x4000u) { SimData(len - 0x4000u); SimVisit(); }

    const EHCI_QTD *p[2] = { &g_sim.td[0], &g_sim.td[1] };
    uint32_t lens[2] = { 0x4000u, 0x1000u };
    EHCI_SCAN r;
    EhciScan(p, lens, 2, 0, 1, false, &r);
    return g_sim.ran[0] == before + 1u && r.Done && !r.Error && r.DataBytes == len;
}

static void TestStartOnRunningQueue(void)
{
    static const uint32_t lens[] = { 196u, 0x4000u - 1u, 0x4000u + 196u, 0u, 0x5000u, 512u };
    for (int old = 0; old < 2; ++old) {
        memset(&g_sim, 0, sizeof(g_sim));
        g_sim.qh.Next = g_sim.qh.AltNext = EHCI_LINK_T;
        g_sim.on = true;
        bool ok = true;
        for (uint32_t i = 0u; i < 60u && ok; ++i) ok = SimTransfer(old != 0, lens[i % 6u]);
        assert(ok == !old);   /* the model must see the old fault */
    }

    /* After a stall on the first qTD: its successor must not run in its place, the toggle stays. */
    memset(&g_sim, 0, sizeof(g_sim));
    g_sim.on = true;
    g_sim.qh.Next = SimPa(1);
    g_sim.qh.AltNext = SimPa(2);
    g_sim.qh.Token = EHCI_TD_HALTED | EHCI_TD_DT | (0x4000u << EHCI_TD_BYTES_SHIFT);
    EhciParkQh(&g_sim.qh);
    assert(g_sim.qh.Token == EHCI_TD_DT);
    SimFill();
    assert(!(g_sim.qh.Token & EHCI_TD_ACTIVE));
    EhciArmQh(&g_sim.qh, SimPa(0));
    assert((g_sim.qh.Token & EHCI_TD_ACTIVE) && g_sim.qh.Current == SimPa(0) && (g_sim.qh.Token & EHCI_TD_DT));
    g_sim.on = false;
}

/*
 * The ring against a controller that may run at every barrier: transfers are
 * pushed, end short or full, stall and get cancelled in the middle, in random
 * order. Every byte must arrive once and in order, and the toggle must match
 * the packets that were sent.
 */
enum { RING = 8, RING_PACKET = 512 };
static struct {
    bool     on, off;           /* off: unlinked */
    EHCI_QH  qh;
    EHCI_QTD td[RING];
    uint32_t seed, stalls;
    uint32_t sent;              /* packets on the bus */
    uint32_t len[4096];         /* what the device sends for transfer n */
    uint32_t got[4096];
    uint32_t at;                /* transfer the controller works on */
} g_ring;

static bool g_ring_on(void) { return g_ring.on; }

static uint32_t RingRand(uint32_t n)
{
    g_ring.seed = g_ring.seed * 1103515245u + 12345u;
    return (g_ring.seed >> 16) % n;
}

static void RingStep(void)
{
    EHCI_QH *q = &g_ring.qh;
    if (g_ring.off) return;
    if (!(q->Token & EHCI_TD_ACTIVE)) {
        if (q->Token & EHCI_TD_HALTED) return;
        bool rest = ((q->Token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK) != 0u;
        uint32_t next = rest && !(q->AltNext & EHCI_LINK_T) ? q->AltNext : q->Next;
        if (next & EHCI_LINK_T) return;
        uint32_t i = (next - 0x1000u) / 0x40u;
        assert(i < RING);
        if (!(g_ring.td[i].Token & EHCI_TD_ACTIVE)) return;
        q->Current = next;
        q->Next = g_ring.td[i].Next;
        q->AltNext = g_ring.td[i].AltNext;
        q->Token = (g_ring.td[i].Token & ~EHCI_TD_DT) | (q->Token & EHCI_TD_DT);
        return;
    }
    EHCI_QTD *td = &g_ring.td[(q->Current - 0x1000u) / 0x40u];
    uint32_t left = (q->Token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK;
    uint32_t todo = g_ring.len[g_ring.at] - g_ring.got[g_ring.at];
    if (RingRand(200u) == 0u) {
        q->Token = (q->Token & ~EHCI_TD_ACTIVE) | EHCI_TD_HALTED;
        td->Token = q->Token;
        ++g_ring.stalls;
        ++g_ring.at;            /* the driver gives this transfer up */
        return;
    }
    uint32_t n = todo < RING_PACKET ? todo : RING_PACKET;
    assert(n <= left);
    left -= n;
    g_ring.got[g_ring.at] += n;
    ++g_ring.sent;
    q->Token = (q->Token & ~(EHCI_TD_BYTES_MASK << EHCI_TD_BYTES_SHIFT)) | (left << EHCI_TD_BYTES_SHIFT);
    q->Token ^= EHCI_TD_DT;
    if (!left || n < RING_PACKET) {
        q->Token &= ~EHCI_TD_ACTIVE;
        td->Token = q->Token;
        ++g_ring.at;
    }
}

static void TestRing(void)
{
    static uint32_t want[4096], have[4096], state[4096];    /* state: 0 waiting, 1 on the ring, 2 ended */
    for (uint32_t round = 1u; round <= 40u; ++round) {
        EHCI_RING r;
        memset(&g_ring, 0, sizeof(g_ring));
        memset(have, 0, sizeof(have));
        memset(state, 0, sizeof(state));
        g_ring.seed = round;
        g_ring.qh.Next = g_ring.qh.AltNext = EHCI_LINK_T;
        for (uint32_t i = 0u; i < 4096u; ++i) {
            want[i] = 0x5000u;
            g_ring.len[i] = RingRand(3u) ? RingRand(0x5001u) : RingRand(2u) * 0x5000u;
        }
        EhciRingSetup(&r, &g_ring.qh, g_ring.td, 0x1000u, RING, 0x100000u, 0x5000u, EHCI_TD_PID_IN);
        assert(g_ring.td[1].Buffer[4] == 0x100000u + 0x9000u && g_ring.td[RING - 1].Next == 0x1000u);
        g_ring.on = true;
        uint32_t first = 0u, stalls = 0u;
        while (first < 4000u) {
            uint32_t next = first;
            while (state[next] == 1u) ++next;
            for (uint32_t k = RingRand(RING); k && !EhciRingFull(&r); --k, ++next) {
                EhciRingPush(&r, want[next] - have[next]);
                state[next] = 1u;
            }
            for (uint32_t k = RingRand(60u); k; --k) RingStep();
            bool stop = RingRand(20u) == 0u;
            if (stop) g_ring.off = true;
            EHCI_RING_DONE d;
            while (EhciRingPop(&r, &d)) {
                have[first] += d.Bytes;
                assert(have[first] == g_ring.got[first]);
                state[first] = 2u;
                if (d.TokenStatus) {
                    ++stalls;
                    assert(!r.On && !r.Count);
                    for (uint32_t i = first + 1u; state[i] == 1u; ++i) state[i] = 0u;
                } else {
                    assert(have[first] == g_ring.len[first]);
                }
                ++first;
            }
            if (stop) {         /* a cancel took the QH off the schedule */
                have[first] += EhciRingStop(&r);
                assert(have[first] == g_ring.got[first]);
                for (uint32_t i = first; state[i] == 1u; ++i) state[i] = 0u;
                g_ring.qh.Next = g_ring.qh.AltNext = EHCI_LINK_T;
                g_ring.qh.Token &= EHCI_TD_DT | 1u;
                g_ring.off = false;
            }
            assert(((g_ring.qh.Token & EHCI_TD_DT) != 0u) == ((g_ring.sent & 1u) != 0u));
        }
        assert(stalls && stalls <= g_ring.stalls);
        g_ring.on = false;
    }
}

/*
 * Isochronous ring against a controller that reads every iTD a frame early
 * (EHCI 4.7.2.1) and writes back when a transaction ends.
 */
#define ISO_BYTES 0x40000u
static struct {
    EHCI_ITD itd[EHCI_ISO_FRAMES];
    EHCI_ITD read[2];           /* what the controller works from: this frame, next frame */
    uint8_t  buf[ISO_BYTES];
    uint32_t bufPa;
    uint32_t frame;
    uint32_t ran;               /* transactions executed */
    bool     in;
} g_iso;

static uint8_t IsoByte(uint32_t frame, uint32_t uframe, uint32_t i) { return (uint8_t)(frame * 31u + uframe * 7u + i); }

static void IsoFrame(void)
{
    g_iso.read[0] = g_iso.read[1];
    ++g_iso.frame;
    g_iso.read[1] = g_iso.itd[(g_iso.frame + 1u) % EHCI_ISO_FRAMES];
    for (uint32_t u = 0u; u < 8u; ++u) {
        uint32_t x = g_iso.read[0].Xact[u];
        if (!(x & EHCI_ITD_ACTIVE)) continue;
        uint32_t len = EhciIsoLength(x), page = (x >> EHCI_ITD_PG_SHIFT) & 7u, at = x & 0xFFFu;
        uint32_t room = (g_iso.read[0].Buffer[1] & 0x7FFu) * (g_iso.read[0].Buffer[2] & 3u);
        assert(len <= room && ((g_iso.read[0].Buffer[1] & EHCI_ITD_DIR_IN) != 0u) == g_iso.in);
        uint32_t n = g_iso.in ? RingRand(len + 1u) : len;
        for (uint32_t i = 0u; i < n; ++i, ++at) {
            if (at == 0x1000u) { at = 0u; ++page; }
            assert(page < 7u);
            uint32_t pa = (g_iso.read[0].Buffer[page] & ~0xFFFu) + at;
            assert(pa >= g_iso.bufPa && pa - g_iso.bufPa < ISO_BYTES);
            uint8_t *b = &g_iso.buf[pa - g_iso.bufPa];
            if (g_iso.in) *b = IsoByte(g_iso.frame, u, i);
            else assert(*b == IsoByte(g_iso.frame, u, i));
        }
        g_iso.itd[g_iso.frame % EHCI_ISO_FRAMES].Xact[u] =
            (x & ~(EHCI_ITD_ACTIVE | (EHCI_ITD_LEN_MASK << EHCI_ITD_LEN_SHIFT))) | (n << EHCI_ITD_LEN_SHIFT);
        ++g_iso.ran;
    }
}

static void TestIso(void)
{
    static const EHCI_ISO_DESC descs[] = {
        { 3, 1, false, 9, 1, 4, 0, false, 0, 0 },     /* Bluetooth voice: one small packet per frame */
        { 3, 2, true, 1024, 1, 1, 0, false, 0, 0 },
        { 5, 3, false, 1000, 2, 2, 1, false, 0, 0 },
        { 5, 3, true, 192, 1, 3, 2, false, 0, 0 },
        { 5, 4, true, 1024, 3, 4, 5, false, 0, 0 },
        { 5, 4, false, 64, 1, 6, 3, false, 0, 0 },    /* every fourth frame */
    };
    EHCI_ISO_DESC slow = { 1, 1, true, 64, 1, 8, 0, false, 0, 0 };
    EHCI_ISO_DESC wide = { 1, 1, true, 1024, 3, 1, 0, false, 0, 0 };
    assert(EhciIsoSlotBytes(&slow) == 0u);
    assert(EhciIsoSlotBytes(&wide) == 24576u);

    /* The widest endpoint at the worst offset stays within the seven pages. */
    EHCI_ISO s;
    uint32_t len[8], ran = 0u, missed = 0u;
    EhciIsoSetup(&s, g_iso.itd, 0x1000u, 0x100000u, &wide);
    for (uint32_t i = 0u; i < 8u; ++i) len[i] = 3072u;
    EhciIsoFill(&s, 1u, len, 8u, true);
    assert(((g_iso.itd[1].Xact[7] >> EHCI_ITD_PG_SHIFT) & 7u) == 5u && (g_iso.itd[1].Xact[7] & EHCI_ITD_IOC));
    assert(!(g_iso.itd[1].Xact[6] & EHCI_ITD_IOC));

    for (uint32_t k = 0u; k < sizeof(descs) / sizeof(descs[0]); ++k) {
        uint32_t want[EHCI_ISO_FRAMES][8], sizes[EHCI_ISO_FRAMES], state[EHCI_ISO_FRAMES] = { 0 };
        memset(&g_iso, 0, sizeof(g_iso));
        g_iso.in = descs[k].In;
        g_iso.bufPa = 0x40000000u;
        g_iso.frame = 0xFFFFFF00u;              /* the frame number wraps during the test */
        EhciIsoSetup(&s, g_iso.itd, 0x1000u, g_iso.bufPa, &descs[k]);
        assert(EHCI_ISO_FRAMES * s.SlotBytes <= ISO_BYTES);
        uint32_t oldest = g_iso.frame + 8u, next = oldest;
        for (uint32_t round = 0u; round < 3000u; ++round) {
            for (uint32_t f = RingRand(6u); f; --f) IsoFrame();
            while (oldest != next) {
                uint32_t slot = EhciIsoSlot(oldest);
                if (state[slot] && !EhciIsoEnded(&s, oldest, sizes[slot], g_iso.frame)) break;
                for (uint32_t i = 0u; state[slot] == 1u && i < sizes[slot]; ++i) {
                    uint32_t x = EhciIsoResult(&s, oldest, i);
                    assert(!(x & EHCI_ITD_ACTIVE) && EhciIsoLength(x) <= want[slot][i]);
                    for (uint32_t b = 0u; g_iso.in && b < EhciIsoLength(x); ++b) {
                        assert(g_iso.buf[EhciIsoOffset(&s, oldest, i) + b] ==
                               IsoByte(oldest, s.Phase + i * s.UframeStep, b));
                    }
                }
                EhciIsoClear(&s, oldest);
                state[slot] = 0u;
                oldest += s.FrameStep;
            }
            while ((int32_t)(next - g_iso.frame) < (int32_t)EHCI_ISO_LEAD) {
                /* The stream has run dry: go on a little later. */
                ++missed;
                next += s.FrameStep;
            }
            for (uint32_t n = RingRand(12u); n && next - g_iso.frame <= EHCI_ISO_AHEAD; --n) {
                uint32_t slot = EhciIsoSlot(next);
                sizes[slot] = 1u + RingRand(s.PerFrame);
                for (uint32_t i = 0u; i < sizes[slot]; ++i) {
                    want[slot][i] = RingRand(s.PacketBytes + 1u);
                    for (uint32_t b = 0u; !g_iso.in && b < want[slot][i]; ++b) {
                        g_iso.buf[EhciIsoOffset(&s, next, i) + b] = IsoByte(next, s.Phase + i * s.UframeStep, b);
                    }
                }
                EhciIsoFill(&s, next, want[slot], sizes[slot], RingRand(4u) == 0u);
                state[slot] = 1u;
                if (RingRand(40u) == 0u) {      /* cancelled; the controller may have read it already */
                    EhciIsoClear(&s, next);
                    state[slot] = 2u;
                }
                next += s.FrameStep;
            }
        }
        assert(g_iso.ran > 1000u);
        ran += g_iso.ran;
    }
    assert(ran && missed);
}

static void TestIsoPhase(void)
{
    uint32_t load[8] = { 100, 0, 0, 50, 0, 0, 0, 0 }, most;
    EHCI_ISO_DESC d = { 1, 1, true, 200, 1, 4, 0, false, 0, 0 };
    assert(EhciIsoPickPhase(load, &d, &most) == 1u && most == 200u);
    d.Interval = 3;             /* micro-frames p and p + 4 */
    assert(EhciIsoPickPhase(load, &d, &most) == 1u && most == 200u);
    d.Interval = 2;             /* the even ones or the odd ones */
    assert(EhciIsoPickPhase(load, &d, &most) == 1u && most == 250u);
    d.Interval = 1;
    assert(EhciIsoPickPhase(load, &d, &most) == 0u && most == 300u);
}

/*
 * Split endpoints: the same ring, a controller that works through the start
 * and complete splits of a siTD, and a hub that has the data of an IN packet
 * in time or one micro-frame late.
 */
static void SplitFrame(uint32_t *errors)
{
    ++g_iso.frame;
    EHCI_SITD *t = (EHCI_SITD *)&g_iso.itd[g_iso.frame % EHCI_ISO_FRAMES];
    if (!(t->State & EHCI_SITD_ACTIVE)) return;
    assert(((t->EpChar & EHCI_SITD_CHAR_IN) != 0u) == g_iso.in);
    assert(((t->EpChar >> 16) & 0x7Fu) == 9u && ((t->EpChar >> 24) & 0x7Fu) == 4u);
    assert((t->EpChar & 0x7Fu) == 3u && ((t->EpChar >> 8) & 0xFu) == 2u && t->Back == EHCI_LINK_T);
    uint32_t left = (t->State >> EHCI_SITD_LEFT_SHIFT) & EHCI_SITD_LEFT_MASK, status = 0u;
    uint32_t at = t->Buffer[0] & 0xFFFu, page = 0u, moved = 0u;
    uint32_t todo = g_iso.in ? RingRand(left + 1u) : left, start = 8u, late = RingRand(2u);
    uint32_t parts = t->Buffer[1] & 7u, first = 1u;
    bool done = false;
    if (g_iso.in) assert(!(t->Buffer[1] & 0x1Fu));
    else assert(((t->Buffer[1] >> 3) & 3u) == (parts > 1u ? 1u : 0u));
    if (RingRand(20u) == 0u) status = (uint32_t[]){ EHCI_SITD_ERR, EHCI_SITD_XACT, EHCI_SITD_MISSED }[RingRand(3u)];
    for (uint32_t u = 0u; u < 8u && !done; ++u) {
        bool begin = (t->Masks & (1u << u)) != 0u, complete = (t->Masks & (0x100u << u)) != 0u;
        uint32_t n = 0u;
        assert(!(begin && complete));
        if (begin && g_iso.in) {
            assert(start == 8u);
            start = u;
        } else if (begin) {
            assert(parts);
            n = left < EHCI_SPLIT_BYTES ? left : EHCI_SPLIT_BYTES;
            assert(first || n);
            first = 0u;
            done = --parts == 0u;
        } else if (complete) {
            assert(start < 8u && u >= start + 2u);
            if (u < start + 2u + late) continue;            /* NYET */
            n = todo - moved < EHCI_SPLIT_BYTES ? todo - moved : EHCI_SPLIT_BYTES;
            done = moved + n == todo;
        }
        for (uint32_t i = 0u; i < n; ++i, ++at, ++moved, --left) {
            if (at == 0x1000u) { at = 0u; ++page; }
            assert(page < 2u);
            uint32_t pa = (t->Buffer[page] & ~0xFFFu) + at;
            assert(pa >= g_iso.bufPa && pa - g_iso.bufPa < ISO_BYTES);
            uint8_t *b = &g_iso.buf[pa - g_iso.bufPa];
            if (g_iso.in) *b = IsoByte(g_iso.frame, 0u, moved);
            else assert(*b == IsoByte(g_iso.frame, 0u, moved));
        }
    }
    assert(done && moved == todo && (g_iso.in || !left));
    t->State = (t->State & EHCI_SITD_IOC) | (left << EHCI_SITD_LEFT_SHIFT) | status;
    if (status) ++*errors;
    ++g_iso.ran;
}

static void TestSplit(void)
{
    static const EHCI_ISO_DESC descs[] = {
        { 3, 2, false, 192, 1, 1, 0, true, 9, 4 },      /* 48 kHz stereo */
        { 3, 2, true, 96, 1, 1, 3, true, 9, 4 },        /* microphone */
        { 3, 2, true, 188, 1, 1, 0, true, 9, 4 },
        { 3, 2, true, 752, 1, 1, 0, true, 9, 4 },       /* the longest IN packet */
        { 3, 2, false, 1023, 1, 1, 1, true, 9, 4 },
        { 3, 2, false, 9, 1, 3, 6, true, 9, 4 },        /* every fourth frame */
    };
    EHCI_ISO_DESC d = descs[3];
    uint32_t load[8] = { 0 }, bus[8] = { 0 }, most, errors = 0u, seen = 0u;
    EHCI_ISO s;
    assert(sizeof(EHCI_SITD) == sizeof(EHCI_ITD));
    d.MaxPacket = 753;
    assert(EhciIsoSlotBytes(&d) == 0u);
    d.In = false;
    assert(EhciIsoSlotBytes(&d) == 768u);
    d.Interval = 5;
    assert(EhciIsoSlotBytes(&d) == 0u);

    /* A headset: the microphone goes behind the two parts of the speaker. */
    d = descs[0];
    assert(EhciSplitPickPhase(load, &d, &most) == 0u && most == 188u);
    EhciIsoSetup(&s, g_iso.itd, 0x1000u, 0x100000u, &d);
    assert(s.Masks == 0x03u && EhciIsoLink(&s, 2u) == (0x1100u | EHCI_LINK_SITD));
    EhciSplitAddLoad(&s, load, bus);
    assert(load[0] == 188u && load[1] == 4u && !load[2] && bus[0] == 188u && bus[1] == 188u && !bus[2]);
    d = descs[1];
    d.Phase = EhciSplitPickPhase(load, &d, &most);
    assert(d.Phase == 2u && most == 96u);
    EhciIsoSetup(&s, g_iso.itd, 0x1000u, 0x100000u, &d);
    assert(s.Masks == 0x7004u);
    EhciSplitAddLoad(&s, load, bus);
    assert(load[2] == 96u && bus[4] == 96u && bus[6] == 96u && !bus[3] && !bus[7]);

    for (uint32_t k = 0u; k < sizeof(descs) / sizeof(descs[0]); ++k) {
        uint32_t want[EHCI_ISO_FRAMES];
        memset(&g_iso, 0, sizeof(g_iso));
        g_iso.in = descs[k].In;
        g_iso.bufPa = 0x40000000u;
        g_iso.frame = 0xFFFFFF00u;
        EhciIsoSetup(&s, g_iso.itd, 0x1000u, g_iso.bufPa, &descs[k]);
        assert(s.PerFrame == 1u && s.FrameStep == 1u << (descs[k].Interval - 1u));
        uint32_t oldest = g_iso.frame + 8u, next = oldest;
        for (uint32_t round = 0u; round < 3000u; ++round) {
            for (uint32_t f = RingRand(6u); f; --f) SplitFrame(&errors);
            for (; oldest != next && EhciIsoEnded(&s, oldest, 1u, g_iso.frame); oldest += s.FrameStep) {
                uint32_t slot = EhciIsoSlot(oldest), x = EhciIsoResult(&s, oldest, 0u);
                if (want[slot] == ~0u) continue;            /* cancelled */
                assert(!(x & EHCI_ITD_ACTIVE) && EhciIsoLength(x) <= want[slot]);
                if (x & EHCI_ITD_ERRORS) ++seen;
                for (uint32_t b = 0u; g_iso.in && b < EhciIsoLength(x); ++b) {
                    assert(g_iso.buf[EhciIsoOffset(&s, oldest, 0u) + b] == IsoByte(oldest, 0u, b));
                }
                if (!g_iso.in) assert(EhciIsoLength(x) == want[slot]);
                EhciIsoClear(&s, oldest);
            }
            while ((int32_t)(next - g_iso.frame) < (int32_t)EHCI_ISO_LEAD) oldest = next += s.FrameStep;
            for (uint32_t n = RingRand(12u); n && next - g_iso.frame <= EHCI_ISO_AHEAD; --n, next += s.FrameStep) {
                uint32_t slot = EhciIsoSlot(next);
                want[slot] = RingRand(4u) ? RingRand(s.PacketBytes + 1u) : s.PacketBytes;
                for (uint32_t b = 0u; !g_iso.in && b < want[slot]; ++b) {
                    g_iso.buf[EhciIsoOffset(&s, next, 0u) + b] = IsoByte(next, 0u, b);
                }
                EhciIsoFill(&s, next, &want[slot], 1u, RingRand(4u) == 0u);
                if (RingRand(40u) == 0u) {
                    EhciIsoClear(&s, next);
                    want[slot] = ~0u;
                }
            }
        }
        assert(g_iso.ran > 500u);
    }
    assert(errors && seen == errors);
}

static void TestFrameClock(void)
{
    EHCI_FRAME_CLOCK k = { 0 };
    uint64_t us = 5000000u;
    uint32_t first = EhciFrameNow(&k, 2040u, us * 10u), last = first;
    uint64_t base = us, seen = 0u;
    for (uint32_t i = 0u; i < 200000u; ++i) {
        us += RingRand(20u) ? RingRand(3000u) : RingRand(100u) ? RingRand(900000u) : RingRand(30000000u);
        uint32_t real = first + (uint32_t)((us - base) / 1000u);
        uint64_t late = us * 10u + RingRand(5000u);       /* the clock is read a little later */
        if (late > seen) seen = late;
        uint32_t now = EhciFrameNow(&k, real & 0x7FFu, seen);
        assert(now == real && (int32_t)(now - last) >= 0);
        last = now;
    }
    /* Counter back at zero after a reset. */
    assert((int32_t)(EhciFrameNow(&k, 0u, seen) - last) >= 0);
}

static void TestReset(void)
{
    MOCK_EHCI m;
    memset(&m, 0, sizeof(m));
    m.regs[0] = 0x01000010u;
    m.regs[(0x10u + EHCI_OP_USBCMD) / 4u] = EHCI_CMD_RS | EHCI_CMD_ASE;
    m.regs[(0x10u + EHCI_OP_USBSTS) / 4u] = EHCI_STS_PCD;
    EHCI_HW_IO io = { &m, MockRead32, MockWrite32, MockDelay };
    assert(EhciHwReset(&io, 0x10u));
    assert(m.regs[(0x10u + EHCI_OP_USBCMD) / 4u] == 0u);
    assert((m.regs[(0x10u + EHCI_OP_USBSTS) / 4u] & EHCI_STS_PCD) == 0u);
}

int main(void)
{
    TestQh();
    TestQtd();
    TestPortStatus();
    TestRemoteResume();
    TestScan();
    TestStartOnRunningQueue();
    TestRing();
    TestIso();
    TestIsoPhase();
    TestSplit();
    TestFrameClock();
    TestReset();
    puts("ehci_hw: all tests passed");
    return 0;
}

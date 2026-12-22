/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test: cc -I. test_ehci_hw.c ehci_hw.c -o test_ehci_hw && ./test_ehci_hw */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ehci_hw.h"

typedef struct {
    uint32_t regs[0x40];
    uint32_t halted;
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
    TestScan();
    TestReset();
    puts("ehci_hw: all tests passed");
    return 0;
}

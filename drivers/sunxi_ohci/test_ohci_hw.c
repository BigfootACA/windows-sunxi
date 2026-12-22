/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ohci_hw.h"

typedef struct {
    uint32_t regs[0x40];
} MOCK_OHCI;

static uint32_t MockRead32(void *ctx, uint32_t off)
{
    MOCK_OHCI *m = (MOCK_OHCI *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x40u);
    return m->regs[off / 4u];
}

static void MockWrite32(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_OHCI *m = (MOCK_OHCI *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x40u);
    if (off == OHCI_REG_CMDSTATUS && (val & OHCI_CMD_HCR)) {
        m->regs[off / 4u] = val & ~OHCI_CMD_HCR; /* self-clear HCR */
        return;
    }
    m->regs[off / 4u] = val;
}

int main(void)
{
    assert(sizeof(OHCI_ED) == 16u);
    assert(sizeof(OHCI_TD) == 16u);
    assert(sizeof(OHCI_HCCA) == 256u);

    MOCK_OHCI m;
    memset(&m, 0, sizeof(m));
    m.regs[OHCI_REG_REVISION / 4u] = 0x10u;
    m.regs[OHCI_REG_RHDESCRIPTORA / 4u] = 1u; /* 1 root port */

    OHCI_HW_IO io = { &m, MockRead32, MockWrite32, NULL };
    uint32_t ports = 0u;
    assert(OhciHwStart(&io, 0x50001000u, &ports));
    assert(ports == 1u);
    assert(m.regs[OHCI_REG_HCCA / 4u] == 0x50001000u);
    assert((m.regs[OHCI_REG_CONTROL / 4u] & OHCI_CTRL_HCFS_MASK) == OHCI_CTRL_HCFS_OPER);
    assert((m.regs[OHCI_REG_FMINTERVAL / 4u] & 0x3FFFu) == 0x2EDFu);
    assert(m.regs[OHCI_REG_PERIODICSTART / 4u] == 0x2A2Fu);
    assert((m.regs[OHCI_REG_INTRENABLE / 4u] & (OHCI_INTR_MIE | OHCI_INTR_WDH | OHCI_INTR_RHSC))
           == (OHCI_INTR_MIE | OHCI_INTR_WDH | OHCI_INTR_RHSC));

    uint32_t edc = OhciMakeEdControl(3u, 1u, 64u, true, false);
    assert((edc & 0x7Fu) == 3u);
    assert(((edc >> 7) & 0xFu) == 1u);
    assert((edc & OHCI_ED_LOWSPEED) != 0u);
    assert(((edc >> 16) & 0x7FFu) == 64u);

    OHCI_TD td;
    OhciInitTd(&td, OHCI_TD_DP_SETUP, OHCI_TD_T_DATA0, false, true, 0x50002000u, 8u, 0x50002010u);
    assert(td.CurrentBufferPointer == 0x50002000u);
    assert(td.BufferEnd == 0x50002007u);
    assert(td.NextTD == 0x50002010u);
    /* Short transfer calculation */
    td.CurrentBufferPointer = 0x50002005u;
    assert(OhciTdTransferredBytes(&td, 0x50002000u, 8u) == 5u);
    td.CurrentBufferPointer = 0u;
    assert(OhciTdTransferredBytes(&td, 0x50002000u, 8u) == 8u);

    /* Periodic binary tree verification */
    OHCI_HCCA hcca;
    OHCI_ED tree[OHCI_INT_TREE_NODES];
    memset(&hcca, 0, sizeof(hcca));
    OhciInitPeriodicTree(&hcca, tree, 0x50004000u);
    for (uint32_t f = 0u; f < 32u; ++f) {
        assert(hcca.InterruptTable[f] == 0x50004000u + f * 16u);
        uint32_t cur = hcca.InterruptTable[f];
        uint32_t hops = 0u;
        while (cur != 0u) {
            uint32_t idx = (cur - 0x50004000u) / 16u;
            assert(idx < OHCI_INT_TREE_NODES);
            assert((tree[idx].Control & OHCI_ED_SKIP) != 0u);
            cur = tree[idx].NextED;
            ++hops;
        }
        assert(hops == 6u); /* 32ms -> 16ms -> 8ms -> 4ms -> 2ms -> 1ms */
    }
    assert(OhciSelectPeriodicNode(1u, 5u) == 62u);
    assert(OhciSelectPeriodicNode(8u, 3u) == 51u);
    assert(OhciSelectPeriodicNode(32u, 33u) == 1u);

    OhciHwStop(&io);
    assert((m.regs[OHCI_REG_CONTROL / 4u] & OHCI_CTRL_HCFS_MASK) == OHCI_CTRL_HCFS_RESET);
    printf("test_ohci_hw PASS\n");
    return 0;
}

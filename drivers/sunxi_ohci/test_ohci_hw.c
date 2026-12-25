/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ohci_iso.h"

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

/* --- Isochronous ring against a controller that works as in OpenHCI 1.0a section 4.3.2.3 --- */

#define ISO_TD_PA  0x50010000u
#define ISO_BUF_PA 0x50020000u
#define ISO_MPS    200u

static struct {
    OHCI_ED Ed;
    OHCI_ISO_TD Td[OHCI_ISO_TDS] __attribute__((aligned(32)));
    uint8_t Buf[OHCI_ISO_TDS * 256u];
    uint32_t Frame;         /* HcFmNumber, more than 16 bits of it */
    uint32_t DoneHead;
    uint32_t Sent, SentSum, Late;
    int Stall;              /* frames in which the controller does not get to the ED */
} g_hc;

void OhciDmaBarrier(void) { }

/* What the device sends in, or expects to get, in a frame. */
static uint32_t PacketLen(uint32_t frame) { return (frame * 7u) % (ISO_MPS + 1u); }
static uint8_t PacketByte(uint32_t frame, uint32_t i) { return (uint8_t)(frame * 31u + i); }

static void HcFrame(void)
{
    ++g_hc.Frame;
    if (g_hc.Stall) { --g_hc.Stall; return; }
    OHCI_ED *ed = &g_hc.Ed;
    if (ed->Control & OHCI_ED_SKIP) return;
    assert(ed->Control & OHCI_ED_ISO);
    while ((ed->HeadP & OHCI_ED_HEAD_ADDR_MASK) != (ed->TailP & OHCI_ED_HEAD_ADDR_MASK)) {
        const uint32_t pa = ed->HeadP & OHCI_ED_HEAD_ADDR_MASK;
        assert(pa >= ISO_TD_PA && (pa - ISO_TD_PA) % 32u == 0u && (pa - ISO_TD_PA) / 32u < OHCI_ISO_TDS);
        OHCI_ISO_TD *t = &g_hc.Td[(pa - ISO_TD_PA) / 32u];
        const int16_t r = (int16_t)(uint16_t)(g_hc.Frame - (t->Control & 0xFFFFu));
        const uint32_t next = t->NextTD, fc = (t->Control >> 24) & 7u;
        assert((t->Control >> 28) == 0xFu && fc == 0u && (t->BufferPage0 & 0xFFFu) == 0u);
        if (r < 0) return;
        uint32_t cc = 0u;
        if (r > (int16_t)fc) {
            cc = OHCI_TD_CC_DATAOVERRUN;
            ++g_hc.Late;
        } else {
            const uint32_t off = t->Psw[0];
            assert((off & 0xE000u) == 0xE000u);
            /* Offset bit 12 selects the page; the end is on page 1 if its page is another one. */
            const uint32_t end = (t->BufferEnd & 0xFFFu) |
                                 ((t->BufferEnd & 0xFFFFF000u) != t->BufferPage0 ? 0x1000u : 0u);
            const uint32_t size = (end - (off & 0x1FFFu) + 1u) & 0x1FFFu;
            assert(size <= ISO_MPS);
            const uint32_t at = t->BufferPage0 + (off & 0xFFFu) - ISO_BUF_PA;
            assert(at + size <= sizeof(g_hc.Buf));
            uint8_t *data = g_hc.Buf + at;
            const uint32_t want = PacketLen(g_hc.Frame);
            if ((ed->Control & (3u << 11)) == OHCI_ED_DIR_OUT) {
                assert(size == want);
                for (uint32_t i = 0u; i < size; ++i) assert(data[i] == PacketByte(g_hc.Frame, i));
                t->Psw[0] = 0u;
            } else {
                const uint32_t n = want < size ? want : size;
                for (uint32_t i = 0u; i < n; ++i) data[i] = PacketByte(g_hc.Frame, i);
                const uint32_t code = want > size ? OHCI_TD_CC_DATAOVERRUN : want < size ? OHCI_TD_CC_DATAUNDERRUN : 0u;
                t->Psw[0] = (uint16_t)(code << 12 | n);
            }
            ++g_hc.Sent;
        }
        t->Control = (t->Control & 0x0FFFFFFFu) | cc << 28;
        /* The done queue takes the link. */
        t->NextTD = g_hc.DoneHead;
        g_hc.DoneHead = pa;
        ed->HeadP = next;
        if (!cc) return;        /* one packet a frame */
    }
}

static void IsoStart(OHCI_ISO *s, bool in, uint32_t frame)
{
    memset(&g_hc, 0, sizeof(g_hc));
    g_hc.Frame = frame;
    g_hc.Ed.Control = OhciMakeIsoEdControl(5u, 3u, ISO_MPS, in, false);
    assert((g_hc.Ed.Control & OHCI_ED_LOWSPEED) == 0u);
    OhciIsoSetup(s, &g_hc.Ed, g_hc.Td, ISO_TD_PA, ISO_BUF_PA, OhciIsoSlotBytes(ISO_MPS));
}

static void TestIsoStream(bool in, uint32_t step, uint32_t first)
{
    OHCI_ISO s;
    memset(&s, 0, sizeof(s));
    IsoStart(&s, in, first);
    uint32_t next = first + 4u, taken = 0u, expect = next, rnd = 12345u + step;
    while (taken < 3000u) {
        rnd = rnd * 1103515245u + 12345u;
        /* The driver comes late now and then, but before the ring has run dry. */
        const uint32_t frames = 1u + (rnd >> 16) % (30u * step);
        while (!OhciIsoFull(&s)) {
            const uint32_t td = OhciIsoNext(&s), len = in ? ISO_MPS : PacketLen(next);
            uint8_t *data = g_hc.Buf + OhciIsoOffset(&s, td);
            for (uint32_t i = 0u; !in && i < len; ++i) data[i] = PacketByte(next, i);
            OhciIsoPush(&s, next, len, (td & 7u) == 7u);
            next += step;
        }
        for (uint32_t f = 0u; f < frames; ++f) HcFrame();
        uint32_t td, cc, size;
        while (OhciIsoPeek(&s, g_hc.Frame, &td, &cc, &size)) {
            /* The frame has only just begun: its packet may be under way. */
            assert((int32_t)(g_hc.Frame - expect) > 0);
            assert(cc == OHCI_TD_CC_NOERROR);
            if (in) {
                assert(size == PacketLen(expect));
                for (uint32_t i = 0u; i < size; ++i) assert(g_hc.Buf[OhciIsoOffset(&s, td) + i] == PacketByte(expect, i));
            }
            expect += step;
            ++taken;
            OhciIsoPop(&s);
        }
    }
    assert(g_hc.Late == 0u);
}

static void TestIso(void)
{
    assert(sizeof(OHCI_ISO_TD) == 32u);
    assert(OhciIsoFrameStep(0u) == 1u && OhciIsoFrameStep(1u) == 1u && OhciIsoFrameStep(4u) == 8u);
    assert(OhciIsoFrameStep(8u) == 128u && OhciIsoFrameStep(9u) == 0u && OhciIsoFrameStep(255u) == 0u);
    assert(OhciIsoSlotBytes(0u) == 16u && OhciIsoSlotBytes(9u) == 16u && OhciIsoSlotBytes(17u) == 32u);
    assert(OhciIsoSlotBytes(192u) == 256u && OhciIsoSlotBytes(1023u) == 1024u && OhciIsoSlotBytes(1024u) == 0u);
    /* A full ring and the farthest start are inside half the range of the frame number. */
    assert(OHCI_ISO_TDS * OHCI_ISO_MAX_STEP + 1024u < 32768u);

    /* Across the end of the 16-bit frame number, too. */
    for (uint32_t step = 1u; step <= OHCI_ISO_MAX_STEP; step <<= 1) {
        TestIsoStream(true, step, 65000u);
        TestIsoStream(false, step, 65000u);
    }

    OHCI_ISO s;
    memset(&s, 0, sizeof(s));
    uint32_t td, cc, size;

    /* The controller misses frames 104 to 106: these packets are late, the others are not. */
    IsoStart(&s, true, 100u);
    for (uint32_t f = 102u; f < 112u; ++f) OhciIsoPush(&s, f, ISO_MPS, true);
    for (uint32_t f = 0u; f < 3u; ++f) HcFrame();
    g_hc.Stall = 3;
    for (uint32_t f = 0u; f < 10u; ++f) HcFrame();
    for (uint32_t f = 102u; f < 112u; ++f) {
        assert(OhciIsoPeek(&s, g_hc.Frame, &td, &cc, &size));
        const bool late = f >= 104u && f <= 106u;
        assert(cc == (late ? OHCI_TD_CC_NOTACCESSED_HI : OHCI_TD_CC_NOERROR));
        assert(size == (late ? 0u : PacketLen(f)));
        OhciIsoPop(&s);
    }
    assert(!s.Count && !OhciIsoPeek(&s, g_hc.Frame, &td, &cc, &size));

    /* Less room than the device sends. */
    uint32_t big = g_hc.Frame + 3u;
    while (PacketLen(big) <= 10u) ++big;
    OhciIsoPush(&s, big, 10u, true);
    while (s.Count && !OhciIsoPeek(&s, g_hc.Frame, &td, &cc, &size)) HcFrame();
    assert(cc == OHCI_TD_CC_DATAOVERRUN);
    OhciIsoPop(&s);

    /* Not retired yet, or only in part. */
    IsoStart(&s, true, 10u);
    OhciIsoPush(&s, 12u, ISO_MPS, true);
    assert(!OhciIsoPeek(&s, 20u, &td, &cc, &size));
    g_hc.Td[0].Control &= 0x0FFFFFFFu;
    assert(!OhciIsoPeek(&s, 20u, &td, &cc, &size));         /* the ED is still there */
    g_hc.Ed.HeadP = ISO_TD_PA + 32u;
    assert(!OhciIsoPeek(&s, 12u, &td, &cc, &size));         /* its frame is not over */
    assert(OhciIsoPeek(&s, 13u, &td, &cc, &size) && cc == OHCI_TD_CC_NOTACCESSED_HI);

    /* Taken away and started again. */
    IsoStart(&s, true, 10u);
    for (uint32_t f = 500u; !OhciIsoFull(&s); ++f) OhciIsoPush(&s, f, ISO_MPS, true);
    g_hc.Ed.Control |= OHCI_ED_SKIP;
    HcFrame();
    OhciIsoReset(&s);
    g_hc.Ed.Control &= ~OHCI_ED_SKIP;
    OhciIsoPush(&s, 14u, ISO_MPS, true);
    for (uint32_t f = 0u; f < 5u; ++f) HcFrame();
    assert(OhciIsoPeek(&s, g_hc.Frame, &td, &cc, &size) && cc == OHCI_TD_CC_NOERROR && size == PacketLen(14u));

    /* The frame clock: wraps, long pauses, a coarse clock, a controller reset. */
    OHCI_FRAME_CLOCK k;
    memset(&k, 0, sizeof(k));
    uint64_t real = 65530u;
    uint32_t base = OhciFrameNow(&k, (uint32_t)real, real * 10000u);
    assert(base == 65530u);
    for (uint32_t i = 1u; i < 2000u; ++i) {
        real += i * 97u;
        const uint64_t coarse = real / 16u * 16u;
        assert(OhciFrameNow(&k, (uint32_t)real, coarse * 10000u) == (uint32_t)real);
    }
    const uint32_t before = k.Frame, after = OhciFrameNow(&k, 3u, (real + 20u) * 10000u);
    assert((int32_t)(after - before) >= 0 && (after & 0xFFFFu) == 3u);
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
    TestIso();
    printf("test_ohci_hw PASS\n");
    return 0;
}

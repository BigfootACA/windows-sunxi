/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gmac_core.h"
#include "gmac_drain.h"
#include "gmac_media.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { Control = 0x04, IntStatus = 0x08, MdioCommand = 0x48, MdioData = 0x4c, TxStatus = 0xb0 };

typedef struct {
    GMAC_U32 Reg[0xd4 / 4];
    GMAC_U16 Phy[32];
    unsigned Steps, Releases, Acquires, MdioWrites, LastMdio, IrqAck;
    unsigned Delay, BmsrReads;
    int MdioStuck, DmaStuck, ResetStuck;
} MOCK;

static GMAC_U32 Read(void *context, GMAC_U32 offset)
{
    MOCK *mock = context;
    assert(offset < sizeof(mock->Reg) && !(offset % 4));
    return mock->Reg[offset / 4];
}

static void Write(void *context, GMAC_U32 offset, GMAC_U32 value)
{
    MOCK *mock = context;
    assert(offset < sizeof(mock->Reg) && !(offset % 4));
    if (offset == IntStatus) {
        mock->IrqAck = value;
        mock->Reg[offset / 4] &= ~value;
        return;
    }
    if (offset == MdioCommand) {
        assert(!(mock->Reg[offset / 4] & 1) && (value & 3) == 1);
        mock->LastMdio = value;
        ++mock->MdioWrites;
        mock->Delay = 2;
    }
    mock->Reg[offset / 4] = value;
}

static void Step(void *context)
{
    MOCK *mock = context;
    ++mock->Steps;
    if (!mock->DmaStuck) mock->Reg[TxStatus / 4] = 0;
    if (!mock->ResetStuck) mock->Reg[Control / 4] &= ~1u;
    if (!mock->MdioStuck && mock->Delay && --mock->Delay == 0) {
        const unsigned reg = (mock->LastMdio >> 4) & 31;
        mock->Reg[MdioData / 4] = mock->Phy[reg];
        if (reg == 1 && mock->BmsrReads++ == 0) mock->Reg[MdioData / 4] &= ~4u;
        mock->Reg[MdioCommand / 4] &= ~1u;
    }
}

static void Release(void *context)
{
    ++((MOCK *)context)->Releases;
}

static void Acquire(void *context)
{
    ++((MOCK *)context)->Acquires;
}

static GMAC_CSR_IO MakeIo(MOCK *mock)
{
    const GMAC_CSR_IO io = { mock, Read, Write, Step };
    return io;
}

static void TestCandidate(void)
{
    GMAC_PLATFORM p = { GMAC_A5E_MMIO_BASE, GMAC_A5E_MMIO_BASE, GMAC_A5E_MMIO_LENGTH,
        GMAC_A5E_GSIV, 200000000, { 2, 0, 0, 0, 0, 1 }, GMAC_A5E_PHY, 0, 0 };
    GMAC_U32 clock = 4;
    assert(GmacValidPlatform(&p));
    p.RawMmio = 0x04510000;
    assert(!GmacValidPlatform(&p));
    p.RawMmio = GMAC_A5E_MMIO_BASE;
    p.RawGsiv = 79;
    assert(!GmacValidPlatform(&p));
    p.RawGsiv = GMAC_A5E_GSIV;
    p.Mac[0] = 1;
    assert(!GmacValidPlatform(&p));
    p.Mac[0] = 0;
    p.Mac[5] = 0;
    assert(!GmacValidPlatform(&p));
    assert(!GmacMdioClock(0, &clock));
    assert(GmacMdioClock(40000000, &clock) && clock == 0);
    assert(GmacMdioClock(40000001, &clock) && clock == 1);
    assert(GmacMdioClock(80000001, &clock) && clock == 2);
    assert(GmacMdioClock(160000001, &clock) && clock == 3);
    assert(!GmacMdioClock(320000001, &clock));
}

static void TestCsr(void)
{
    MOCK mock = {0};
    const GMAC_CSR_IO io = MakeIo(&mock);
    GMAC_U16 value;
    GMAC_U32 bits;
    GMAC_LINK link;
    mock.Phy[2] = 0x4f51;
    mock.Phy[3] = 0xe91b;
    mock.Phy[0] = 0x1000;
    mock.Phy[1] = 0x0124;
    mock.Phy[4] = 0x01e1;
    mock.Phy[5] = 0x01e1;
    mock.Phy[9] = 0x0200;
    mock.Phy[10] = 0x3800;
    assert(GmacMdioRead(&io, 3, 1, 2, &value) == GmacOk && value == 0x4f51);
    assert(mock.LastMdio == 0x301021 && mock.Steps == 2);
    assert(GmacMdioRead(&io, 3, 2, 2, &value) == GmacInvalid);
    assert(GmacReadLink(&io, 3, &link) == GmacOk && link.Mbps == 1000 && link.FullDuplex);
    assert(GmacLinkControl(&link, &bits) && bits == 1);
    mock.Phy[10] = 0;
    assert(GmacReadLink(&io, 3, &link) == GmacOk && link.Mbps == 100 && link.FullDuplex);
    assert(GmacLinkControl(&link, &bits) && bits == 13);
    mock.Phy[5] = 0x0021;
    assert(GmacReadLink(&io, 3, &link) == GmacOk && link.Mbps == 10 && !link.FullDuplex);
    assert(GmacLinkControl(&link, &bits) && bits == 8);
    mock.Phy[1] &= (GMAC_U16)~4u;
    assert(GmacReadLink(&io, 3, &link) == GmacEmpty && !link.Mbps);
    mock.Phy[3] = 0xe91a;
    assert(GmacReadLink(&io, 3, &link) == GmacFailed);
    mock.MdioStuck = 1;
    assert(GmacMdioRead(&io, 3, 1, 2, &value) == GmacTimedOut && !value);
    const unsigned writes = mock.MdioWrites;
    assert(GmacMdioRead(&io, 3, 1, 2, &value) == GmacTimedOut && mock.MdioWrites == writes);
    mock.Reg[IntStatus / 4] = 0x80010501u;
    assert(GmacInterruptAck(&io, 0xffffffffu) == 0x0501u);
    assert(mock.IrqAck == 0x0501u && mock.Reg[IntStatus / 4] == 0x80010000u);
    mock.Reg[IntStatus / 4] = 0xffffffffu;
    mock.IrqAck = 0;
    assert(GmacInterruptAck(&io, 0xffffffffu) == 0 && mock.IrqAck == 0);
    mock.Reg[IntStatus / 4] = 0;
    mock.Reg[MdioCommand / 4] = 0xffffffffu;
    const unsigned busSteps = mock.Steps;
    assert(GmacMdioRead(&io, 3, 1, 2, &value) == GmacTimedOut && mock.Steps == busSteps);
    mock.Reg[MdioCommand / 4] = 0;
    mock.DmaStuck = 1;
    mock.Reg[TxStatus / 4] = 6;
    const unsigned steps = mock.Steps;
    assert(GmacStopDma(&io) == GmacTimedOut && mock.Steps - steps == 128);
    mock.DmaStuck = 0;
    assert(GmacStopDma(&io) == GmacOk);
}

static void TestRings(void)
{
    MOCK mock = {0};
    const GMAC_CSR_IO io = MakeIo(&mock);
    const GMAC_DMA_ORDER order = { &mock, Release, Acquire };
    const GMAC_DMA_LAYOUT txLayout = { 0x1000, 0x10000 };
    const GMAC_DMA_LAYOUT rxLayout = { 0x2000, 0x40000 };
    const GMAC_DMA_LAYOUT wrap = { 0xfffffc10u, 0x40000 };
    GMAC_DESCRIPTOR tx[GMAC_RING_SLOTS + 1] = {0}, rx[GMAC_RING_SLOTS] = {0};
    GMAC_RINGS rings = {0};
    GMAC_U64 id;
    GMAC_U32 bytes;
    GMAC_TICKET stale, current;
    GMAC_RESULT wire;
    GMAC_RX_FAULT fault;
    assert(GmacBindRings(&rings, tx, NULL, &txLayout, &rxLayout, &order, &io) == GmacInvalid);
    assert(GmacBindRings(&rings, NULL, rx, &txLayout, &rxLayout, &order, &io) == GmacInvalid);
    assert(GmacBindRings(&rings, tx, rx, &txLayout, &wrap, &order, &io) == GmacInvalid);
    assert(GmacBindRings(&rings, tx, rx, &txLayout, &txLayout, &order, &io) == GmacInvalid);
    assert(GmacBindRings(&rings, tx, tx + 1, &txLayout, &rxLayout, &order, &io) == GmacInvalid);
    mock.Reg[TxStatus / 4] = 1;
    assert(GmacBindRings(&rings, tx, rx, &txLayout, &rxLayout, &order, &io) == GmacBusy);
    assert(tx[0].Next == 0 && rx[0].Status == 0);
    mock.Reg[TxStatus / 4] = 0;
    assert(GmacBindRings(&rings, tx, rx, &txLayout, &rxLayout, &order, &io) == GmacOk);
    assert(tx[0].Next == 0x1010 && tx[GMAC_RING_SLOTS - 1].Next == 0x1000);
    assert(rx[0].Status == 0x80000000u && rx[0].Control == 2044 && mock.Releases == 2);
    assert(GmacTxQueue(&rings, 59, 1) == GmacInvalid);
    for (GMAC_U64 i = 1; i <= GMAC_RING_SLOTS; ++i) assert(GmacTxQueue(&rings, 60, i) == GmacOk);
    assert(tx[0].Control == 0xe000003cu && tx[0].Status == 0x80000000u);
    assert(GmacTxQueue(&rings, 60, 500) == GmacBusy);
    assert(GmacTxCancel(&rings, 1) == GmacOk);
    assert(GmacTxComplete(&rings, &id, &wire) == GmacBusy && !id && wire == GmacEmpty);
    tx[0].Status = 0;
    assert(GmacTxComplete(&rings, &id, &wire) == GmacCancelled && id == 1 && wire == GmacOk);
    tx[1].Status = 2;
    assert(GmacTxComplete(&rings, &id, &wire) == GmacFailed && id == 2 && wire == GmacFailed);
    assert(GmacTxQueue(&rings, 60, 3) == GmacInvalid);
    assert(GmacTxQueue(&rings, 60, 100) == GmacOk && tx[0].Status == 0x80000000u);
    assert(GmacRxPeek(&rings, &stale, &bytes, &fault) == GmacEmpty);
    rx[0].Status = 0x00400300u;
    assert(GmacRxPeek(&rings, &stale, &bytes, &fault) == GmacOk && bytes == 60 && stale.Slot == 0);
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacBusy);
    assert(GmacRxReturn(&rings, &stale) == GmacOk);
    rx[1].Status = 0x00400200u;
    rx[2].Status = 0x00400100u;
    rx[3].Status = 0x00400302u;
    rx[4].Status = 0x05f30300u;
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacDropped && fault == GmacRxNoFault);
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacDropped && fault == GmacRxDiscardedFrame);
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacDropped && fault == GmacRxErroredFrame);
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacDropped && fault == GmacRxErroredFrame);
    rx[5].Status = 0x05f20300u;
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacOk && bytes == 1518);
    assert(GmacRxReturn(&rings, &stale) == GmacInvalid);
    GmacCloseAdmission(&rings);
    assert(GmacTxQueue(&rings, 60, 500) == GmacBusy);
    assert(GmacRxReturn(&rings, &current) == GmacOk && rx[5].Status != 0x80000000u);
    assert(GmacResetStopped(&rings, &io) == GmacBusy && !mock.Reg[Control / 4]);
    mock.Reg[TxStatus / 4] = 6;
    assert(GmacAbortStopped(&rings, &io, &id) == GmacBusy && !id);
    assert(GmacStopDma(&io) == GmacOk);
    for (GMAC_U64 i = 3; i <= GMAC_RING_SLOTS; ++i)
        assert(GmacAbortStopped(&rings, &io, &id) == GmacCancelled && id == i);
    assert(GmacAbortStopped(&rings, &io, &id) == GmacCancelled && id == 100);
    assert(GmacAbortStopped(&rings, &io, &id) == GmacEmpty && !id);
    mock.ResetStuck = 1;
    assert(GmacResetStopped(&rings, &io) == GmacTimedOut);
    mock.ResetStuck = 0;
    assert(GmacResetStopped(&rings, &io) == GmacOk);
    assert(GmacBindRings(&rings, tx, rx, &txLayout, &rxLayout, &order, &io) == GmacOk);
    rx[0].Status = 0x00400300u;
    assert(GmacRxPeek(&rings, &current, &bytes, &fault) == GmacOk);
    assert(GmacRxReturn(&rings, &stale) == GmacInvalid);
    assert(GmacRxReturn(&rings, &current) == GmacOk);
    assert(GmacTxQueue(&rings, 60, 110) == GmacOk);
    assert(GmacAbortFenced(&rings, &id) == GmacBusy && !id);
    GmacCloseAdmission(&rings);
    // This branch is used only after the driver independently fences DMA.
    assert(GmacAbortFenced(&rings, &id) == GmacCancelled && id == 110);
    assert(GmacAbortFenced(&rings, &id) == GmacEmpty && !id);
}

static void TestNdisRundown(void)
{
    GMAC_DRAIN state = { .Phase = GmacRunning, .Sends = 2, .Receives = 1, .Upcalls = 1 };
    GmacOpenPause(&state);
    GmacDrainBegin(&state);
    assert(!GmacClosePauseCallback(&state, 0));
    assert(!GmacDrainReady(&state) && !GmacDrainCanRelease(&state));
    // DMA timeout cannot grant ownership of a descriptor or release backing.
    assert(!GmacDrainClaimPause(&state) && state.Pause == GmacPausePending);
    state.DmaSafe = 1;
    assert(!GmacDrainClaimPause(&state));
    state.Sends = 0;
    assert(!GmacDrainClaimPause(&state));
    // Inline Return while NdisMIndicateReceiveNetBufferLists still runs.
    state.Receives = 0;
    assert(!GmacDrainClaimPause(&state));
    state.Upcalls = 0;
    assert(GmacDrainClaimPause(&state) && GmacDrainCanRelease(&state));
    assert(!GmacDrainClaimPause(&state));
    // The reset worker's generation loses its right to restart after Pause.
    state.Phase = GmacRunning;
    const GMAC_U64 resetting = GmacRunIntent(&state, 1);
    assert(GmacRunAllowed(&state, resetting));
    GmacOpenPause(&state);
    GmacDrainBegin(&state);
    assert(!GmacRunAllowed(&state, resetting));
    assert(!GmacClosePauseCallback(&state, 1));
    // A failed fence retires the copied NBLs, but not their DMA backing.
    assert(GmacDrainClaimPause(&state) && GmacDrainCanRelease(&state));
    assert(!GmacDrainCanFreeDma(&state) && !GmacDrainClaimPause(&state));
    state.DmaSafe = 1;
    assert(GmacDrainCanFreeDma(&state));
    const GMAC_U64 resumed = GmacRunIntent(&state, 1);
    assert(GmacRunAllowed(&state, resumed) && !GmacRunAllowed(&state, resetting));
}

static void TestPauseDuringResetFinalDecision(void)
{
    GMAC_DRAIN state = { .Phase = GmacRunning, .Receives = 1 };
    const GMAC_U64 reset = GmacRunIntent(&state, 1);
    GmacOpenPause(&state);
    GmacDrainBegin(&state);

    // Reset has stopped or returned before MiniportPause chooses its status.
    // Neither the stale-reset path nor the rejected-start cleanup may steal
    // the Paused transition from the still-active MiniportPause callback.
    assert(!GmacRunAllowed(&state, reset));
    GmacSetPausedWithoutRequest(&state);
    assert(state.Phase == GmacDraining && state.Pause == GmacPauseInCallback);
    assert(!GmacDrainClaimPause(&state));

    // An RX loan is still outstanding. Publish PENDING at the return
    // decision and permit exactly one completion when the loan is returned.
    assert(!GmacClosePauseCallback(&state, 0));
    GmacSetPausedWithoutRequest(&state);
    assert(state.Phase == GmacDraining && state.Pause == GmacPausePending);
    assert(!GmacDrainClaimPause(&state));
    state.Receives = 0;
    assert(GmacDrainClaimPause(&state));
    assert(state.Phase == GmacPaused && !GmacDrainClaimPause(&state));

    // The same race with a reentrant Return before the final decision
    // completes synchronously on the MiniportPause return path instead.
    state.Phase = GmacRunning;
    state.Receives = 1;
    GmacOpenPause(&state);
    GmacDrainBegin(&state);
    GmacSetPausedWithoutRequest(&state);
    state.Receives = 0;
    assert(!GmacDrainClaimPause(&state));
    assert(GmacClosePauseCallback(&state, 0));
    assert(state.Phase == GmacPaused && !GmacDrainClaimPause(&state));
}

static void TestMedia(void)
{
    const GMAC_U8 directed[] = { 2, 0, 0, 0, 0, 1 };
    const GMAC_U8 multicast[] = { 1, 0, 94, 0, 0, 1 };
    const GMAC_U8 broadcast[] = { 255, 255, 255, 255, 255, 255 };
    GMAC_MEDIA_COUNTERS counters = {0};
    const GMAC_LINK down = {0}, up = {100, 1}, different = {100, 0};
    assert(GmacAddressKind(directed) == GmacDirected);
    assert(GmacAddressKind(multicast) == GmacMulticast);
    assert(GmacAddressKind(broadcast) == GmacBroadcast);
    GmacCountFrame(&counters, GmacDirected, 60);
    GmacCountFrame(&counters, GmacMulticast, 1518);
    GmacCountFrame(&counters, GmacBroadcast, 100);
    assert(GmacMediaSum(counters.Packets) == 3);
    assert(GmacMediaSum(counters.Octets) == 1678);
    assert(!GmacCounterBytes(3) && GmacCounterBytes(4) == 4 && GmacCounterBytes(7) == 4);
    assert(GmacCounterBytes(8) == 8 && GmacCounterBytes(128) == 8);
    assert(GmacSameLink(&up, &up) && GmacSameLink(&down, &down));
    assert(!GmacSameLink(&up, &different) && !GmacSameLink(&up, &down));
}

typedef struct {
    GMAC_U32 MacConfig;
    GMAC_U32 PacketFilter;
    GMAC_U32 MdioAddr;
    GMAC_U32 MdioData;
    GMAC_U32 DmaMode;
    GMAC_U32 DmaDebug0;
    GMAC_U32 TxCtrl;
    GMAC_U32 RxCtrl;
    GMAC_U32 IrqEnable;
    GMAC_U32 Status;
    GMAC_U16 Phy[32];
    unsigned Steps, Releases, Acquires, Delay, BmsrReads;
    int BusFault;
    GMAC_U32 FaultReg;
} EQOS_MOCK;

static GMAC_U32 EqosMockRead(void *context, GMAC_U32 offset)
{
    EQOS_MOCK *m = context;
    if (m->BusFault || (m->FaultReg != 0xffffffffu && m->FaultReg == offset))
        return 0xffffffffu;
    switch (offset) {
    case 0x0000: return m->MacConfig;
    case 0x0008: return m->PacketFilter;
    case 0x0200: return m->MdioAddr;
    case 0x0204: return m->MdioData;
    case 0x1000: return m->DmaMode;
    case 0x100c: return m->DmaDebug0;
    case 0x1104: return m->TxCtrl;
    case 0x1108: return m->RxCtrl;
    case 0x1134: return m->IrqEnable;
    case 0x1160: return m->Status;
    default: assert(0); return 0;
    }
}

static void EqosMockWrite(void *context, GMAC_U32 offset, GMAC_U32 value)
{
    EQOS_MOCK *m = context;
    switch (offset) {
    case 0x0000: m->MacConfig = value; break;
    case 0x0008: m->PacketFilter = value; break;
    case 0x0200:
        m->MdioAddr = value;
        if (value & 1u) m->Delay = 2;
        break;
    case 0x0204: m->MdioData = value; break;
    case 0x1000: m->DmaMode = value; break;
    case 0x1104: m->TxCtrl = value; break;
    case 0x1108: m->RxCtrl = value; break;
    case 0x1134: m->IrqEnable = value; break;
    case 0x1160: m->Status &= ~value; break;
    default: assert(0); break;
    }
}

static void EqosMockStep(void *context)
{
    EQOS_MOCK *m = context;
    ++m->Steps;
    m->DmaMode &= ~1u;
    if (m->Delay && --m->Delay == 0) {
        const unsigned reg = (m->MdioAddr >> 16) & 31u;
        m->MdioData = m->Phy[reg];
        if (reg == 1 && m->BmsrReads++ == 0) m->MdioData &= ~4u;
        m->MdioAddr &= ~1u;
    }
}

static void EqosRelease(void *context) { ++((EQOS_MOCK *)context)->Releases; }
static void EqosAcquire(void *context) { ++((EQOS_MOCK *)context)->Acquires; }

static void TestEqos(void)
{
    GMAC_PLATFORM p = { 0x04500000, 0x04500000, 0x8000, 204, 0,
        { 0x02, 0x95, 0xb0, 0xe7, 0xe6, 0x44 }, 1, 4, 1 };
    EQOS_MOCK m = { .FaultReg = 0xffffffffu };
    const GMAC_CSR_IO io = { &m, EqosMockRead, EqosMockWrite, EqosMockStep };
    const GMAC_DMA_ORDER order = { &m, EqosRelease, EqosAcquire };
    const GMAC_DMA_LAYOUT txLayout = { 0x1000, 0x10000 };
    const GMAC_DMA_LAYOUT rxLayout = { 0x2000, 0x40000 };
    GMAC_DESCRIPTOR tx[GMAC_RING_SLOTS] = {0}, rx[GMAC_RING_SLOTS] = {0};
    GMAC_RINGS rings = {0};
    GMAC_LINK link;
    GMAC_TICKET ticket;
    GMAC_U64 id;
    GMAC_U32 bytes;
    GMAC_RESULT wire;
    GMAC_RX_FAULT fault;
    GMAC_U16 mdioVal;

    assert(GmacValidPlatform(&p));
    p.PhyAddr = 32;
    assert(!GmacValidPlatform(&p));
    p.PhyAddr = 1;
    p.CsrClockRange = 16;
    assert(!GmacValidPlatform(&p));
    p.CsrClockRange = 4;

    m.Phy[2] = 0x7b74;
    m.Phy[3] = 0x4412;
    m.Phy[1] = 0x0124;
    m.Phy[4] = 0x01e1;
    m.Phy[5] = 0x01e1;
    m.Phy[9] = 0x0200;
    m.Phy[10] = 0x3800;
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacOk && link.Mbps == 1000 && link.FullDuplex);
    // 1000BASE-T requires both local and remote receiver status bits (0x3000).
    m.Phy[10] = 0x2800;
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacEmpty && !link.Mbps);
    m.Phy[10] = 0x1800;
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacEmpty && !link.Mbps);
    m.Phy[10] = 0x0800;
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacEmpty && !link.Mbps);
    m.Phy[10] = 0xb800; // Master/slave config fault
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacEmpty && !link.Mbps);
    m.Phy[9] = 0x0300;
    m.Phy[10] = 0x3400; // 1000BASE-T half-duplex with both receivers OK
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacOk && link.Mbps == 1000 && !link.FullDuplex);
    m.Phy[10] = 0;
    assert(GmacEqosReadLink(&io, 4, 1, &link) == GmacOk && link.Mbps == 100 && link.FullDuplex);

    // Dead MMIO bus (0xffffffff) must fail fast without spinning or claiming IRQs.
    m.BusFault = 1;
    const unsigned stepsBefore = m.Steps;
    assert(GmacEqosMdioRead(&io, 4, 1, 2, &mdioVal) == GmacTimedOut && m.Steps == stepsBefore);
    assert(GmacEqosInterruptAck(&io) == 0);
    assert(GmacEqosStopDma(&io) == GmacFailed && m.Steps == stepsBefore);
    m.BusFault = 0;

    // 100M-FD bits (0xe003) match (0xffffffff & 0xe003): verify bus-fault detection.
    link.Mbps = 100;
    link.FullDuplex = 1;
    m.FaultReg = 0x1104;
    assert(GmacEqosProgramLink(&io, &link) == GmacFailed);
    m.FaultReg = 0x1108;
    assert(GmacEqosProgramLink(&io, &link) == GmacFailed);
    m.FaultReg = 0xffffffffu;
    assert(GmacEqosProgramLink(&io, &link) == GmacOk && (m.MacConfig & 0xe003u) == 0xe003u);

    // Packet filter programming (normal PM vs promiscuous PM|PR).
    GmacEqosProgramFilter(&io, 0);
    assert(m.PacketFilter == 0x10u);
    GmacEqosProgramFilter(&io, 1);
    assert(m.PacketFilter == 0x11u);
    GmacEqosProgramFilter(NULL, 1);

    // Suspended TX/RX DMA states (TPS0=6, RPS0=4) with ST=0, SR=0 must be accepted as stopped.
    m.MacConfig = 3;
    m.TxCtrl = 1;
    m.RxCtrl = 1;
    m.IrqEnable = 0xc0c1u;
    m.Status = 0xc4c4u;
    m.DmaDebug0 = 0x00006400u;
    assert(GmacEqosStopDma(&io) == GmacOk);
    assert(m.IrqEnable == 0 && !(m.MacConfig & 3u) && !(m.TxCtrl & 1u) && !(m.RxCtrl & 1u));

    rings.Eqos = 1;
    assert(GmacBindRings(&rings, tx, rx, &txLayout, &rxLayout, &order, &io) == GmacOk);
    assert((rx[0].Next & 0xc1000000u) == 0xc1000000u && rx[0].Status == 0x40000u);
    for (GMAC_U64 i = 1; i < GMAC_RING_SLOTS; ++i) assert(GmacTxQueue(&rings, 60, i) == GmacOk);
    assert(GmacTxQueue(&rings, 60, 500) == GmacBusy);
    assert(GmacTxCancel(&rings, 2) == GmacOk);
    tx[0].Next = 0;
    assert(GmacTxComplete(&rings, &id, &wire) == GmacOk && id == 1 && wire == GmacOk);
    tx[1].Next = 0x00008000u; // ES + cancelled
    assert(GmacTxComplete(&rings, &id, &wire) == GmacCancelled && id == 2 && wire == GmacFailed);
    tx[2].Next = 0x00008000u; // ES only
    assert(GmacTxComplete(&rings, &id, &wire) == GmacFailed && id == 3 && wire == GmacFailed);

    // EQoS RX: valid, CTXT, multi-descriptor jumbo, errored jumbo, truncated recovery, runt/oversize/VLAN.
    rx[0].Next = 0x30000040u; // FD|LD, 64 bytes (FCS already stripped)
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacOk && bytes == 64 && ticket.Slot == 0);
    assert(GmacRxReturn(&rings, &ticket) == GmacOk);
    assert((rx[0].Next & 0xc1000000u) == 0xc1000000u);

    // Context descriptor -> GmacDropped, NoFault.
    rx[1].Next = 0x40000000u;
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxNoFault);
    // 3-segment jumbo frame: FD only, middle, LD only -> counted once as DiscardedFrame.
    rx[2].Next = 0x20000800u; // FD=1, LD=0
    rx[3].Next = 0x00000800u; // FD=0, LD=0
    rx[4].Next = 0x10000100u; // FD=0, LD=1
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxNoFault);
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxNoFault);
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxDiscardedFrame);
    // 2-segment jumbo with ES on LD -> counted once as ErroredFrame.
    rx[5].Next = 0x20000800u; // FD=1, LD=0
    rx[6].Next = 0x10008100u; // FD=0, LD=1, ES=1
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxNoFault);
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxErroredFrame);
    // Truncated frame (FD=1,LD=0) followed by fresh valid FD|LD frame must count
    // the truncated frame as DiscardedFrame AND deliver the fresh valid frame.
    rx[7].Next = 0x20000040u; // FD=1, LD=0 (truncated)
    rx[8].Next = 0x300005eeu; // FD|LD, 1518 bytes (max 802.1Q VLAN frame)
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxNoFault);
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxDiscardedFrame);
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacOk && bytes == 1518 && ticket.Slot == 8);
    assert(GmacRxReturn(&rings, &ticket) == GmacOk);
    // Runt (59 bytes) and oversize (1519 bytes) single-descriptor frames -> ErroredFrame.
    rx[9].Next = 0x3000003bu;  // 59 bytes
    rx[10].Next = 0x300005efu; // 1519 bytes
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxErroredFrame);
    assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacDropped && fault == GmacRxErroredFrame);
    // Wrap around the entire 64-slot RX ring to verify index wrapping and barriers.
    const unsigned acqBefore = m.Acquires, relBefore = m.Releases;
    for (unsigned s = 11; s < 11 + GMAC_RING_SLOTS; ++s) {
        GMAC_U32 idx = s % GMAC_RING_SLOTS;
        rx[idx].Next = 0x3000003cu; // 60 bytes
        assert(GmacRxPeek(&rings, &ticket, &bytes, &fault) == GmacOk && bytes == 60 && ticket.Slot == idx);
        assert(GmacRxReturn(&rings, &ticket) == GmacOk);
    }
    assert(m.Acquires - acqBefore == GMAC_RING_SLOTS && m.Releases - relBefore == GMAC_RING_SLOTS);

    m.Status = 0x0000c4c4u;
    assert(GmacEqosInterruptAck(&io) == 0x0000c0c0u && (m.Status & 0xc0c0u) == 0);

    GmacCloseAdmission(&rings);
    while (GmacAbortStopped(&rings, &io, &id) == GmacCancelled) {}
    m.FaultReg = 0x1000;
    const unsigned resetSteps = m.Steps;
    assert(GmacEqosResetStopped(&rings, &io) == GmacFailed && m.Steps == resetSteps);
    m.FaultReg = 0xffffffffu;
    assert(GmacEqosResetStopped(&rings, &io) == GmacOk);
}

int main(void)
{
    TestCandidate();
    TestCsr();
    TestRings();
    TestNdisRundown();
    TestPauseDuringResetFinalDecision();
    TestMedia();
    TestEqos();
    puts("A5E + EQoS GMAC0 candidate, descriptor rings, Clause-22, IRQ and NDIS rundown: PASS");
    return 0;
}

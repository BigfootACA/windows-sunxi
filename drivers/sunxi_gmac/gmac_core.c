/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef SUNXI_GMAC_KERNEL
#include <ntddk.h>
typedef ULONG_PTR GMAC_PTR;
#else
#include <stdint.h>
typedef uintptr_t GMAC_PTR;
#endif
#include "gmac_core.h"

#define BIT(n) ((GMAC_U32)1u << (n))
#define DMA_OWN BIT(31)
#define DMA_RUNNING (BIT(30) | BIT(31))
#define RX_BOUNDARY (BIT(9) | BIT(8))
// Address filter mismatch is not a wire error. Filter by destination in NDIS.
#define RX_ERRORS (BIT(14) | BIT(11) | BIT(6) | BIT(4) | BIT(3) | BIT(1))
#define TX_ERRORS (BIT(16) | BIT(14) | BIT(12) | BIT(10) | BIT(9) | BIT(8) | BIT(2) | BIT(1))

enum {
    CsrControl = 0x04,
    CsrInterrupt = 0x08,
    CsrInterruptEnable = 0x0c,
    CsrTxControl = 0x10,
    CsrTxDma = 0x14,
    CsrRxControl = 0x24,
    CsrRxDma = 0x28,
    CsrMdioCommand = 0x48,
    CsrMdioData = 0x4c,
    CsrTxDmaState = 0xb0,
    CsrRxDmaState = 0xc0,
    CsrLocalIrq = 0x3f3f,
    PollLimit = 128
};

enum {
    EqosMacConfig = 0x0000,
    EqosMacPacketFilter = 0x0008,
    EqosMacMdioAddr = 0x0200,
    EqosMacMdioData = 0x0204,
    EqosDmaMode = 0x1000,
    EqosDmaDebugStatus0 = 0x100c,
    EqosDmaCh0TxCtrl = 0x1104,
    EqosDmaCh0RxCtrl = 0x1108,
    EqosDmaCh0IrqEnable = 0x1134,
    EqosDmaCh0Status = 0x1160,
    EqosPollLimit = 20000
};

#define EQOS_MAC_PF_PR      BIT(0)
#define EQOS_MAC_PF_PM      BIT(4)

#define EQOS_MDIO_GB        BIT(0)
#define EQOS_MDIO_GOC_READ  (3u << 2)
#define EQOS_MDIO_CR(x)     (((x) & 0xfu) << 8)
#define EQOS_MDIO_RDA(x)    (((x) & 0x1fu) << 16)
#define EQOS_MDIO_PA(x)     (((x) & 0x1fu) << 21)

#define EQOS_TDES2_IOC      BIT(31)
#define EQOS_TDES3_OWN      BIT(31)
#define EQOS_TDES3_FD       BIT(29)
#define EQOS_TDES3_LD       BIT(28)
#define EQOS_TDES3_ES       BIT(15)

#define EQOS_RDES3_OWN      BIT(31)
#define EQOS_RDES3_IOC      BIT(30)
#define EQOS_RDES3_CTXT     BIT(30)
#define EQOS_RDES3_FD       BIT(29)
#define EQOS_RDES3_LD       BIT(28)
#define EQOS_RDES3_BUF1V    BIT(24)
#define EQOS_RDES3_ES       BIT(15)
#define EQOS_RDES3_PL_MASK  0x7fffu

#define EQOS_IRQ_STATUS_MASK (BIT(15) | BIT(14) | BIT(7) | BIT(6) | BIT(0))

static GMAC_BOOL Span32(GMAC_U64 base, GMAC_U32 size)
{
    const GMAC_U64 end = 0xffffffffu;
    return base != 0 && base <= end && size != 0 && size - 1u <= end - base;
}

static GMAC_BOOL Overlap(GMAC_U64 first, GMAC_U32 size, GMAC_U64 second, GMAC_U32 other)
{
    return first < second + other && second < first + size;
}

static GMAC_BOOL DmaStopped(const GMAC_CSR_IO *io)
{
    return io && io->Read &&
        !(io->Read(io->Context, CsrTxDma) & DMA_RUNNING) &&
        !(io->Read(io->Context, CsrRxDma) & DMA_RUNNING) &&
        !(io->Read(io->Context, CsrTxDmaState) & 7u) &&
        !(io->Read(io->Context, CsrRxDmaState) & 7u);
}

GMAC_BOOL GmacMdioClock(GMAC_U32 parentHz, GMAC_U32 *selector)
{
    if (!selector || parentHz == 0) return 0;
    for (GMAC_U32 i = 0; i < 4; ++i) {
        if (parentHz <= 2500000u * (16u << i)) {
            *selector = i;
            return 1;
        }
    }
    return 0;
}

static GMAC_BOOL EqosDmaStopped(const GMAC_CSR_IO *io)
{
    GMAC_U32 dbg, tps, rps;
    if (!io || !io->Read) return 0;
    if ((io->Read(io->Context, EqosDmaCh0TxCtrl) & BIT(0)) ||
        (io->Read(io->Context, EqosDmaCh0RxCtrl) & BIT(0)))
        return 0;
    dbg = io->Read(io->Context, EqosDmaDebugStatus0);
    tps = (dbg >> 12) & 0xfu;
    rps = (dbg >> 8) & 0xfu;
    return (tps == 0u || tps == 6u) && (rps == 0u || rps == 4u);
}

GMAC_BOOL GmacValidPlatform(const GMAC_PLATFORM *platform)
{
    GMAC_U32 divider;
    GMAC_U8 any = 0;
    if (!platform || (platform->Mac[0] & 1u)) return 0;
    for (GMAC_U32 i = 0; i < 6; ++i) any |= platform->Mac[i];
    if (!any) return 0;
    if (platform->IsEqos) {
        return platform->RawMmio != 0 && platform->MmioLength >= GMAC_EQOS_MMIO_MIN &&
            platform->TranslatedMmio != 0 && (platform->TranslatedMmio % 4096u) == 0 &&
            platform->TranslatedMmio <= (~(GMAC_U64)0) - (platform->MmioLength - 1u) &&
            platform->PhyAddr < 32u && platform->CsrClockRange <= 15u;
    }
    if (platform->RawMmio != GMAC_A5E_MMIO_BASE ||
        platform->MmioLength != GMAC_A5E_MMIO_LENGTH || platform->RawGsiv != GMAC_A5E_GSIV ||
        !platform->TranslatedMmio || platform->TranslatedMmio % 4096u != 0 ||
        platform->TranslatedMmio > (~(GMAC_U64)0) - (GMAC_A5E_MMIO_LENGTH - 1u) ||
        !GmacMdioClock(platform->MdioParentHz, &divider))
        return 0;
    return 1;
}

static GMAC_BOOL WaitMdio(const GMAC_CSR_IO *io)
{
    for (GMAC_U32 i = 0; i < PollLimit; ++i) {
        GMAC_U32 reg = io->Read(io->Context, CsrMdioCommand);
        if (reg == 0xffffffffu) return 0;
        if (!(reg & 1u)) return 1;
        io->Step(io->Context);
    }
    return 0;
}

GMAC_RESULT GmacMdioRead(const GMAC_CSR_IO *io, GMAC_U32 selector, GMAC_U32 phy,
    GMAC_U32 reg, GMAC_U16 *value)
{
    if (!io || !io->Read || !io->Write || !io->Step || !value ||
        selector > 3 || phy != GMAC_A5E_PHY || reg > 31) return GmacInvalid;
    *value = 0;
    if (!WaitMdio(io)) return GmacTimedOut;
    io->Write(io->Context, CsrMdioCommand, (selector << 20) | (phy << 12) | (reg << 4) | 1u);
    if (!WaitMdio(io)) return GmacTimedOut;
    *value = (GMAC_U16)io->Read(io->Context, CsrMdioData);
    return GmacOk;
}

GMAC_RESULT GmacReadLink(const GMAC_CSR_IO *io, GMAC_U32 selector, GMAC_LINK *link)
{
    // The PHY must already be configured by firmware, including RGMII delay.
    // Clause-22 read-only link resolution. Only the schematic U14 PHY ID
    // is accepted; no probing other PHYs or programming vendor pages.
    const GMAC_U32 regs[] = {2, 3, 0, 1, 1, 4, 5, 9, 10};
    GMAC_U16 sample[sizeof(regs) / sizeof(regs[0])];
    GMAC_U16 common, finalStatus;
    GMAC_RESULT status;
    if (!link) return GmacInvalid;
    link->Mbps = 0;
    link->FullDuplex = 0;
    for (GMAC_U32 i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        GMAC_RESULT result = GmacMdioRead(io, selector, GMAC_A5E_PHY, regs[i], &sample[i]);
        if (result != GmacOk) return result;
        if (i == 1 && (((GMAC_U32)sample[0] << 16) | sample[1]) != 0x4f51e91bu)
            return GmacFailed;
        // BMSR is latch-low. Require a fresh link/autoneg-complete read.
        if (i == 4 && ((sample[2] & 0x8c00u) || !(sample[2] & 0x1000u) ||
            (sample[4] & 0x0034u) != 0x0024u))
            return GmacEmpty;
        // If Extended Status isn't supported, don't probe the GbE registers.
        if (i == 6 && !(sample[4] & 0x0100u)) {
            sample[7] = 0;
            sample[8] = 0;
            break;
        }
    }
    if ((sample[5] & 31u) != 1u || (sample[6] & 31u) != 1u || (sample[6] & 0x2000u) ||
        (sample[8] & 0x8000u)) return GmacEmpty;
    status = GmacMdioRead(io, selector, GMAC_A5E_PHY, 1, &finalStatus);
    if (status != GmacOk) return status;
    if ((finalStatus & 0x0034u) != 0x0024u) return GmacEmpty;
    common = (GMAC_U16)(sample[7] & (sample[8] >> 2));
    if (common & 0x0300u) {
        // 1000BASE-T requires both receiver status bits.
        if ((sample[8] & 0x3000u) != 0x3000u) return GmacEmpty;
        link->Mbps = 1000;
        link->FullDuplex = (common & 0x0200u) != 0;
    } else {
        common = (GMAC_U16)(sample[5] & sample[6]);
        if (common & 0x0180u) {
            link->Mbps = 100;
            link->FullDuplex = (common & 0x0100u) != 0;
        } else if (common & 0x0060u) {
            link->Mbps = 10;
            link->FullDuplex = (common & 0x0040u) != 0;
        }
    }
    return link->Mbps ? GmacOk : GmacEmpty;
}

GMAC_BOOL GmacLinkControl(const GMAC_LINK *link, GMAC_U32 *speedDuplexBits)
{
    GMAC_U32 speed;
    if (!link || !speedDuplexBits) return 0;
    switch (link->Mbps) {
    case 1000: speed = 0; break;
    case 100: speed = 12; break;
    case 10: speed = 8; break;
    default: return 0;
    }
    *speedDuplexBits = speed | (link->FullDuplex ? 1u : 0u);
    return 1;
}

static GMAC_BOOL GoodLayout(const GMAC_DMA_LAYOUT *a, const GMAC_DMA_LAYOUT *b)
{
    const GMAC_U32 descriptors = GMAC_RING_SLOTS * GMAC_DESC_BYTES;
    const GMAC_U32 buffers = GMAC_RING_SLOTS * GMAC_BUFFER_STRIDE;
    const GMAC_U64 starts[] = {a->Descriptors, a->Buffers, b->Descriptors, b->Buffers};
    const GMAC_U32 extents[] = {descriptors, buffers, descriptors, buffers};
    for (GMAC_U32 i = 0; i < 4; ++i) {
        if (starts[i] % GMAC_DESC_BYTES || !Span32(starts[i], extents[i])) return 0;
    }
    for (GMAC_U32 i = 0; i < 4; ++i) {
        for (GMAC_U32 j = i + 1; j < 4; ++j) {
            if (Overlap(starts[i], extents[i], starts[j], extents[j])) return 0;
        }
    }
    return 1;
}

static GMAC_U32 NextSlot(GMAC_U32 slot)
{
    return (slot + 1u) % GMAC_RING_SLOTS;
}

static void PrepareList(GMAC_DESCRIPTOR *list, const GMAC_DMA_LAYOUT *layout, GMAC_BOOL receive)
{
    for (GMAC_U32 i = 0; i < GMAC_RING_SLOTS; ++i) {
        list[i].Status = 0;
        list[i].Control = receive ? GMAC_RX_BUFFER_BYTES : 0;
        list[i].Buffer = (GMAC_U32)(layout->Buffers + i * GMAC_BUFFER_STRIDE);
        list[i].Next = (GMAC_U32)(layout->Descriptors + NextSlot(i) * GMAC_DESC_BYTES);
    }
}

static GMAC_BOOL ValidDescriptorRanges(const GMAC_DESCRIPTOR *tx, const GMAC_DESCRIPTOR *rx)
{
    const GMAC_U32 span = GMAC_RING_SLOTS * GMAC_DESC_BYTES;
    const GMAC_PTR txStart = (GMAC_PTR)tx;
    const GMAC_PTR rxStart = (GMAC_PTR)rx;

    return txStart % sizeof(GMAC_U32) == 0 && rxStart % sizeof(GMAC_U32) == 0 &&
        txStart <= (~(GMAC_PTR)0) - span && rxStart <= (~(GMAC_PTR)0) - span &&
        !Overlap(txStart, span, rxStart, span);
}

GMAC_RESULT GmacBindRings(GMAC_RINGS *rings, GMAC_DESCRIPTOR *tx, GMAC_DESCRIPTOR *rx,
    const GMAC_DMA_LAYOUT *txLayout, const GMAC_DMA_LAYOUT *rxLayout,
    const GMAC_DMA_ORDER *order, const GMAC_CSR_IO *io)
{
    if (!rings || !tx || !rx || !txLayout || !rxLayout ||
        !ValidDescriptorRanges(tx, rx) ||
        !order || !order->Acquire || !order->Release ||
        sizeof(*tx) != GMAC_DESC_BYTES || !GoodLayout(txLayout, rxLayout))
        return GmacInvalid;
    if (rings->Accepting || rings->TxUsed || rings->RxBorrowed ||
        !(rings->Eqos ? EqosDmaStopped(io) : DmaStopped(io)))
        return GmacBusy;
    rings->Tx = tx;
    rings->Rx = rx;
    rings->Order = *order;
    rings->TxHead = 0;
    rings->RxHead = 0;
    rings->RxDiscard = 0;
    rings->RxFragmentError = 0;
    rings->TxDescBase = (GMAC_U32)txLayout->Descriptors;
    rings->RxDescBase = (GMAC_U32)rxLayout->Descriptors;
    rings->TxBufBase = (GMAC_U32)txLayout->Buffers;
    rings->RxBufBase = (GMAC_U32)rxLayout->Buffers;
    if (rings->Eqos) {
        for (GMAC_U32 i = 0; i < GMAC_RING_SLOTS; ++i) {
            tx[i].Status = 0;
            tx[i].Control = 0;
            tx[i].Buffer = 0;
            tx[i].Next = 0;
            rx[i].Status = rings->RxBufBase + i * GMAC_BUFFER_STRIDE;
            rx[i].Control = 0;
            rx[i].Buffer = 0;
            rx[i].Next = 0;
        }
        order->Release(order->Context);
        for (GMAC_U32 i = 0; i < GMAC_RING_SLOTS; ++i) {
            rx[i].Next = EQOS_RDES3_OWN | EQOS_RDES3_IOC | EQOS_RDES3_BUF1V;
        }
    } else {
        PrepareList(tx, txLayout, 0);
        PrepareList(rx, rxLayout, 1);
        order->Release(order->Context);
        for (GMAC_U32 i = 0; i < GMAC_RING_SLOTS; ++i) rx[i].Status = DMA_OWN;
    }
    order->Release(order->Context);
    rings->Accepting = 1;
    return GmacOk;
}

GMAC_RESULT GmacTxQueue(GMAC_RINGS *rings, GMAC_U32 bytes, GMAC_U64 cookie)
{
    GMAC_U32 slot;
    if (!rings || !cookie || bytes < GMAC_FRAME_NO_FCS_MIN || bytes > GMAC_FRAME_NO_FCS_MAX)
        return GmacInvalid;
    if (!rings->Accepting || rings->TxUsed >= GMAC_RING_SLOTS) return GmacBusy;
    for (GMAC_U32 i = 0; i < rings->TxUsed; ++i) {
        if (rings->Pending[(rings->TxHead + i) % GMAC_RING_SLOTS].Cookie == cookie)
            return GmacInvalid;
    }
    slot = (rings->TxHead + rings->TxUsed) % GMAC_RING_SLOTS;
    if (rings->Eqos) {
        if (rings->TxUsed >= GMAC_RING_SLOTS - 1u) return GmacBusy;
        if (rings->Tx[slot].Next & EQOS_TDES3_OWN) return GmacBusy;
        rings->Pending[slot].Cookie = cookie;
        rings->Pending[slot].Cancelled = 0;
        ++rings->TxUsed;
        rings->Tx[slot].Status = rings->TxBufBase + slot * GMAC_BUFFER_STRIDE;
        rings->Tx[slot].Control = 0;
        rings->Tx[slot].Buffer = EQOS_TDES2_IOC | bytes;
        rings->Order.Release(rings->Order.Context);
        rings->Tx[slot].Next = EQOS_TDES3_OWN | EQOS_TDES3_FD | EQOS_TDES3_LD | bytes;
        return GmacOk;
    }
    if (rings->Tx[slot].Status & DMA_OWN) return GmacBusy;
    rings->Pending[slot].Cookie = cookie;
    rings->Pending[slot].Cancelled = 0;
    ++rings->TxUsed;
    // First/last and interrupt-on-completion; hardware appends the FCS.
    rings->Tx[slot].Control = BIT(31) | BIT(30) | BIT(29) | bytes;
    rings->Order.Release(rings->Order.Context);
    rings->Tx[slot].Status = DMA_OWN;
    return GmacOk;
}

GMAC_RESULT GmacTxCancel(GMAC_RINGS *rings, GMAC_U64 cookie)
{
    if (!rings || !cookie) return GmacInvalid;
    for (GMAC_U32 i = 0; i < rings->TxUsed; ++i) {
        GMAC_TX_SLOT *slot = &rings->Pending[(rings->TxHead + i) % GMAC_RING_SLOTS];
        if (slot->Cookie == cookie) {
            slot->Cancelled = 1;
            return GmacOk;
        }
    }
    return GmacEmpty;
}

static GMAC_RESULT ReleaseTx(GMAC_RINGS *rings, GMAC_U64 *cookie, GMAC_BOOL abort,
    GMAC_RESULT *wire)
{
    const GMAC_U32 index = rings->TxHead;
    GMAC_U32 status = rings->Eqos ? rings->Tx[index].Next : rings->Tx[index].Status;
    GMAC_U32 errMask = rings->Eqos ? EQOS_TDES3_ES : TX_ERRORS;
    GMAC_TX_SLOT *slot = &rings->Pending[index];
    GMAC_RESULT result;
    if (!abort && (status & DMA_OWN)) return GmacBusy;
    rings->Order.Acquire(rings->Order.Context);
    if (wire) *wire = abort ? GmacEmpty : (status & errMask ? GmacFailed : GmacOk);
    result = abort || slot->Cancelled ? GmacCancelled : (status & errMask ? GmacFailed : GmacOk);
    *cookie = slot->Cookie;
    slot->Cookie = 0;
    slot->Cancelled = 0;
    if (rings->Eqos) rings->Tx[index].Next = 0;
    else rings->Tx[index].Status = 0;
    rings->TxHead = NextSlot(index);
    --rings->TxUsed;
    return result;
}

GMAC_RESULT GmacTxComplete(GMAC_RINGS *rings, GMAC_U64 *cookie, GMAC_RESULT *wire)
{
    if (!rings || !cookie || !wire) return GmacInvalid;
    *cookie = 0;
    *wire = GmacEmpty;
    if (!rings->TxUsed) return GmacEmpty;
    return ReleaseTx(rings, cookie, 0, wire);
}

static void RecycleRx(GMAC_RINGS *rings)
{
    // Once admission closes, do not make a CPU-owned receive DMA-owned again.
    if (rings->Accepting) {
        if (rings->Eqos) {
            GMAC_U32 slot = rings->RxHead;
            rings->Rx[slot].Status = rings->RxBufBase + slot * GMAC_BUFFER_STRIDE;
            rings->Rx[slot].Control = 0;
            rings->Rx[slot].Buffer = 0;
            rings->Order.Release(rings->Order.Context);
            rings->Rx[slot].Next = EQOS_RDES3_OWN | EQOS_RDES3_IOC | EQOS_RDES3_BUF1V;
        } else {
            rings->Order.Release(rings->Order.Context);
            rings->Rx[rings->RxHead].Status = DMA_OWN;
        }
    }
    rings->RxHead = NextSlot(rings->RxHead);
}

GMAC_RESULT GmacRxPeek(GMAC_RINGS *rings, GMAC_TICKET *ticket, GMAC_U32 *bytes,
    GMAC_RX_FAULT *fault)
{
    GMAC_U32 status, size;
    if (!rings || !ticket || !bytes || !fault) return GmacInvalid;
    ticket->Generation = 0;
    ticket->Slot = 0;
    *bytes = 0;
    *fault = GmacRxNoFault;
    if (!rings->Accepting || rings->RxBorrowed || rings->Generation == ~(GMAC_U64)0)
        return GmacBusy;
    if (rings->Eqos) {
        status = rings->Rx[rings->RxHead].Next;
        if (status & EQOS_RDES3_OWN) return GmacEmpty;
        rings->Order.Acquire(rings->Order.Context);
        if (status & EQOS_RDES3_CTXT) {
            RecycleRx(rings);
            return GmacDropped;
        }
        if (rings->RxDiscard && (status & EQOS_RDES3_FD)) {
            // Account for a prior truncated frame (FD without LD) before
            // consuming the new frame starting at this descriptor.
            *fault = rings->RxFragmentError ? GmacRxErroredFrame : GmacRxDiscardedFrame;
            rings->RxDiscard = 0;
            rings->RxFragmentError = 0;
            return GmacDropped;
        }
        size = status & EQOS_RDES3_PL_MASK;
        if (rings->RxDiscard ||
            (status & (EQOS_RDES3_FD | EQOS_RDES3_LD)) != (EQOS_RDES3_FD | EQOS_RDES3_LD) ||
            (status & EQOS_RDES3_ES) ||
            size < GMAC_FRAME_NO_FCS_MIN || size > GMAC_FRAME_NO_FCS_MAX) {
            if (status & EQOS_RDES3_ES) rings->RxFragmentError = 1;
            rings->RxDiscard = (status & EQOS_RDES3_LD) == 0;
            if (!rings->RxDiscard) {
                const GMAC_BOOL sizeError =
                    (status & (EQOS_RDES3_FD | EQOS_RDES3_LD)) == (EQOS_RDES3_FD | EQOS_RDES3_LD) &&
                    (size < GMAC_FRAME_NO_FCS_MIN || size > GMAC_FRAME_NO_FCS_MAX);
                *fault = rings->RxFragmentError || sizeError ?
                    GmacRxErroredFrame : GmacRxDiscardedFrame;
                rings->RxFragmentError = 0;
            }
            RecycleRx(rings);
            return GmacDropped;
        }
        rings->RxBorrowed = 1;
        ticket->Slot = rings->RxHead;
        ticket->Generation = ++rings->Generation;
        // EQoS MAC runs with ACS | CST, so the 4-byte FCS is already stripped.
        *bytes = size;
        return GmacOk;
    }
    status = rings->Rx[rings->RxHead].Status;
    if (status & DMA_OWN) return GmacEmpty;
    rings->Order.Acquire(rings->Order.Context);
    size = (status >> 16) & 0x3fffu;
    if (rings->RxDiscard || (status & RX_BOUNDARY) != RX_BOUNDARY || (status & RX_ERRORS) ||
        size < GMAC_FRAME_NO_FCS_MIN + 4 || size > GMAC_FRAME_NO_FCS_MAX + 4) {
        if (status & RX_ERRORS) rings->RxFragmentError = 1;
        rings->RxDiscard = (status & BIT(8)) == 0;
        if (!rings->RxDiscard) {
            // Count a rejected frame at its last descriptor, not per segment.
            const GMAC_BOOL sizeError = (status & RX_BOUNDARY) == RX_BOUNDARY &&
                (size < GMAC_FRAME_NO_FCS_MIN + 4 || size > GMAC_FRAME_NO_FCS_MAX + 4);
            *fault = rings->RxFragmentError || sizeError ? GmacRxErroredFrame : GmacRxDiscardedFrame;
            rings->RxFragmentError = 0;
        }
        RecycleRx(rings);
        return GmacDropped;
    }
    rings->RxBorrowed = 1;
    ticket->Slot = rings->RxHead;
    ticket->Generation = ++rings->Generation;
    // This profile leaves STRIP_FCS clear for every received packet.
    *bytes = size - 4u;
    return GmacOk;
}

GMAC_RESULT GmacRxReturn(GMAC_RINGS *rings, const GMAC_TICKET *ticket)
{
    if (!rings || !ticket || !rings->RxBorrowed ||
        ticket->Generation != rings->Generation || ticket->Slot != rings->RxHead)
        return GmacInvalid;
    rings->RxBorrowed = 0;
    RecycleRx(rings);
    return GmacOk;
}

void GmacCloseAdmission(GMAC_RINGS *rings)
{
    rings->Accepting = 0;
}

GMAC_RESULT GmacAbortStopped(GMAC_RINGS *rings, const GMAC_CSR_IO *io, GMAC_U64 *cookie)
{
    if (!rings || !cookie) return GmacInvalid;
    *cookie = 0;
    if (rings->Accepting || !(rings->Eqos ? EqosDmaStopped(io) : DmaStopped(io))) return GmacBusy;
    if (!rings->TxUsed) return GmacEmpty;
    return ReleaseTx(rings, cookie, 1, 0);
}

GMAC_RESULT GmacAbortFenced(GMAC_RINGS *rings, GMAC_U64 *cookie)
{
    if (!rings || !cookie) return GmacInvalid;
    *cookie = 0;
    if (rings->Accepting) return GmacBusy;
    if (!rings->TxUsed) return GmacEmpty;
    return ReleaseTx(rings, cookie, 1, 0);
}

GMAC_BOOL GmacRxReady(const GMAC_RINGS *rings)
{
    if (!rings || !rings->Accepting || rings->RxBorrowed) return 0;
    return ((rings->Eqos ? rings->Rx[rings->RxHead].Next : rings->Rx[rings->RxHead].Status) & DMA_OWN) == 0;
}

GMAC_U32 GmacInterruptAck(const GMAC_CSR_IO *io, GMAC_U32 enabled)
{
    GMAC_U32 raw, pending;
    if (!io || !io->Read || !io->Write) return 0;
    raw = io->Read(io->Context, CsrInterrupt);
    if (raw == 0xffffffffu) return 0;
    pending = raw & enabled & CsrLocalIrq;
    if (pending) io->Write(io->Context, CsrInterrupt, pending);
    return pending;
}

GMAC_RESULT GmacStopDma(const GMAC_CSR_IO *io)
{
    if (!io || !io->Read || !io->Write || !io->Step) return GmacInvalid;
    io->Write(io->Context, CsrInterruptEnable, 0);
    io->Write(io->Context, CsrTxControl, io->Read(io->Context, CsrTxControl) & ~BIT(31));
    io->Write(io->Context, CsrRxControl, io->Read(io->Context, CsrRxControl) & ~BIT(31));
    io->Write(io->Context, CsrTxDma, io->Read(io->Context, CsrTxDma) & ~DMA_RUNNING);
    io->Write(io->Context, CsrRxDma, io->Read(io->Context, CsrRxDma) & ~DMA_RUNNING);
    for (GMAC_U32 i = 0; i < PollLimit; ++i) {
        if (DmaStopped(io)) return GmacOk;
        io->Step(io->Context);
    }
    return GmacTimedOut;
}

GMAC_RESULT GmacResetStopped(const GMAC_RINGS *rings, const GMAC_CSR_IO *io)
{
    if (!rings || !io || !io->Read || !io->Write || !io->Step) return GmacInvalid;
    if (rings->Accepting || rings->RxBorrowed || rings->TxUsed ||
        io->Read(io->Context, CsrInterruptEnable) || !DmaStopped(io))
        return GmacBusy;
    io->Write(io->Context, CsrControl, io->Read(io->Context, CsrControl) | 1u);
    for (GMAC_U32 i = 0; i < PollLimit; ++i) {
        if (!(io->Read(io->Context, CsrControl) & 1u) && DmaStopped(io)) return GmacOk;
        io->Step(io->Context);
    }
    return GmacTimedOut;
}

static GMAC_BOOL EqosWaitMdio(const GMAC_CSR_IO *io)
{
    for (GMAC_U32 i = 0; i < 1000u; ++i) {
        GMAC_U32 reg = io->Read(io->Context, EqosMacMdioAddr);
        if (reg == 0xffffffffu) return 0;
        if (!(reg & EQOS_MDIO_GB)) return 1;
        io->Step(io->Context);
    }
    return 0;
}

GMAC_RESULT GmacEqosMdioRead(const GMAC_CSR_IO *io, GMAC_U32 csrRange, GMAC_U32 phy,
    GMAC_U32 reg, GMAC_U16 *value)
{
    if (!io || !io->Read || !io->Write || !io->Step || !value ||
        csrRange > 15u || phy >= 32u || reg > 31u) return GmacInvalid;
    *value = 0;
    if (!EqosWaitMdio(io)) return GmacTimedOut;
    io->Write(io->Context, EqosMacMdioAddr,
        EQOS_MDIO_PA(phy) | EQOS_MDIO_RDA(reg) | EQOS_MDIO_CR(csrRange) |
        EQOS_MDIO_GOC_READ | EQOS_MDIO_GB);
    if (!EqosWaitMdio(io)) return GmacTimedOut;
    *value = (GMAC_U16)io->Read(io->Context, EqosMacMdioData);
    return GmacOk;
}

GMAC_RESULT GmacEqosReadLink(const GMAC_CSR_IO *io, GMAC_U32 csrRange, GMAC_U32 phy,
    GMAC_LINK *link)
{
    GMAC_U16 id1, bmsr = 0, anar, anlpar, gtcr = 0, gtsr = 0, common;
    GMAC_RESULT status;
    if (!link) return GmacInvalid;
    link->Mbps = 0;
    link->FullDuplex = 0;
    status = GmacEqosMdioRead(io, csrRange, phy, 2u, &id1);
    if (status != GmacOk) return status;
    if (!id1 || id1 == 0xffffu) return GmacFailed;

    // Clause 22 BMSR.LSTATUS latches low. Both reads must use the same PHY.
    for (unsigned i = 0; i < 2u; ++i) {
        status = GmacEqosMdioRead(io, csrRange, phy, 1u, &bmsr);
        if (status != GmacOk) return status;
        if (bmsr == 0xffffu) return GmacFailed;
    }
    if ((bmsr & 0x0034u) != 0x0024u) return GmacEmpty;
    status = GmacEqosMdioRead(io, csrRange, phy, 4u, &anar);
    if (status != GmacOk) return status;
    status = GmacEqosMdioRead(io, csrRange, phy, 5u, &anlpar);
    if (status != GmacOk) return status;
    if (anar == 0xffffu || anlpar == 0xffffu) return GmacFailed;
    if ((anar & 31u) != 1u || (anlpar & 31u) != 1u || (anlpar & 0x2000u)) return GmacEmpty;
    if (bmsr & 0x0100u) {
        // A timeout must not silently turn a gigabit link into 100BASE-TX.
        status = GmacEqosMdioRead(io, csrRange, phy, 9u, &gtcr);
        if (status != GmacOk) return status;
        status = GmacEqosMdioRead(io, csrRange, phy, 10u, &gtsr);
        if (status != GmacOk) return status;
        if (gtcr == 0xffffu || gtsr == 0xffffu) return GmacFailed;
        if (gtsr & 0x8000u) return GmacEmpty;
    }

    // A latched drop during the advertisement reads invalidates this sample.
    status = GmacEqosMdioRead(io, csrRange, phy, 1u, &bmsr);
    if (status != GmacOk) return status;
    if (bmsr == 0xffffu) return GmacFailed;
    if ((bmsr & 0x0034u) != 0x0024u) return GmacEmpty;
    common = (GMAC_U16)(gtcr & (gtsr >> 2));
    if (common & 0x0300u) {
        // 1000BASE-T requires both local and remote receiver status bits.
        if ((gtsr & 0x3000u) != 0x3000u) return GmacEmpty;
        link->Mbps = 1000;
        link->FullDuplex = (common & 0x0200u) != 0;
    } else {
        common = (GMAC_U16)(anar & anlpar);
        if (common & 0x0180u) {
            link->Mbps = 100;
            link->FullDuplex = (common & 0x0100u) != 0;
        } else if (common & 0x0060u) {
            link->Mbps = 10;
            link->FullDuplex = (common & 0x0040u) != 0;
        }
    }
    return link->Mbps ? GmacOk : GmacEmpty;
}

// DWMAC 5.20 MAC_CONFIGURATION. Gate TX/RX while changing PS/FES/DM.
// The adapter serializes link transitions and owns descriptor tail updates.
GMAC_RESULT GmacEqosProgramLink(const GMAC_CSR_IO *io, const GMAC_LINK *link)
{
    const GMAC_U32 enable = BIT(1) | BIT(0);
    const GMAC_U32 mode = BIT(15) | BIT(14) | BIT(13);
    GMAC_U32 conf, bits;
    if (!io || !io->Read || !io->Write || !link) return GmacInvalid;
    switch (link->Mbps) {
    case 0: case 1000: bits = 0; break;
    case 100: bits = BIT(15) | BIT(14); break;
    case 10: bits = BIT(15); break;
    default: return GmacInvalid;
    }
    if (link->Mbps && link->FullDuplex) bits |= BIT(13);
    conf = io->Read(io->Context, EqosMacConfig);
    if (conf == 0xffffffffu) return GmacFailed;
    if (conf & enable) {
        io->Write(io->Context, EqosMacConfig, conf & ~enable);
        if (io->Read(io->Context, EqosMacConfig) & enable) return GmacFailed;
    }
    conf = (conf & ~(mode | enable)) | bits;
    io->Write(io->Context, EqosMacConfig, conf);
    if ((io->Read(io->Context, EqosMacConfig) & (mode | enable)) != bits) return GmacFailed;
    if (!link->Mbps) return GmacOk;

    // Restore ST/SR without disturbing burst size, RX buffer length or OSF.
    {
        GMAC_U32 txCtrl = io->Read(io->Context, EqosDmaCh0TxCtrl);
        GMAC_U32 rxCtrl = io->Read(io->Context, EqosDmaCh0RxCtrl);
        if (txCtrl == 0xffffffffu || rxCtrl == 0xffffffffu) return GmacFailed;
        io->Write(io->Context, EqosDmaCh0TxCtrl, txCtrl | BIT(0));
        io->Write(io->Context, EqosDmaCh0RxCtrl, rxCtrl | BIT(0));
        txCtrl = io->Read(io->Context, EqosDmaCh0TxCtrl);
        rxCtrl = io->Read(io->Context, EqosDmaCh0RxCtrl);
        if (txCtrl == 0xffffffffu || rxCtrl == 0xffffffffu ||
            !(txCtrl & BIT(0)) || !(rxCtrl & BIT(0)))
            return GmacFailed;
    }
    io->Write(io->Context, EqosMacConfig, conf | enable);
    conf = io->Read(io->Context, EqosMacConfig);
    return conf != 0xffffffffu && (conf & (mode | enable)) == (bits | enable)
        ? GmacOk : GmacFailed;
}

void GmacEqosProgramFilter(const GMAC_CSR_IO *io, GMAC_BOOL promiscuous)
{
    if (!io || !io->Write) return;
    io->Write(io->Context, EqosMacPacketFilter,
        promiscuous ? (EQOS_MAC_PF_PM | EQOS_MAC_PF_PR) : EQOS_MAC_PF_PM);
}

GMAC_U32 GmacEqosInterruptAck(const GMAC_CSR_IO *io)
{
    GMAC_U32 raw, pending;
    if (!io || !io->Read || !io->Write) return 0;
    raw = io->Read(io->Context, EqosDmaCh0Status);
    if (raw == 0xffffffffu) return 0;
    pending = raw & EQOS_IRQ_STATUS_MASK;
    if (pending) io->Write(io->Context, EqosDmaCh0Status, pending);
    return pending;
}

GMAC_RESULT GmacEqosStopDma(const GMAC_CSR_IO *io)
{
    GMAC_U32 macConf, txCtrl, rxCtrl;
    if (!io || !io->Read || !io->Write || !io->Step) return GmacInvalid;
    macConf = io->Read(io->Context, EqosMacConfig);
    txCtrl = io->Read(io->Context, EqosDmaCh0TxCtrl);
    rxCtrl = io->Read(io->Context, EqosDmaCh0RxCtrl);
    if (macConf == 0xffffffffu || txCtrl == 0xffffffffu || rxCtrl == 0xffffffffu)
        return GmacFailed;
    io->Write(io->Context, EqosDmaCh0IrqEnable, 0);
    io->Write(io->Context, EqosMacConfig, macConf & ~BIT(0));
    io->Write(io->Context, EqosDmaCh0TxCtrl, txCtrl & ~BIT(0));
    io->Write(io->Context, EqosDmaCh0RxCtrl, rxCtrl & ~BIT(0));
    for (GMAC_U32 i = 0; i < 5000u; ++i) {
        if (EqosDmaStopped(io)) break;
        if (io->Read(io->Context, EqosDmaDebugStatus0) == 0xffffffffu) return GmacFailed;
        io->Step(io->Context);
    }
    macConf = io->Read(io->Context, EqosMacConfig);
    if (macConf == 0xffffffffu) return GmacFailed;
    io->Write(io->Context, EqosMacConfig, macConf & ~(BIT(1) | BIT(0)));
    io->Write(io->Context, EqosDmaCh0Status, 0xffffffffu);
    return EqosDmaStopped(io) ? GmacOk : GmacTimedOut;
}

GMAC_RESULT GmacEqosResetStopped(const GMAC_RINGS *rings, const GMAC_CSR_IO *io)
{
    GMAC_U32 mode;
    if (!rings || !io || !io->Read || !io->Write || !io->Step) return GmacInvalid;
    if (rings->Accepting || rings->RxBorrowed || rings->TxUsed ||
        io->Read(io->Context, EqosDmaCh0IrqEnable) || !EqosDmaStopped(io))
        return GmacBusy;
    mode = io->Read(io->Context, EqosDmaMode);
    if (mode == 0xffffffffu) return GmacFailed;
    io->Write(io->Context, EqosDmaMode, mode | BIT(0));
    for (GMAC_U32 i = 0; i < EqosPollLimit; ++i) {
        mode = io->Read(io->Context, EqosDmaMode);
        if (mode == 0xffffffffu) return GmacFailed;
        if (!(mode & BIT(0))) return GmacOk;
        io->Step(io->Context);
    }
    return GmacTimedOut;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ehci_hw.h"

/*
 * NAK reload: 4 for high-speed control / bulk (as Linux EHCI_TUNE_RL_HS),
 * 0 through a transaction translator and for every periodic QH (EHCI 4.9).
 */
uint32_t EhciQhEpChar(const EHCI_EP_DESC *ep)
{
    uint32_t v = (uint32_t)(ep->Address & 0x7Fu) |
                 ((uint32_t)(ep->Endpoint & 0xFu) << 8) |
                 ((uint32_t)(ep->Speed & 3u) << 12) |
                 ((uint32_t)(ep->MaxPacket & 0x7FFu) << 16);
    if (ep->Control) {
        v |= EHCI_QH_DTC;                       /* toggle from each qTD: SETUP 0, DATA 1, STATUS 1 */
        if (ep->Speed != EHCI_QH_EPS_HIGH) v |= EHCI_QH_CTRL_EP;
    }
    if (!ep->Periodic && ep->Speed == EHCI_QH_EPS_HIGH) v |= 4u << 28;
    return v;
}

/*
 * S-mask: high-speed interrupt endpoints poll every 2^(bInterval-1) micro-
 * frames, capped at once per frame (the frame list links every interrupt QH
 * from every frame, so longer intervals poll more often than asked, which
 * USB allows). Full / low speed through a TT: start split in micro-frame 0,
 * complete splits in 2..4 (as Linux for a single-slot interrupt QH).
 */
uint32_t EhciQhEpCaps(const EHCI_EP_DESC *ep)
{
    uint32_t smask = 0u, cmask = 0u;
    uint32_t mult = (ep->Mult >= 1u && ep->Mult <= 3u) ? ep->Mult : 1u;

    if (ep->Periodic) {
        if (ep->Speed == EHCI_QH_EPS_HIGH) {
            if (ep->Interval <= 1u)      smask = 0xFFu;
            else if (ep->Interval == 2u) smask = 0x55u;
            else if (ep->Interval == 3u) smask = 0x11u;
            else                         smask = 0x01u;
        } else {
            smask = 0x01u;
            cmask = 0x1Cu;
            mult = 1u;
        }
    }
    return smask | (cmask << 8) |
           ((uint32_t)(ep->HubAddr & 0x7Fu) << 16) |
           ((uint32_t)(ep->HubPort & 0x7Fu) << 23) |
           (mult << 30);
}

void EhciInitQtd(EHCI_QTD *td, uint32_t pid, bool toggle, bool ioc, uint32_t pa, uint32_t len,
                 uint32_t next, uint32_t altNext)
{
    td->Next = next;
    td->AltNext = altNext;
    td->Buffer[0] = pa;
    for (uint32_t i = 1u; i < 5u; ++i) {
        td->Buffer[i] = len ? ((pa & ~0xFFFu) + i * 0x1000u) : 0u;
    }
    for (uint32_t i = 0u; i < 5u; ++i) td->BufferHi[i] = 0u;
    td->Token = EHCI_TD_ACTIVE | EHCI_TD_CERR_3 | pid |
                (ioc ? EHCI_TD_IOC : 0u) |
                ((len & EHCI_TD_BYTES_MASK) << EHCI_TD_BYTES_SHIFT) |
                (toggle ? EHCI_TD_DT : 0u);
}

void EhciParkQh(EHCI_QH *qh)
{
    qh->Next = EHCI_LINK_T;
    qh->AltNext = EHCI_LINK_T;
    EhciDmaBarrier();
    qh->Token = qh->Token & (EHCI_TD_DT | 1u);
    EhciDmaBarrier();
}

void EhciArmQh(EHCI_QH *qh, uint32_t firstTdPa)
{
    EhciDmaBarrier();
    qh->Next = firstTdPa;
    EhciDmaBarrier();
}

uint32_t EhciHubPortStatus(uint32_t portsc, bool ppc, uint16_t softChange)
{
    uint32_t status = 0u, change = 0u;

    if (!ppc || (portsc & EHCI_PORT_PP)) status |= 0x0100u;       /* PORT_POWER */
    if (!(portsc & EHCI_PORT_OWNER)) {
        /* A port handed to the companion (full / low speed) reads as empty here. */
        if (portsc & EHCI_PORT_CCS)  status |= 0x0001u;
        if (portsc & EHCI_PORT_PE)   status |= 0x0002u | 0x0400u; /* enabled = high speed */
        if (portsc & EHCI_PORT_SUSP) status |= 0x0004u;
        if (portsc & EHCI_PORT_PR)   status |= 0x0010u;
        if ((portsc & (EHCI_PORT_CCS | EHCI_PORT_PE)) == EHCI_PORT_CCS &&
            (portsc & EHCI_PORT_LS_MASK) == EHCI_PORT_LS_K) {
            status |= 0x0200u;                                      /* low speed (before reset) */
        }
    }
    if (portsc & EHCI_PORT_OCA) status |= 0x0008u;

    if (portsc & EHCI_PORT_CSC) change |= 0x0001u;
    if (portsc & EHCI_PORT_PEC) change |= 0x0002u;
    if (portsc & EHCI_PORT_OCC) change |= 0x0008u;
    change |= softChange & (0x0004u | 0x0010u);
    return status | (change << 16);
}

/* EHCI 1.0 section 4.3.1 and table 4-4 (pp. 59-60). The PCD interrupt is
 * already acknowledged by the ISR. FPR stays set until software ends resume.
 * No CSC, PEC or OCC bit is required for this event. */
static bool EhciPortEnabled(uint32_t ps, bool ppc)
{
    const uint32_t need = EHCI_PORT_CCS | EHCI_PORT_PE | (ppc ? EHCI_PORT_PP : 0u);
    return (ps & need) == need && !(ps & (EHCI_PORT_OWNER | EHCI_PORT_PR | EHCI_PORT_OCA));
}

bool EhciBeginResume(EHCI_PORT_STATE *port, uint32_t ps, bool ppc, bool host, uint64_t now)
{
    if (port->Op == PortOpResumeFailed && (host || !(ps & EHCI_PORT_FPR)))
        port->Op = PortOpNone;
    if (port->Op != PortOpNone || !EhciPortEnabled(ps, ppc) || !(ps & EHCI_PORT_SUSP) ||
        (!host && !(ps & EHCI_PORT_FPR))) return false;

    port->Op = PortOpResume;
    port->Due = now + EHCI_MS_TO_TICKS(EHCI_RESUME_MS);
    return true;
}

bool EhciFinishResume(EHCI_PORT_STATE *port, const EHCI_HW_IO *io, uint32_t opBase,
                      uint32_t index, bool ppc, uint64_t now)
{
    const uint32_t reg = opBase + EHCI_OP_PORTSC(index);
    if ((port->Op != PortOpResume && port->Op != PortOpResumeCheck) || now < port->Due)
        return false;

    uint32_t ps = io->Read32(io->Context, reg);
    if (!EhciPortEnabled(ps, ppc)) {
        port->Op = PortOpNone;
        return false;
    }
    if (io->Read32(io->Context, opBase + EHCI_OP_USBSTS) & EHCI_STS_HCHALTED) {
        /* Clearing FPR on a stopped controller would leave the device without SOFs. */
        port->Op = PortOpResumeFailed;
        return false;
    }

    if (port->Op == PortOpResume && (ps & EHCI_PORT_FPR)) {
        io->Write32(io->Context, reg, EhciPortWrite(ps, 0u, EHCI_PORT_FPR | EHCI_PORT_SUSP));
        ps = io->Read32(io->Context, reg);
        if (!EhciPortEnabled(ps, ppc)) {
            port->Op = PortOpNone;
            return false;
        }
        if (ps & (EHCI_PORT_FPR | EHCI_PORT_SUSP)) {
            /* Section 2.3.9 allows 2 ms to reach high-speed idle. */
            port->Op = PortOpResumeCheck;
            port->Due = now + EHCI_MS_TO_TICKS(EHCI_RESUME_SETTLE_MS);
            return false;
        }
    }
    if (ps & (EHCI_PORT_FPR | EHCI_PORT_SUSP)) {
        port->Op = PortOpResumeFailed;
        return false;
    }
    port->Op = PortOpNone;
    port->Change |= SOFT_C_SUSPEND;
    return true;
}

bool EhciHwReset(const EHCI_HW_IO *io, uint32_t opBase)
{
    uint32_t cmd = io->Read32(io->Context, opBase + EHCI_OP_USBCMD);
    io->Write32(io->Context, opBase + EHCI_OP_USBINTR, 0u);
    io->Write32(io->Context, opBase + EHCI_OP_USBCMD, cmd & ~(EHCI_CMD_RS | EHCI_CMD_ASE | EHCI_CMD_PSE));

    /* Halts within 16 micro-frames (EHCI 2.3.1). */
    uint32_t i;
    for (i = 0u; i < 200u; ++i) {
        if (io->Read32(io->Context, opBase + EHCI_OP_USBSTS) & EHCI_STS_HCHALTED) break;
        io->DelayUs(io->Context, 20u);
    }
    if (i == 200u) return false;

    io->Write32(io->Context, opBase + EHCI_OP_USBCMD, EHCI_CMD_HCRESET);
    for (i = 0u; i < 2500u; ++i) {
        if (!(io->Read32(io->Context, opBase + EHCI_OP_USBCMD) & EHCI_CMD_HCRESET)) break;
        io->DelayUs(io->Context, 100u);
    }
    if (i == 2500u) return false;
    io->Write32(io->Context, opBase + EHCI_OP_USBSTS, EHCI_STS_ACK_MASK);
    return true;
}

void EhciScan(const EHCI_QTD *const *tds, const uint32_t *lens, uint32_t count,
              uint32_t dataFirst, uint32_t dataLast, bool control, EHCI_SCAN *out)
{
    out->Done = false;
    out->Error = false;
    out->Short = false;
    out->TokenStatus = 0u;
    out->DataBytes = 0u;

    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t token = tds[i]->Token;
        bool data = i >= dataFirst && i <= dataLast;
        if (token & EHCI_TD_ACTIVE) {
            /* Bulk / interrupt after a short packet: the controller went to the stop qTD. */
            out->Done = out->Short && !control;
            return;
        }
        uint32_t remaining = EhciQtdRemaining(tds[i]);
        if (data && remaining <= lens[i]) out->DataBytes += lens[i] - remaining;
        if (token & EHCI_TD_HALTED) {
            out->Done = true;
            out->Error = true;
            out->TokenStatus = token & EHCI_TD_STATUS_MASK;
            return;
        }
        if (data && remaining != 0u) out->Short = true;
    }
    out->Done = true;
}

void EhciRingSetup(EHCI_RING *r, EHCI_QH *qh, EHCI_QTD *td, uint32_t tdPa, uint32_t size,
                   uint32_t bufPa, uint32_t slotBytes, uint32_t pid)
{
    r->Qh = qh;
    r->Td = td;
    r->TdPa = tdPa;
    r->Size = size;
    r->Pid = pid;
    r->Head = 0u;
    r->Count = 0u;
    r->On = false;
    for (uint32_t i = 0u; i < size; ++i) {
        uint32_t next = tdPa + ((i + 1u) % size) * (uint32_t)sizeof(EHCI_QTD);
        td[i].Next = next;
        td[i].AltNext = next;
        td[i].Token = 0u;
        for (uint32_t p = 0u; p < 5u; ++p) {
            td[i].Buffer[p] = p * 0x1000u < slotBytes ? bufPa + i * slotBytes + p * 0x1000u : 0u;
            td[i].BufferHi[p] = 0u;
        }
        r->Len[i] = 0u;
    }
    EhciDmaBarrier();
}

void EhciRingPush(EHCI_RING *r, uint32_t len)
{
    uint32_t slot = EhciRingSlot(r);
    if (!r->On) {
        EhciParkQh(r->Qh);
        for (uint32_t i = 0u; i < r->Size; ++i) r->Td[i].Token = 0u;
    }
    r->Len[slot] = len;
    /* The data and the inactive successor are in memory before the controller may start. */
    EhciDmaBarrier();
    r->Td[slot].Token = EHCI_TD_ACTIVE | EHCI_TD_CERR_3 | r->Pid | EHCI_TD_IOC |
                        ((len & EHCI_TD_BYTES_MASK) << EHCI_TD_BYTES_SHIFT);
    EhciDmaBarrier();
    ++r->Count;
    if (!r->On) {
        EhciArmQh(r->Qh, r->TdPa + slot * (uint32_t)sizeof(EHCI_QTD));
        r->On = true;
    }
}

bool EhciRingPop(EHCI_RING *r, EHCI_RING_DONE *done)
{
    if (!r->Count) return false;
    uint32_t slot = r->Head;
    uint32_t token = r->Td[slot].Token;
    if (token & EHCI_TD_ACTIVE) return false;
    /* Received data is read after the token that announces it. */
    EhciDmaBarrier();
    uint32_t left = (token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK;
    done->Slot = slot;
    done->Bytes = left <= r->Len[slot] ? r->Len[slot] - left : 0u;
    done->TokenStatus = (token & EHCI_TD_HALTED) ? token & EHCI_TD_STATUS_MASK : 0u;
    r->Head = (slot + 1u) % r->Size;
    --r->Count;
    if (token & EHCI_TD_HALTED) {
        r->Count = 0u;
        r->On = false;
    }
    return true;
}

uint32_t EhciRingStop(EHCI_RING *r)
{
    uint32_t bytes = 0u;
    if (r->Count) {
        uint32_t token = r->Qh->Token;
        uint32_t pa = r->TdPa + r->Head * (uint32_t)sizeof(EHCI_QTD);
        /* A qTD in progress has its count in the overlay only. */
        if ((token & EHCI_TD_ACTIVE) && r->Qh->Current == pa) {
            uint32_t left = (token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK;
            if (left <= r->Len[r->Head]) bytes = r->Len[r->Head] - left;
        }
    }
    for (uint32_t i = 0u; i < r->Size; ++i) r->Td[i].Token = 0u;
    EhciDmaBarrier();
    r->Count = 0u;
    r->On = false;
    return bytes;
}

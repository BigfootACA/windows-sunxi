/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ohci_iso.h"

uint32_t OhciIsoFrameStep(uint8_t interval)
{
    /* Full speed: one packet every 2^(bInterval-1) frames (USB 2.0 section 9.6.6). */
    const uint32_t i = interval ? interval - 1u : 0u;
    return i < 8u && (1u << i) <= OHCI_ISO_MAX_STEP ? 1u << i : 0u;
}

uint32_t OhciIsoSlotBytes(uint32_t maxPacket)
{
    if (maxPacket > OHCI_ISO_MAX_PACKET) return 0u;
    /* A power of two, so that no packet crosses a page. */
    uint32_t bytes = 16u;
    while (bytes < maxPacket) bytes <<= 1;
    return bytes;
}

uint32_t OhciMakeIsoEdControl(uint8_t devAddr, uint8_t epNum, uint16_t maxPacket, bool in, bool skip)
{
    /* An isochronous TD has no direction, so the ED must tell it. */
    return OhciMakeEdControl(devAddr, epNum, maxPacket, false, skip) | OHCI_ED_ISO |
           (in ? OHCI_ED_DIR_IN : OHCI_ED_DIR_OUT);
}

static uint32_t TdPa(const OHCI_ISO *s, uint32_t i) { return s->TdPa + i * (uint32_t)sizeof(OHCI_ISO_TD); }

void OhciIsoReset(OHCI_ISO *s)
{
    s->Head = 0u;
    s->Count = 0u;
    s->Ed->HeadP = TdPa(s, 0u);
    s->Ed->TailP = TdPa(s, 0u);
    OhciDmaBarrier();
}

void OhciIsoSetup(OHCI_ISO *s, OHCI_ED *ed, OHCI_ISO_TD *td, uint32_t tdPa, uint32_t bufPa, uint32_t slotBytes)
{
    s->Ed = ed;
    s->Td = td;
    s->TdPa = tdPa;
    s->BufPa = bufPa;
    s->SlotBytes = slotBytes;
    OhciIsoReset(s);
}

void OhciIsoPush(OHCI_ISO *s, uint32_t frame, uint32_t len, bool irq)
{
    const uint32_t i = OhciIsoNext(s), next = TdPa(s, (i + 1u) % OHCI_ISO_TDS);
    OHCI_ISO_TD *t = &s->Td[i];
    /*
     * The length is the end minus the start. For an empty packet the end is
     * one byte before the start, and must not be on the page before it.
     */
    const uint32_t start = s->BufPa + OhciIsoOffset(s, i) + (len ? 0u : 4u);
    t->BufferPage0 = start & 0xFFFFF000u;
    t->BufferEnd = start + len - 1u;
    t->NextTD = next;
    t->Psw[0] = (uint16_t)(OHCI_ITD_PSW_NOT_ACCESSED | (start & 0xFFFu));
    t->Control = (frame & OHCI_ITD_SF_MASK) | (irq ? OHCI_TD_DI_IMMEDIATE : OHCI_TD_DI_NONE) | OHCI_TD_CC_NOT_ACCESSED;
    s->Frame[i] = frame;
    ++s->Count;
    /* The controller may read the TD as soon as TailP has moved past it. */
    OhciDmaBarrier();
    s->Ed->TailP = next;
    OhciDmaBarrier();
}

bool OhciIsoPeek(const OHCI_ISO *s, uint32_t now, uint32_t *td, uint32_t *cc, uint32_t *size)
{
    if (!s->Count) return false;
    const OHCI_ISO_TD *t = &s->Td[s->Head];
    const uint32_t control = t->Control >> OHCI_TD_CC_SHIFT;
    /*
     * Retired, and not only partly written back: the ED is past the TD, and so
     * is the frame.
     */
    if (control >= OHCI_TD_CC_NOTACCESSED_LO || (int32_t)(now - s->Frame[s->Head]) <= 0 ||
        (*(volatile uint32_t *)&s->Ed->HeadP & OHCI_ED_HEAD_ADDR_MASK) == TdPa(s, s->Head)) return false;
    OhciDmaBarrier();
    const uint32_t psw = t->Psw[0], code = psw >> OHCI_ITD_PSW_CC_SHIFT;
    *td = s->Head;
    if (control != OHCI_TD_CC_NOERROR || code >= OHCI_TD_CC_NOTACCESSED_LO) {
        *cc = OHCI_TD_CC_NOTACCESSED_HI;
        *size = 0u;
    } else {
        /* A packet may be shorter than the room for it. */
        *cc = code == OHCI_TD_CC_DATAUNDERRUN ? OHCI_TD_CC_NOERROR : code;
        *size = psw & OHCI_ITD_PSW_SIZE_MASK;
    }
    return true;
}

void OhciIsoPop(OHCI_ISO *s)
{
    s->Head = (s->Head + 1u) % OHCI_ISO_TDS;
    --s->Count;
}

uint32_t OhciFrameNow(OHCI_FRAME_CLOCK *k, uint32_t hw, uint64_t ticks)
{
    hw &= 0xFFFFu;
    if (!k->Set) {
        k->Set = true;
        k->Frame = hw;
    } else {
        const uint32_t guess = k->Frame + (uint32_t)((ticks - k->Ticks) / 10000u);
        /* The number next to the guess that ends in hw. */
        const uint32_t frame = guess + (((hw - guess + 32768u) & 0xFFFFu) - 32768u);
        /* A controller reset clears the counter; the number must still not go back. */
        k->Frame = (int32_t)(frame - k->Frame) < 0 ? frame + 65536u : frame;
    }
    k->Ticks = ticks;
    return k->Frame;
}

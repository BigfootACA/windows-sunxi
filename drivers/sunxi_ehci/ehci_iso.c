/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ehci_iso.h"

static uint32_t EhciIsoPeriod(const EHCI_ISO_DESC *d)   /* micro-frames */
{
    uint32_t i = d->Interval ? d->Interval : 1u;
    /* bInterval counts frames at full speed. */
    if (d->Split) i = i > 13u ? 16u : i + 3u;
    return i > 16u ? 1u << 15 : 1u << (i - 1u);
}

static uint32_t EhciIsoPacketBytes(const EHCI_ISO_DESC *d)
{
    if (d->Split) return d->MaxPacket & 0x7FFu;
    uint32_t mult = d->Mult >= 1u && d->Mult <= 3u ? d->Mult : 1u;
    return (uint32_t)(d->MaxPacket & 0x7FFu) * mult;
}

static bool EhciSplitFits(const EHCI_ISO_DESC *d, uint32_t phase);

uint32_t EhciIsoSlotBytes(const EHCI_ISO_DESC *d)
{
    uint32_t period = EhciIsoPeriod(d);
    uint32_t packet = EhciIsoPacketBytes(d);
    /* At least two rounds of a slow endpoint have to fit into the ring. */
    if (!packet || packet > 3072u || period > 8u * EHCI_ISO_FRAMES / 4u) return 0u;
    if (d->Split && (packet > 1023u || !EhciSplitFits(d, 0u))) return 0u;
    /* Whole cache lines, so that the slots of two frames share none. */
    return (packet * (period < 8u ? 8u / period : 1u) + 63u) & ~63u;
}

uint8_t EhciIsoPickPhase(const uint32_t load[8], const EHCI_ISO_DESC *d, uint32_t *most)
{
    uint32_t period = EhciIsoPeriod(d);
    uint32_t step = period < 8u ? period : 8u;
    uint32_t best = 0u;
    *most = ~0u;
    for (uint32_t phase = 0u; phase < step; ++phase) {
        uint32_t high = 0u;
        for (uint32_t u = phase; u < 8u; u += step) {
            if (load[u] > high) high = load[u];
        }
        if (high + EhciIsoPacketBytes(d) < *most) {
            *most = high + EhciIsoPacketBytes(d);
            best = phase;
        }
    }
    return (uint8_t)best;
}

/*
 * Micro-frames of a split endpoint that starts in micro-frame 0. OUT: a start
 * split with each part of the data. IN: one start split; the hub has the first
 * part two micro-frames later, and the last part may come one later than
 * expected (USB 2.0 section 11.18.4).
 */
static uint32_t EhciSplitParts(const EHCI_ISO_DESC *d)
{
    uint32_t parts = (EhciIsoPacketBytes(d) + EHCI_SPLIT_BYTES - 1u) / EHCI_SPLIT_BYTES;
    return parts ? parts : 1u;
}

static uint32_t EhciSplitMasks(const EHCI_ISO_DESC *d)
{
    uint32_t parts = EhciSplitParts(d);
    return d->In ? 1u | (((1u << (parts + 2u)) - 1u) << 10) : (1u << parts) - 1u;
}

/*
 * Every split stays within the frame, as there is no siTD of the next one to
 * finish it, and a start split not in micro-frame 7, whose data the hub would
 * move in the next frame.
 */
static bool EhciSplitFits(const EHCI_ISO_DESC *d, uint32_t phase)
{
    uint32_t masks = EhciSplitMasks(d) << phase;
    return d->In ? masks <= 0xFFFFu : masks <= 0x7Fu;
}

uint8_t EhciSplitPickPhase(const uint32_t load[8], const EHCI_ISO_DESC *d, uint32_t *most)
{
    uint32_t parts = EhciSplitParts(d), best = 0u;
    uint32_t share = EhciIsoPacketBytes(d) < EHCI_SPLIT_BYTES ? EhciIsoPacketBytes(d) : EHCI_SPLIT_BYTES;
    *most = ~0u;
    for (uint32_t phase = 0u; phase < 8u && EhciSplitFits(d, phase); ++phase) {
        uint32_t high = 0u;
        for (uint32_t u = phase; u < phase + parts; ++u) {
            if (load[u] > high) high = load[u];
        }
        if (high + share < *most) {
            *most = high + share;
            best = phase;
        }
    }
    return (uint8_t)best;
}

void EhciSplitAddLoad(const EHCI_ISO *s, uint32_t hub[8], uint32_t bus[8])
{
    uint32_t left = s->PacketBytes;
    /* The hub gets an IN packet from the device from its start split on. */
    for (uint32_t u = s->Phase; u < 8u && left; ++u) {
        uint32_t n = left < EHCI_SPLIT_BYTES ? left : EHCI_SPLIT_BYTES;
        hub[u] += n;
        left -= n;
    }
    uint32_t data = s->Masks >> 8 ? s->Masks >> 8 : s->Masks;
    for (uint32_t u = 0u; u < 8u; ++u) {
        if (data & (1u << u)) bus[u] += s->PacketBytes < EHCI_SPLIT_BYTES ? s->PacketBytes : EHCI_SPLIT_BYTES;
    }
}

static void EhciSplitSetup(EHCI_ISO *s, const EHCI_ISO_DESC *d)
{
    s->Masks = EhciSplitMasks(d) << s->Phase;
    for (uint32_t i = 0u; i < EHCI_ISO_FRAMES; ++i) {
        EHCI_SITD *t = (EHCI_SITD *)&s->Itd[i];
        t->Next = EHCI_LINK_T;
        t->EpChar = (uint32_t)(d->Address & 0x7Fu) | ((uint32_t)(d->Endpoint & 0xFu) << 8) |
                    ((uint32_t)(d->HubAddress & 0x7Fu) << 16) | ((uint32_t)(d->HubPort & 0x7Fu) << 24) |
                    (d->In ? EHCI_SITD_CHAR_IN : 0u);
        t->Masks = s->Masks;
        t->State = 0u;
        t->Buffer[0] = t->Buffer[1] = 0u;
        t->Back = EHCI_LINK_T;
        t->BufferHi[0] = t->BufferHi[1] = 0u;
        t->Asked = 0u;
    }
}

static void EhciSplitFill(EHCI_ISO *s, uint32_t frame, uint32_t len, bool ioc)
{
    EHCI_SITD *t = (EHCI_SITD *)&s->Itd[EhciIsoSlot(frame)];
    uint32_t pa = s->BufPa + EhciIsoSlot(frame) * s->SlotBytes;
    uint32_t parts = len ? (len + EHCI_SPLIT_BYTES - 1u) / EHCI_SPLIT_BYTES : 1u;
    t->Asked = len;
    t->Buffer[0] = pa;
    t->Buffer[1] = (pa & ~0xFFFu) + 0x1000u;
    if (!(t->EpChar & EHCI_SITD_CHAR_IN)) t->Buffer[1] |= parts | (parts > 1u ? EHCI_SITD_TP_BEGIN : 0u);
    EhciDmaBarrier();       /* all of it before the Active bit */
    t->State = EHCI_SITD_ACTIVE | (len << EHCI_SITD_LEFT_SHIFT) | (ioc ? EHCI_SITD_IOC : 0u);
    EhciDmaBarrier();
}

uint32_t EhciIsoResult(const EHCI_ISO *s, uint32_t frame, uint32_t i)
{
    if (!s->Split) return s->Itd[EhciIsoSlot(frame)].Xact[s->Phase + i * s->UframeStep];
    const EHCI_SITD *t = (const EHCI_SITD *)&s->Itd[EhciIsoSlot(frame)];
    uint32_t state = t->State, left = (state >> EHCI_SITD_LEFT_SHIFT) & EHCI_SITD_LEFT_MASK;
    return ((left < t->Asked ? t->Asked - left : 0u) << EHCI_ITD_LEN_SHIFT) |
           (state & EHCI_SITD_ACTIVE ? EHCI_ITD_ACTIVE : 0u) |
           (state & EHCI_SITD_DBE ? EHCI_ITD_DBE : 0u) |
           (state & EHCI_SITD_BABBLE ? EHCI_ITD_BABBLE : 0u) |
           (state & (EHCI_SITD_ERR | EHCI_SITD_XACT | EHCI_SITD_MISSED) ? EHCI_ITD_XACT : 0u);
}

void EhciIsoSetup(EHCI_ISO *s, EHCI_ITD *itd, uint32_t itdPa, uint32_t bufPa, const EHCI_ISO_DESC *d)
{
    uint32_t period = EhciIsoPeriod(d);
    uint32_t mult = d->Mult >= 1u && d->Mult <= 3u ? d->Mult : 1u;
    s->Itd = itd;
    s->ItdPa = itdPa;
    s->BufPa = bufPa;
    s->SlotBytes = EhciIsoSlotBytes(d);
    s->PacketBytes = EhciIsoPacketBytes(d);
    s->UframeStep = period < 8u ? period : 8u;
    s->PerFrame = 8u / s->UframeStep;
    s->FrameStep = period < 8u ? 1u : period / 8u;
    s->Phase = d->Phase % s->UframeStep;
    s->Split = d->Split;
    s->Masks = 0u;
    if (s->Split) {
        EhciSplitSetup(s, d);
        return;
    }
    for (uint32_t i = 0u; i < EHCI_ISO_FRAMES; ++i) {
        EHCI_ITD *t = &itd[i];
        uint32_t pa = bufPa + i * s->SlotBytes;
        t->Next = EHCI_LINK_T;
        for (uint32_t x = 0u; x < 8u; ++x) t->Xact[x] = 0u;
        for (uint32_t p = 0u; p < 7u; ++p) {
            t->Buffer[p] = (pa & ~0xFFFu) + p * 0x1000u;
            t->BufferHi[p] = 0u;
        }
        t->Buffer[0] |= (uint32_t)(d->Address & 0x7Fu) | ((uint32_t)(d->Endpoint & 0xFu) << 8);
        t->Buffer[1] |= (uint32_t)(d->MaxPacket & 0x7FFu) | (d->In ? EHCI_ITD_DIR_IN : 0u);
        t->Buffer[2] |= mult;
    }
}

void EhciIsoFill(EHCI_ISO *s, uint32_t frame, const uint32_t *len, uint32_t count, bool ioc)
{
    if (s->Split) {
        if (count) EhciSplitFill(s, frame, len[0] < s->PacketBytes ? len[0] : s->PacketBytes, ioc);
        return;
    }
    EHCI_ITD *t = &s->Itd[EhciIsoSlot(frame)];
    uint32_t start = (s->BufPa + EhciIsoSlot(frame) * s->SlotBytes) & 0xFFFu;
    EhciDmaBarrier();       /* the data before the transactions */
    for (uint32_t i = 0u; i < count && i < s->PerFrame; ++i) {
        uint32_t at = start + i * s->PacketBytes;
        uint32_t n = len[i] < s->PacketBytes ? len[i] : s->PacketBytes;
        t->Xact[s->Phase + i * s->UframeStep] =
            EHCI_ITD_ACTIVE | (n << EHCI_ITD_LEN_SHIFT) | (ioc && i + 1u == count ? EHCI_ITD_IOC : 0u) |
            ((at >> 12) << EHCI_ITD_PG_SHIFT) | (at & 0xFFFu);
    }
    EhciDmaBarrier();
}

bool EhciIsoEnded(const EHCI_ISO *s, uint32_t frame, uint32_t count, uint32_t now)
{
    /* Two frames later nothing of it is under way any more. */
    if ((int32_t)(now - frame) >= 2) return true;
    if ((int32_t)(now - frame) < 0) return false;
    for (uint32_t i = 0u; i < count; ++i) {
        if (EhciIsoResult(s, frame, i) & EHCI_ITD_ACTIVE) return false;
    }
    return true;
}

void EhciIsoClear(EHCI_ISO *s, uint32_t frame)
{
    if (s->Split) {
        ((EHCI_SITD *)&s->Itd[EhciIsoSlot(frame)])->State = 0u;
        EhciDmaBarrier();
        return;
    }
    EHCI_ITD *t = &s->Itd[EhciIsoSlot(frame)];
    for (uint32_t x = 0u; x < 8u; ++x) t->Xact[x] = 0u;
    EhciDmaBarrier();
}

uint32_t EhciFrameNow(EHCI_FRAME_CLOCK *k, uint32_t hw, uint64_t ticks)
{
    hw &= 0x7FFu;
    if (!k->Set) {
        k->Set = true;
        k->Frame = hw;
    } else {
        uint32_t guess = k->Frame + (uint32_t)((ticks - k->Ticks) / 10000u);
        /* The number next to the guess that ends in hw. */
        uint32_t frame = guess + (((hw - guess + 1024u) & 0x7FFu) - 1024u);
        /* A controller reset clears the counter; the number must still not go back. */
        k->Frame = (int32_t)(frame - k->Frame) < 0 ? frame + 2048u : frame;
    }
    k->Ticks = ticks;
    return k->Frame;
}

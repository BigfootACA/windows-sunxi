/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ir_decode.h"

static bool InRange(uint32_t val, uint32_t target, uint32_t tol)
{
    return (val + tol >= target) && (val <= target + tol);
}

static uint32_t RunUs(const SUNXI_IR_RX_PROFILE *prof, const SUNXI_IR_RX_RUN *r)
{
    if (!prof || prof->SampleClockHz == 0u) return (uint32_t)r->Ticks;
    uint64_t us = (r->Ticks * (uint64_t)prof->SampleDivider * 1000000ULL) / (uint64_t)prof->SampleClockHz;
    return (us > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)us;
}

static bool TryDecodeNec(const SUNXI_IR_RX_PROFILE *prof, const SUNXI_IR_RX_RUN *runs, uint32_t count, SUNXI_IR_KEY_EVENT *ev)
{
    if (count < 2u || !runs[0].Level || runs[1].Level) return false;
    if (!InRange(RunUs(prof, &runs[0]), 9000u, 1500u)) return false;

    /* NEC repeat: 9000us pulse + 2250us space + 562us pulse */
    if (InRange(RunUs(prof, &runs[1]), 2250u, 600u)) {
        ev->Protocol = SunxiIrProtoNec;
        ev->Address = 0u;
        ev->Command = 0u;
        ev->Repeat = 1u;
        ev->Scancode = 0u;
        return true;
    }

    /* Full NEC frame: 9000us pulse + 4500us space + 32 bits (64 runs) + trailing pulse */
    if (!InRange(RunUs(prof, &runs[1]), 4500u, 900u)) return false;
    if (count < 66u) return false;

    uint32_t raw = 0u;
    for (uint32_t bit = 0u; bit < 32u; ++bit) {
        const SUNXI_IR_RX_RUN *p = &runs[2u + bit * 2u];
        const SUNXI_IR_RX_RUN *s = &runs[3u + bit * 2u];
        if (!p->Level || s->Level) return false;
        if (!InRange(RunUs(prof, p), 562u, 280u)) return false;
        uint32_t sUs = RunUs(prof, s);
        if (InRange(sUs, 1687u, 450u)) {
            raw |= (1u << bit);
        } else if (!InRange(sUs, 562u, 280u)) {
            return false;
        }
    }

    uint8_t addr    = (uint8_t)(raw & 0xFFu);
    uint8_t addrInv = (uint8_t)((raw >> 8) & 0xFFu);
    uint8_t cmd     = (uint8_t)((raw >> 16) & 0xFFu);
    uint8_t cmdInv  = (uint8_t)((raw >> 24) & 0xFFu);
    if ((uint8_t)(cmd ^ cmdInv) != 0xFFu) return false;

    ev->Repeat = 0u;
    ev->Command = cmd;
    if ((uint8_t)(addr ^ addrInv) == 0xFFu) {
        ev->Protocol = SunxiIrProtoNec;
        ev->Address = addr;
        ev->Scancode = ((uint32_t)addr << 8) | cmd;
    } else {
        ev->Protocol = SunxiIrProtoNecExt;
        ev->Address = ((uint32_t)addrInv << 8) | addr;
        ev->Scancode = (ev->Address << 8) | cmd;
    }
    return true;
}

static bool TryDecodeRc5(const SUNXI_IR_RX_PROFILE *prof, const SUNXI_IR_RX_RUN *runs, uint32_t count, SUNXI_IR_KEY_EVENT *ev)
{
    if (count < 14u || !runs[0].Level) return false;
    uint32_t d0 = RunUs(prof, &runs[0]);
    if (!InRange(d0, 889u, 300u) && !InRange(d0, 1778u, 400u)) return false;

    uint8_t half[32];
    uint32_t nh = 0u;
    half[nh++] = 0u;
    for (uint32_t i = 0u; i < count && nh < 28u; ++i) {
        uint32_t d = RunUs(prof, &runs[i]);
        uint32_t units = 0u;
        if (InRange(d, 889u, 300u))       units = 1u;
        else if (InRange(d, 1778u, 450u)) units = 2u;
        else if (i + 1u == count && !runs[i].Level && d >= 1778u) units = 1u;
        else return false;
        for (uint32_t u = 0u; u < units && nh < 28u; ++u) {
            half[nh++] = runs[i].Level ? 1u : 0u;
        }
    }
    if (nh < 27u) return false;
    if (nh == 27u) half[nh++] = 0u;

    uint32_t bits = 0u;
    for (uint32_t b = 0u; b < 14u; ++b) {
        uint8_t h0 = half[b * 2u];
        uint8_t h1 = half[b * 2u + 1u];
        if (h0 == h1) return false;
        bits = (bits << 1) | ((h0 == 0u && h1 == 1u) ? 1u : 0u);
    }
    if ((bits & (1u << 13)) == 0u) return false;

    uint32_t field = (bits >> 12) & 1u;
    uint32_t addr  = (bits >> 6) & 0x1Fu;
    uint32_t cmd   = (bits & 0x3Fu) | ((field == 0u) ? 0x40u : 0u);

    ev->Protocol = SunxiIrProtoRc5;
    ev->Address = addr;
    ev->Command = cmd;
    ev->Repeat = 0u;
    ev->Scancode = (addr << 8) | cmd;
    return true;
}

bool SunxiIrDecodeRuns(
    const SUNXI_IR_RX_PROFILE *profile,
    const SUNXI_IR_RX_RUN *runs,
    uint32_t runCount,
    SUNXI_IR_KEY_EVENT *outEvent)
{
    if (!runs || runCount == 0u || !outEvent) return false;
    if (TryDecodeNec(profile, runs, runCount, outEvent)) return true;
    if (TryDecodeRc5(profile, runs, runCount, outEvent)) return true;
    return false;
}

uint32_t SunxiIrEncodeNec(
    uint8_t address,
    uint8_t command,
    IR_SEGMENT *outSegments,
    uint32_t capacity)
{
    if (!outSegments || capacity < 67u) return 0u;
    uint32_t raw = (uint32_t)address |
                   ((uint32_t)(uint8_t)(~address) << 8) |
                   ((uint32_t)command << 16) |
                   ((uint32_t)(uint8_t)(~command) << 24);
    uint32_t n = 0u;
    outSegments[n].mark = true;  outSegments[n].duration_us = 9000u; ++n;
    outSegments[n].mark = false; outSegments[n].duration_us = 4500u; ++n;
    for (uint32_t b = 0u; b < 32u; ++b) {
        outSegments[n].mark = true;  outSegments[n].duration_us = 562u; ++n;
        outSegments[n].mark = false; outSegments[n].duration_us = ((raw >> b) & 1u) ? 1687u : 562u; ++n;
    }
    outSegments[n].mark = true; outSegments[n].duration_us = 562u; ++n;
    return n;
}

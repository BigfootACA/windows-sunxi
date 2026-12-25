/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Isochronous endpoints: a ring of iTDs or siTDs, one per frame (EHCI 1.0
 * sections 3.3 and 4.7). Free of WDF, tested by test_ehci_hw.c.
 */
#pragma once

#include "ehci_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

/* iTD with the 64-bit buffer pointers of Appendix B; the high dwords stay zero. */
typedef struct _EHCI_ITD {
    volatile uint32_t Next;
    volatile uint32_t Xact[8];
    volatile uint32_t Buffer[7];
    volatile uint32_t BufferHi[7];
    uint32_t Pad[9];
} EHCI_ITD;                                /* 128 bytes, 32-byte aligned */

#define EHCI_LINK_ITD             0u          /* link pointer type */

#define EHCI_ITD_ACTIVE           (1u << 31)
#define EHCI_ITD_DBE              (1u << 30)
#define EHCI_ITD_BABBLE           (1u << 29)
#define EHCI_ITD_XACT             (1u << 28)
#define EHCI_ITD_ERRORS           (EHCI_ITD_DBE | EHCI_ITD_BABBLE | EHCI_ITD_XACT)
#define EHCI_ITD_LEN_SHIFT        16u
#define EHCI_ITD_LEN_MASK         0xFFFu
#define EHCI_ITD_IOC              (1u << 15)
#define EHCI_ITD_PG_SHIFT         12u
#define EHCI_ITD_DIR_IN           (1u << 11)

/*
 * siTD, for full-speed endpoints behind a high-speed hub (EHCI 1.0 sections
 * 3.4 and 4.12.3): one packet per frame, moved in split transactions of up to
 * 188 bytes. It takes the place of an iTD in the ring.
 */
typedef struct _EHCI_SITD {
    volatile uint32_t Next;
    volatile uint32_t EpChar;
    volatile uint32_t Masks;               /* micro-frames of the start and the complete splits */
    volatile uint32_t State;
    volatile uint32_t Buffer[2];
    volatile uint32_t Back;
    volatile uint32_t BufferHi[2];
    uint32_t Asked;                        /* ours: bytes handed over */
    uint32_t Pad[22];
} EHCI_SITD;                               /* 128 bytes like EHCI_ITD */

#define EHCI_LINK_SITD            4u

#define EHCI_SITD_IOC             (1u << 31)
#define EHCI_SITD_LEFT_SHIFT      16u
#define EHCI_SITD_LEFT_MASK       0x3FFu
#define EHCI_SITD_ACTIVE          (1u << 7)
#define EHCI_SITD_ERR             (1u << 6)   /* ERR response from the hub */
#define EHCI_SITD_DBE             (1u << 5)
#define EHCI_SITD_BABBLE          (1u << 4)
#define EHCI_SITD_XACT            (1u << 3)
#define EHCI_SITD_MISSED          (1u << 2)   /* missed micro-frame */
#define EHCI_SITD_CHAR_IN         (1u << 31)
#define EHCI_SITD_TP_BEGIN        (1u << 3)   /* first part of several; 0: all in one */

#define EHCI_SPLIT_BYTES          188u        /* full-speed bytes in a micro-frame */

/*
 * iTD i hangs in every frame list entry whose number is i modulo
 * EHCI_ISO_FRAMES, all the time the endpoint is linked. Without an Active
 * transaction the controller passes over it, so after linking only
 * transactions change and nothing has to be unlinked to start or stop.
 *
 * A frame may be filled from EHCI_ISO_LEAD frames ahead (the controller may
 * have read the current and the next one, HCCPARAMS isochronous scheduling
 * threshold) up to EHCI_ISO_AHEAD (beyond that, the controller still reaches
 * the same iTD for an earlier frame).
 */
#define EHCI_ISO_FRAMES           32u
#define EHCI_ISO_LEAD             2u
#define EHCI_ISO_AHEAD            (EHCI_ISO_FRAMES - 2u)

typedef struct _EHCI_ISO_DESC {
    uint8_t  Address;
    uint8_t  Endpoint;
    bool     In;
    uint16_t MaxPacket;
    uint8_t  Mult;
    uint8_t  Interval;       /* bInterval */
    uint8_t  Phase;          /* first micro-frame; taken modulo the period */
    bool     Split;          /* full speed behind the hub below */
    uint8_t  HubAddress;
    uint8_t  HubPort;
} EHCI_ISO_DESC;

typedef struct _EHCI_ISO {
    EHCI_ITD *Itd;           /* EHCI_ISO_FRAMES in a row */
    uint32_t ItdPa;
    uint32_t BufPa;
    uint32_t SlotBytes;      /* buffer of one frame */
    uint32_t PacketBytes;    /* most bytes of one packet: max packet * mult */
    uint32_t PerFrame;       /* packets in a frame that has any */
    uint32_t FrameStep;      /* frames between them */
    uint32_t UframeStep;
    uint32_t Phase;
    bool     Split;
    uint32_t Masks;          /* as in EHCI_SITD */
} EHCI_ISO;

/* Buffer bytes one frame needs, 0 if the endpoint cannot be served (period too long). */
uint32_t EhciIsoSlotBytes(const EHCI_ISO_DESC *d);

/* The iTDs must not be linked yet. itdPa 32-byte aligned, bufPa page-aligned. */
void EhciIsoSetup(EHCI_ISO *s, EHCI_ITD *itd, uint32_t itdPa, uint32_t bufPa, const EHCI_ISO_DESC *d);

/* The first micro-frame that keeps the busiest one lowest; *most is its load then. */
uint8_t EhciIsoPickPhase(const uint32_t load[8], const EHCI_ISO_DESC *d, uint32_t *most);

/*
 * The same for a split endpoint. load is what the hub has to move at full
 * speed for the splits started in each micro-frame.
 */
uint8_t EhciSplitPickPhase(const uint32_t load[8], const EHCI_ISO_DESC *d, uint32_t *most);

/* Add the endpoint to such a load, and to the load of the high-speed bus. */
void EhciSplitAddLoad(const EHCI_ISO *s, uint32_t hub[8], uint32_t bus[8]);

/* Link pointer to the descriptor of a slot. */
static inline uint32_t EhciIsoLink(const EHCI_ISO *s, uint32_t slot)
{
    return (s->ItdPa + slot * (uint32_t)sizeof(EHCI_ITD)) | (s->Split ? EHCI_LINK_SITD : EHCI_LINK_ITD);
}

static inline uint32_t EhciIsoSlot(uint32_t frame) { return frame % EHCI_ISO_FRAMES; }
/* Where packet i of a frame has its data, from the start of the buffer. */
static inline uint32_t EhciIsoOffset(const EHCI_ISO *s, uint32_t frame, uint32_t i)
{
    return EhciIsoSlot(frame) * s->SlotBytes + i * s->PacketBytes;
}

/* Hand count packets for the frame to the controller; len[i] is what to send, or room to receive. */
void EhciIsoFill(EHCI_ISO *s, uint32_t frame, const uint32_t *len, uint32_t count, bool ioc);

/*
 * The controller has finished the packets of the frame, or has passed it
 * without them (a transaction is then still Active).
 */
bool EhciIsoEnded(const EHCI_ISO *s, uint32_t frame, uint32_t count, uint32_t now);

/* Transaction dword of packet i; the state of a siTD is put into the same form. */
uint32_t EhciIsoResult(const EHCI_ISO *s, uint32_t frame, uint32_t i);
static inline uint32_t EhciIsoLength(uint32_t xact) { return (xact >> EHCI_ITD_LEN_SHIFT) & EHCI_ITD_LEN_MASK; }

/* Take the frame's packets back. The controller may still be moving one of them. */
void EhciIsoClear(EHCI_ISO *s, uint32_t frame);

/*
 * The controller counts 2048 frames, drivers a 32-bit number that only grows.
 * hw is FRINDEX / 8, ticks a clock with 10000 per frame. Called now and then,
 * the clock only tells how often the counter has wrapped since the last call.
 */
typedef struct _EHCI_FRAME_CLOCK {
    uint32_t Frame;
    uint64_t Ticks;
    bool     Set;
} EHCI_FRAME_CLOCK;
uint32_t EhciFrameNow(EHCI_FRAME_CLOCK *k, uint32_t hw, uint64_t ticks);

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Isochronous endpoints: a ring of isochronous TDs, one packet each (OpenHCI
 * 1.0a section 4.3.2). Free of WDF, tested by test_ohci_hw.c.
 */
#pragma once

#include "ohci_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _OHCI_ISO_TD {
    volatile uint32_t Control;
    volatile uint32_t BufferPage0;
    volatile uint32_t NextTD;
    volatile uint32_t BufferEnd;
    volatile uint16_t Psw[8];
} OHCI_ISO_TD;                             /* 32 bytes, 32-byte aligned */

#define OHCI_ITD_SF_MASK          0xFFFFu     /* first frame */
#define OHCI_ITD_PSW_NOT_ACCESSED 0xE000u
#define OHCI_ITD_PSW_SIZE_MASK    0x07FFu
#define OHCI_ITD_PSW_CC_SHIFT     12u

/*
 * The controller compares the TD at the head of the queue with the frame
 * number: one of a later frame waits, one of an earlier frame is retired with
 * OHCI_TD_CC_DATAOVERRUN and no data. So packets can be queued long before
 * their frame, and nothing has to be done at a certain time.
 *
 * One TD of the ring is always the empty one that TailP points at.
 */
#define OHCI_ISO_TDS              64u
#define OHCI_ISO_LEAD             2u          /* frames; the controller may be at the next one already */
#define OHCI_ISO_MAX_STEP         128u        /* a full ring stays within half the 16-bit frame number */
#define OHCI_ISO_MAX_PACKET       1023u

typedef struct _OHCI_ISO {
    OHCI_ED *Ed;
    OHCI_ISO_TD *Td;         /* OHCI_ISO_TDS in a row */
    uint32_t TdPa;
    uint32_t BufPa;
    uint32_t SlotBytes;      /* buffer of one TD */
    uint32_t Head;           /* oldest TD not taken back */
    uint32_t Count;          /* TDs from there on that hold a packet */
    uint32_t Frame[OHCI_ISO_TDS];
} OHCI_ISO;

/* Frames between two packets for a bInterval, 0 if that is not supported. */
uint32_t OhciIsoFrameStep(uint8_t interval);

/* Buffer bytes of one TD; the ring needs OHCI_ISO_TDS of them, page-aligned. */
uint32_t OhciIsoSlotBytes(uint32_t maxPacket);

uint32_t OhciMakeIsoEdControl(uint8_t devAddr, uint8_t epNum, uint16_t maxPacket, bool in, bool skip);

/*
 * Empty the ring and point the ED at it. The controller must not be using the
 * ED: not linked, or skipped since the last frame. tdPa is 32-byte aligned.
 */
void OhciIsoSetup(OHCI_ISO *s, OHCI_ED *ed, OHCI_ISO_TD *td, uint32_t tdPa, uint32_t bufPa, uint32_t slotBytes);
void OhciIsoReset(OHCI_ISO *s);

static inline bool OhciIsoFull(const OHCI_ISO *s) { return s->Count >= OHCI_ISO_TDS - 1u; }
/* The TD the next OhciIsoPush uses. */
static inline uint32_t OhciIsoNext(const OHCI_ISO *s) { return (s->Head + s->Count) % OHCI_ISO_TDS; }
/* Where that TD has its data, from the start of the buffer. */
static inline uint32_t OhciIsoOffset(const OHCI_ISO *s, uint32_t td) { return td * s->SlotBytes; }

/* Queue one packet of len bytes (or with that much room) for a frame. The ring must not be full. */
void OhciIsoPush(OHCI_ISO *s, uint32_t frame, uint32_t len, bool irq);

/*
 * The oldest TD, if the controller is done with it. *cc is a condition code
 * (OHCI_TD_CC_NOTACCESSED_HI: its frame had passed before the controller got
 * to it), *size what an IN packet has brought.
 */
bool OhciIsoPeek(const OHCI_ISO *s, uint32_t now, uint32_t *td, uint32_t *cc, uint32_t *size);
void OhciIsoPop(OHCI_ISO *s);

/*
 * The controller counts 65536 frames, drivers a 32-bit number that only grows.
 * hw is HcFmNumber, ticks a clock with 10000 per frame; the clock only tells
 * how often the counter has wrapped since the last call.
 */
typedef struct _OHCI_FRAME_CLOCK {
    uint32_t Frame;
    uint64_t Ticks;
    bool     Set;
} OHCI_FRAME_CLOCK;
uint32_t OhciFrameNow(OHCI_FRAME_CLOCK *k, uint32_t hw, uint64_t ticks);

/* In driver.c, or in the test. */
void OhciDmaBarrier(void);

#ifdef __cplusplus
}
#endif

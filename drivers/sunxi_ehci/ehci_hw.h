/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * EHCI 1.0 register layout, schedule structures and the hardware-independent
 * helpers sunxi_ehci uses (port status translation, QH / qTD encoding,
 * completion decoding). Kept free of WDF so test_ehci_hw.c can run them on
 * the build host.
 */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef INT32  int32_t;
typedef UINT64 uint64_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true TRUE
#endif
#ifndef false
#define false FALSE
#endif
#endif
#else
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Capability registers (offset 0) */
#define EHCI_CAP_CAPLENGTH        0x00u   /* byte; HCIVERSION in bits 31:16 of the dword */
#define EHCI_CAP_HCSPARAMS        0x04u
#define EHCI_CAP_HCCPARAMS        0x08u
#define EHCI_HCS_N_PORTS(x)       ((x) & 0xFu)
#define EHCI_HCS_PPC              (1u << 4)
#define EHCI_HCC_64BIT            (1u << 0)

/* Operational registers (offset CAPLENGTH) */
#define EHCI_OP_USBCMD            0x00u
#define EHCI_OP_USBSTS            0x04u
#define EHCI_OP_USBINTR           0x08u
#define EHCI_OP_FRINDEX           0x0Cu
#define EHCI_OP_CTRLDSSEGMENT     0x10u
#define EHCI_OP_PERIODICLISTBASE  0x14u
#define EHCI_OP_ASYNCLISTADDR     0x18u
#define EHCI_OP_CONFIGFLAG        0x40u
#define EHCI_OP_PORTSC(p)         (0x44u + 4u * (p))
#define EHCI_MAX_PORTS            15u
#define EHCI_MIN_MMIO_BYTES       0x100u

#define EHCI_CMD_RS               (1u << 0)
#define EHCI_CMD_HCRESET          (1u << 1)
#define EHCI_CMD_PSE              (1u << 4)
#define EHCI_CMD_ASE              (1u << 5)
#define EHCI_CMD_IAAD             (1u << 6)
#define EHCI_CMD_ITC_1            (1u << 16)  /* interrupt threshold: 1 micro-frame */

#define EHCI_STS_USBINT           (1u << 0)
#define EHCI_STS_USBERRINT        (1u << 1)
#define EHCI_STS_PCD              (1u << 2)
#define EHCI_STS_FLR              (1u << 3)
#define EHCI_STS_HSE              (1u << 4)
#define EHCI_STS_IAA              (1u << 5)
#define EHCI_STS_HCHALTED         (1u << 12)
#define EHCI_STS_PSS              (1u << 14)
#define EHCI_STS_ASS              (1u << 15)
#define EHCI_STS_ACK_MASK         0x3Fu

#define EHCI_INTR_ENABLE          (EHCI_STS_USBINT | EHCI_STS_USBERRINT | EHCI_STS_PCD | EHCI_STS_HSE)

#define EHCI_PORT_CCS             (1u << 0)
#define EHCI_PORT_CSC             (1u << 1)   /* RWC */
#define EHCI_PORT_PE              (1u << 2)
#define EHCI_PORT_PEC             (1u << 3)   /* RWC */
#define EHCI_PORT_OCA             (1u << 4)
#define EHCI_PORT_OCC             (1u << 5)   /* RWC */
#define EHCI_PORT_FPR             (1u << 6)
#define EHCI_PORT_SUSP            (1u << 7)
#define EHCI_PORT_PR              (1u << 8)
#define EHCI_PORT_LS_MASK         (3u << 10)
#define EHCI_PORT_LS_K            (1u << 10)  /* line status K: low-speed device */
#define EHCI_PORT_PP              (1u << 12)
#define EHCI_PORT_OWNER           (1u << 13)
#define EHCI_PORT_RWC             (EHCI_PORT_CSC | EHCI_PORT_PEC | EHCI_PORT_OCC)

/* Link pointers */
#define EHCI_LINK_T               1u
#define EHCI_LINK_QH              (1u << 1)

/*
 * Schedule structures. 64-bit capable controllers use the Appendix B layout
 * (extra BufferHi dwords); both layouts are allocated and the high dwords
 * stay zero because all DMA memory is below 4 GiB.
 */
typedef struct _EHCI_QTD {
    volatile uint32_t Next;
    volatile uint32_t AltNext;
    volatile uint32_t Token;
    volatile uint32_t Buffer[5];
    volatile uint32_t BufferHi[5];
    uint32_t Pad[3];
} EHCI_QTD;                                /* 64 bytes, 32-byte aligned */

typedef struct _EHCI_QH {
    volatile uint32_t Horizontal;
    volatile uint32_t EpChar;
    volatile uint32_t EpCaps;
    volatile uint32_t Current;
    /* overlay */
    volatile uint32_t Next;
    volatile uint32_t AltNext;
    volatile uint32_t Token;
    volatile uint32_t Buffer[5];
    volatile uint32_t BufferHi[5];
    uint32_t Pad[15];
} EHCI_QH;                                 /* 128 bytes, 32-byte aligned */

/* qTD token */
#define EHCI_TD_ACTIVE            (1u << 7)
#define EHCI_TD_HALTED            (1u << 6)
#define EHCI_TD_DBE               (1u << 5)
#define EHCI_TD_BABBLE            (1u << 4)
#define EHCI_TD_XACT              (1u << 3)
#define EHCI_TD_MMF               (1u << 2)
#define EHCI_TD_STATUS_MASK       0xFFu
#define EHCI_TD_PID_OUT           (0u << 8)
#define EHCI_TD_PID_IN            (1u << 8)
#define EHCI_TD_PID_SETUP         (2u << 8)
#define EHCI_TD_CERR_3            (3u << 10)
#define EHCI_TD_IOC               (1u << 15)
#define EHCI_TD_BYTES_SHIFT       16u
#define EHCI_TD_BYTES_MASK        0x7FFFu
#define EHCI_TD_DT                (1u << 31)
#define EHCI_TD_MAX_BYTES         0x4000u     /* 16 KiB: page-aligned, a multiple of every max packet */

/* QH endpoint characteristics / capabilities */
#define EHCI_QH_EPS_FULL          0u
#define EHCI_QH_EPS_LOW           1u
#define EHCI_QH_EPS_HIGH          2u
#define EHCI_QH_DTC               (1u << 14)
#define EHCI_QH_HEAD              (1u << 15)
#define EHCI_QH_CTRL_EP           (1u << 27)

#define EHCI_FRAME_LIST_ENTRIES   1024u

typedef struct _EHCI_HW_IO {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t off);
    void (*Write32)(void *ctx, uint32_t off, uint32_t val);
    void (*DelayUs)(void *ctx, uint32_t us);
} EHCI_HW_IO;

typedef struct _EHCI_EP_DESC {
    uint8_t  Address;        /* device address */
    uint8_t  Endpoint;       /* endpoint number 0..15 */
    uint8_t  Speed;          /* EHCI_QH_EPS_* */
    bool     Control;
    bool     Periodic;       /* interrupt endpoint */
    uint16_t MaxPacket;      /* 11 bits */
    uint8_t  Mult;           /* high-bandwidth multiplier 1..3 (periodic, high speed) */
    uint8_t  Interval;       /* bInterval as in the descriptor */
    uint8_t  HubAddr;        /* transaction translator hub (full / low speed only) */
    uint8_t  HubPort;
} EHCI_EP_DESC;

/* QH DWORD1 / DWORD2 for an endpoint (Horizontal, overlay set by the caller). */
uint32_t EhciQhEpChar(const EHCI_EP_DESC *ep);
uint32_t EhciQhEpCaps(const EHCI_EP_DESC *ep);

/*
 * Fill one qTD: PID, toggle, IOC, buffer pointers for [pa, pa+len) (len <=
 * EHCI_TD_MAX_BYTES with pa page-aligned, or any range within five pages).
 */
void EhciInitQtd(EHCI_QTD *td, uint32_t pid, bool toggle, bool ioc, uint32_t pa, uint32_t len,
                 uint32_t next, uint32_t altNext);

/* Writes before it reach memory before writes after it. Provided by the user of this file. */
void EhciDmaBarrier(void);

/*
 * Start a transfer on a linked QH whose overlay is not Active. The controller
 * visits the QH all the time and advances the queue as soon as the overlay is
 * neither Active nor Halted and has a valid next pointer; from then on it
 * writes the overlay itself. So: EhciParkQh, fill the qTDs, EhciArmQh.
 *
 * EhciParkQh leaves nothing to advance to, then clears the status (Halted
 * too) and keeps data toggle and ping state. EhciArmQh is one write.
 */
void EhciParkQh(EHCI_QH *qh);
void EhciArmQh(EHCI_QH *qh, uint32_t firstTdPa);

/* Bytes still to transfer in a completed qTD. */
static inline uint32_t EhciQtdRemaining(const EHCI_QTD *td)
{
    return (td->Token >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK;
}

/*
 * Port status for a USB 2.0 hub GET_STATUS(port): wPortStatus in the low
 * half, wPortChange in the high half. softChange carries C_SUSPEND (bit 2)
 * and C_RESET (bit 4) that EHCI has no register bits for.
 */
uint32_t EhciHubPortStatus(uint32_t portsc, bool ppc, uint16_t softChange);

/* PORTSC value to write with the RWC change bits masked out, then set / clear. */
static inline uint32_t EhciPortWrite(uint32_t portsc, uint32_t set, uint32_t clear)
{
    return ((portsc & ~EHCI_PORT_RWC) & ~clear) | set;
}

/* A733 User Manual v0.91 sections 18.5-18.6 (PDF pp. 1365-1368):
 * EHCI 1.0, one USB1 root port shared with OHCI. EHCI 1.0 table 2-16
 * (pp. 26, 28-29): bits 22:20 gate over-current/disconnect/connect, not
 * an attached device's resume K. Preserve them on all PORTSC updates. */
#define EHCI_PORT_WKCN           (1u << 20)
#define EHCI_PORT_WKDS           (1u << 21)
#define EHCI_PORT_WKOC           (1u << 22)

#define EHCI_RESUME_MS           20u
#define EHCI_RESUME_SETTLE_MS    2u
#define EHCI_MS_TO_TICKS(ms)     ((uint64_t)(ms) * 10000u)
#define SOFT_C_SUSPEND           0x0004u
#define SOFT_C_RESET             0x0010u

typedef enum _EHCI_PORT_OP {
    PortOpNone, PortOpReset, PortOpResume, PortOpResumeCheck, PortOpResumeFailed
} EHCI_PORT_OP;

typedef struct _EHCI_PORT_STATE {
    EHCI_PORT_OP Op;
    uint16_t Change;
    uint64_t Due;              /* interrupt time in 100 ns units, one timer per port */
} EHCI_PORT_STATE;

/* A host request may also need to assert FPR. Hardware already did so on
 * remote resume. Repeated observations never move an existing deadline. */
bool EhciBeginResume(EHCI_PORT_STATE *port, uint32_t ps, bool ppc, bool host, uint64_t now);

/* Once the deadline expires, end the K state. Only latch C_SUSPEND after
 * hardware reports both FPR and SUSP clear. A stuck port is not rearmed
 * until the signal goes away or a new reset/host request supersedes it. */
bool EhciFinishResume(EHCI_PORT_STATE *port, const EHCI_HW_IO *io, uint32_t opBase,
                      uint32_t index, bool ppc, uint64_t now);

/*
 * Completion of one transfer: qTDs [0, count) in schedule order, data qTDs
 * [dataFirst, dataLast] with lengths lens[]. A short data qTD ends a bulk /
 * interrupt transfer (its AltNext points at the stop qTD) but a control
 * transfer still runs its status qTD (AltNext = status).
 */
typedef struct _EHCI_SCAN {
    bool     Done;
    bool     Error;
    bool     Short;
    uint32_t TokenStatus;   /* status bits of the qTD that halted */
    uint32_t DataBytes;
} EHCI_SCAN;

void EhciScan(const EHCI_QTD *const *tds, const uint32_t *lens, uint32_t count,
              uint32_t dataFirst, uint32_t dataLast, bool control, EHCI_SCAN *out);


/*
 * A ring of single-qTD transfers on one bulk QH, extended while the
 * controller runs it. Every qTD owns one buffer slot and always points at its
 * successor, for a short packet too, so after setup only tokens change. The
 * qTD behind the newest one is never Active: there the controller waits
 * (EHCI 4.10.2), and one token write hands it the next transfer.
 */
#define EHCI_RING_MAX             16u
#define EHCI_RING_TD_BYTES        0x5000u     /* five whole pages, the most one qTD holds */

typedef struct _EHCI_RING {
    EHCI_QH  *Qh;
    EHCI_QTD *Td;           /* Size qTDs in a row */
    uint32_t TdPa;
    uint32_t Size;
    uint32_t Pid;
    uint32_t Head;          /* oldest transfer on the controller */
    uint32_t Count;         /* transfers on the controller, at most Size - 1 */
    bool     On;            /* the overlay follows the ring */
    uint32_t Len[EHCI_RING_MAX];
} EHCI_RING;

typedef struct _EHCI_RING_DONE {
    uint32_t Slot;
    uint32_t Bytes;
    uint32_t TokenStatus;   /* status bits if it halted, otherwise 0 */
} EHCI_RING_DONE;

/* slotBytes: whole pages, at most EHCI_RING_TD_BYTES; bufPa page-aligned. */
void EhciRingSetup(EHCI_RING *r, EHCI_QH *qh, EHCI_QTD *td, uint32_t tdPa, uint32_t size,
                   uint32_t bufPa, uint32_t slotBytes, uint32_t pid);
static inline bool EhciRingFull(const EHCI_RING *r) { return r->Count + 1u >= r->Size; }
/* The slot the next push uses: fill it first. */
static inline uint32_t EhciRingSlot(const EHCI_RING *r) { return (r->Head + r->Count) % r->Size; }
/* Not when full. With the ring off the overlay must not be Active. */
void EhciRingPush(EHCI_RING *r, uint32_t len);
/*
 * Take the oldest transfer if it has ended. If it halted, the ring is off and
 * empty afterwards: the younger transfers have not run and must be pushed again.
 */
bool EhciRingPop(EHCI_RING *r, EHCI_RING_DONE *done);
/*
 * The QH is off the schedule and everything finished has been popped: empty
 * the ring. Returns the bytes the oldest transfer (slot Head) had moved. The
 * caller idles the overlay, which keeps the data toggle.
 */
uint32_t EhciRingStop(EHCI_RING *r);
/* Halt and reset the controller; false if it does not respond. */
bool EhciHwReset(const EHCI_HW_IO *io, uint32_t opBase);

#ifdef __cplusplus
}
#endif

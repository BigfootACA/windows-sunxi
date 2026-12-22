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

/* Halt and reset the controller; false if it does not respond. */
bool EhciHwReset(const EHCI_HW_IO *io, uint32_t opBase);

#ifdef __cplusplus
}
#endif

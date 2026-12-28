/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef SUNXI_GMAC_KERNEL
typedef UINT8 GMAC_U8;
typedef UINT16 GMAC_U16;
typedef UINT32 GMAC_U32;
typedef UINT64 GMAC_U64;
typedef BOOLEAN GMAC_BOOL;
#else
#include <stdint.h>
typedef uint8_t GMAC_U8;
typedef uint16_t GMAC_U16;
typedef uint32_t GMAC_U32;
typedef uint64_t GMAC_U64;
typedef int GMAC_BOOL;
#endif

#define GMAC_A5E_COMPATIBLE "allwinner,sun55i-a523-gmac0"
#define GMAC_EMAC_COMPATIBLE "allwinner,sun50i-a64-emac"
#define GMAC_EQOS_COMPATIBLE "allwinner,sunxi-gmac-210"
#define GMAC_A5E_MMIO_BASE 0x04500000u
#define GMAC_A5E_MMIO_LENGTH 0x10000u
#define GMAC_A5E_GSIV 78u
#define GMAC_A5E_PHY 1u
#define GMAC_EQOS_MMIO_MIN 0x1200u

#define GMAC_RING_SLOTS 64u
#define GMAC_DESC_BYTES 16u
#define GMAC_BUFFER_STRIDE 2048u
#define GMAC_RX_BUFFER_BYTES 2044u
#define GMAC_FRAME_NO_FCS_MAX 1518u
#define GMAC_FRAME_NO_FCS_MIN 60u

typedef enum {
    GmacOk,
    GmacEmpty,
    GmacBusy,
    GmacInvalid,
    GmacFailed,
    GmacCancelled,
    GmacTimedOut,
    GmacDropped
} GMAC_RESULT;

typedef enum {
    GmacRxNoFault,
    GmacRxDiscardedFrame,
    GmacRxErroredFrame
} GMAC_RX_FAULT;

typedef struct {
    GMAC_U64 RawMmio;
    GMAC_U64 TranslatedMmio;
    GMAC_U32 MmioLength;
    GMAC_U32 RawGsiv;
    GMAC_U32 MdioParentHz;
    GMAC_U8 Mac[6];
    GMAC_U32 PhyAddr;
    GMAC_U32 CsrClockRange;
    GMAC_BOOL IsEqos;
} GMAC_PLATFORM;

typedef struct {
    GMAC_U64 Descriptors;
    GMAC_U64 Buffers;
} GMAC_DMA_LAYOUT;

// DMA descriptors are 16-byte little-endian records. CPU access uses aligned
// 32-bit words. The Windows implementation is restricted to little-endian
// ARM64 and supplies device barriers and coherent/uncached DMA mappings.
typedef struct {
    volatile GMAC_U32 Status;
    volatile GMAC_U32 Control;
    volatile GMAC_U32 Buffer;
    volatile GMAC_U32 Next;
} GMAC_DESCRIPTOR;

typedef struct {
    GMAC_U64 Generation;
    GMAC_U32 Slot;
} GMAC_TICKET;

typedef struct {
    void *Context;
    void (*Release)(void *context);
    void (*Acquire)(void *context);
} GMAC_DMA_ORDER;

typedef struct {
    GMAC_U64 Cookie;
    GMAC_BOOL Cancelled;
} GMAC_TX_SLOT;

typedef struct {
    GMAC_DESCRIPTOR *Tx;
    GMAC_DESCRIPTOR *Rx;
    GMAC_DMA_ORDER Order;
    GMAC_TX_SLOT Pending[GMAC_RING_SLOTS];
    GMAC_U64 Generation;
    GMAC_U32 TxHead;
    GMAC_U32 TxUsed;
    GMAC_U32 RxHead;
    GMAC_U32 TxDescBase;
    GMAC_U32 RxDescBase;
    GMAC_U32 TxBufBase;
    GMAC_U32 RxBufBase;
    GMAC_BOOL Eqos;
    GMAC_BOOL Accepting;
    GMAC_BOOL RxBorrowed;
    GMAC_BOOL RxDiscard;
    GMAC_BOOL RxFragmentError;
} GMAC_RINGS;

typedef struct {
    void *Context;
    GMAC_U32 (*Read)(void *context, GMAC_U32 offset);
    void (*Write)(void *context, GMAC_U32 offset, GMAC_U32 value);
    void (*Step)(void *context);
} GMAC_CSR_IO;

typedef struct {
    GMAC_U32 Mbps;
    GMAC_BOOL FullDuplex;
} GMAC_LINK;

GMAC_BOOL GmacValidPlatform(const GMAC_PLATFORM *platform);
GMAC_BOOL GmacMdioClock(GMAC_U32 parentHz, GMAC_U32 *selector);
GMAC_RESULT GmacMdioRead(const GMAC_CSR_IO *io, GMAC_U32 selector, GMAC_U32 phy,
    GMAC_U32 reg, GMAC_U16 *value);
GMAC_RESULT GmacReadLink(const GMAC_CSR_IO *io, GMAC_U32 selector, GMAC_LINK *link);
GMAC_BOOL GmacLinkControl(const GMAC_LINK *link, GMAC_U32 *speedDuplexBits);

// Requires mapped OS-owned DMA allocations, each buffer span exclusive to
// this NIC. Bind only with local DMA confirmed stopped. Caller serializes
// TX/RX/stop and exclusively owns ring storage and payload synchronization.
GMAC_RESULT GmacBindRings(GMAC_RINGS *rings, GMAC_DESCRIPTOR *tx, GMAC_DESCRIPTOR *rx,
    const GMAC_DMA_LAYOUT *txLayout, const GMAC_DMA_LAYOUT *rxLayout,
    const GMAC_DMA_ORDER *order, const GMAC_CSR_IO *io);
GMAC_RESULT GmacTxQueue(GMAC_RINGS *rings, GMAC_U32 bytes, GMAC_U64 cookie);
GMAC_RESULT GmacTxCancel(GMAC_RINGS *rings, GMAC_U64 cookie);
// The observed wire status is distinct from the request's cancel result.
GMAC_RESULT GmacTxComplete(GMAC_RINGS *rings, GMAC_U64 *cookie, GMAC_RESULT *wire);
GMAC_RESULT GmacRxPeek(GMAC_RINGS *rings, GMAC_TICKET *ticket, GMAC_U32 *bytes,
    GMAC_RX_FAULT *fault);
GMAC_RESULT GmacRxReturn(GMAC_RINGS *rings, const GMAC_TICKET *ticket);
void GmacCloseAdmission(GMAC_RINGS *rings);
// Complete each in-flight TX once after verified local DMA stop. RX can be
// rearmed only by a fresh bind after every borrowed receive is returned.
GMAC_RESULT GmacAbortStopped(GMAC_RINGS *rings, const GMAC_CSR_IO *io, GMAC_U64 *cookie);
// Same rundown after the platform has fenced DMA without accessing MMIO.
GMAC_RESULT GmacAbortFenced(GMAC_RINGS *rings, GMAC_U64 *cookie);
GMAC_BOOL GmacRxReady(const GMAC_RINGS *rings);

// These helpers model a bounded local operation. Connect the IO callbacks
// only after a successful exclusive firmware handoff. No shared reset/CCU.
GMAC_U32 GmacInterruptAck(const GMAC_CSR_IO *io, GMAC_U32 enabled);
GMAC_RESULT GmacStopDma(const GMAC_CSR_IO *io);
// Local reset only after IRQ/DPC rundown and confirmed release of all packets.
GMAC_RESULT GmacResetStopped(const GMAC_RINGS *rings, const GMAC_CSR_IO *io);

// Synopsys DWC Ethernet QoS (allwinner,sunxi-gmac-210 / snps,dwmac-5.20)
GMAC_RESULT GmacEqosMdioRead(const GMAC_CSR_IO *io, GMAC_U32 csrRange, GMAC_U32 phy,
    GMAC_U32 reg, GMAC_U16 *value);
GMAC_RESULT GmacEqosReadLink(const GMAC_CSR_IO *io, GMAC_U32 csrRange, GMAC_U32 phy,
    GMAC_LINK *link);
GMAC_RESULT GmacEqosProgramLink(const GMAC_CSR_IO *io, const GMAC_LINK *link);
void GmacEqosProgramFilter(const GMAC_CSR_IO *io, GMAC_BOOL promiscuous);
GMAC_U32 GmacEqosInterruptAck(const GMAC_CSR_IO *io);
GMAC_RESULT GmacEqosStopDma(const GMAC_CSR_IO *io);
GMAC_RESULT GmacEqosResetStopped(const GMAC_RINGS *rings, const GMAC_CSR_IO *io);

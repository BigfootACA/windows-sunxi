/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <ndis.h>
#include "../../lib/sunxi_common/sunxi_log.h"
#include "gmac_adapter.h"
#include "gmac_drain.h"
#include "gmac_media.h"

#define GMAC_TAG 'cMgS'
#define GMAC_RX_DESC_OFFSET (GMAC_RING_SLOTS * GMAC_DESC_BYTES)
#define GMAC_TX_DATA_OFFSET 4096u
#define GMAC_RX_DATA_OFFSET (GMAC_TX_DATA_OFFSET + GMAC_RING_SLOTS * GMAC_BUFFER_STRIDE)
#define GMAC_COMMON_LENGTH (GMAC_RX_DATA_OFFSET + GMAC_RING_SLOTS * GMAC_BUFFER_STRIDE)
#define GMAC_IRQS 0x0301u
#define GMAC_FILTERS (NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST | \
    NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_PROMISCUOUS | NDIS_PACKET_TYPE_MULTICAST)
#define GMAC_MULTICAST_MAX 32u
#define GMAC_STAT_FLAGS(F) ( \
    F(DIRECTED_FRAMES_RCV) | F(MULTICAST_FRAMES_RCV) | F(BROADCAST_FRAMES_RCV) | \
    F(DIRECTED_FRAMES_XMIT) | F(MULTICAST_FRAMES_XMIT) | F(BROADCAST_FRAMES_XMIT) | \
    F(DIRECTED_BYTES_RCV) | F(MULTICAST_BYTES_RCV) | F(BROADCAST_BYTES_RCV) | \
    F(DIRECTED_BYTES_XMIT) | F(MULTICAST_BYTES_XMIT) | F(BROADCAST_BYTES_XMIT) | \
    F(BYTES_RCV) | F(BYTES_XMIT) | F(RCV_DISCARDS) | F(RCV_ERROR) | F(XMIT_ERROR))
#define GMAC_STATS_VALID(field) NDIS_STATISTICS_FLAGS_VALID_##field
#define GMAC_STATS_SUPPORTED(field) NDIS_STATISTICS_##field##_SUPPORTED

typedef struct {
    PNET_BUFFER_LIST Head;
    PNET_BUFFER_LIST Tail;
    ULONG Count;
} GMAC_NBL_CHAIN;

typedef struct {
    PNET_BUFFER_LIST List;
    PMDL Mdl;
    BOOLEAN Loaned;
    UCHAR Bytes[GMAC_FRAME_NO_FCS_MAX];
} GMAC_RECEIVE;

typedef struct {
    GMAC_ADDRESS_KIND Kind;
    ULONG Size;
} GMAC_TX_FRAME;

typedef struct {
    PDMA_ADAPTER Adapter;
    PHYSICAL_ADDRESS Logical;
    PUCHAR Common;
    PDEVICE_OBJECT Pdo;
    GMAC_BACKEND Backend;
} GMAC_DMA_STORAGE;

typedef struct {
    NDIS_HANDLE Handle;
    NDIS_HANDLE Interrupt;
    NDIS_HANDLE ReceivePool;
    NDIS_HANDLE ResetWork;
    NDIS_HANDLE LinkTimer;
    NDIS_HANDLE LinkWork;
    volatile LONG LinkWorkQueued;
    volatile LONG LinkTimerActive;
    NDIS_SPIN_LOCK Lock;
    KMUTEX MediaGate;
    GMAC_DMA_STORAGE *Dma;
    GMAC_BACKEND Backend;
    GMAC_PLATFORM Platform;
    GMAC_LINK Link;
    GMAC_RINGS Rings;
    GMAC_DRAIN Drain;
    KEVENT TxIdle;
    GMAC_NBL_CHAIN Queue;
    PNET_BUFFER_LIST TxList;
    PNET_BUFFER TxNext;
    NDIS_STATUS TxResult;
    GMAC_RECEIVE Rx[GMAC_RING_SLOTS];
    ULONG ReceiveSlots;
    GMAC_TX_FRAME TxFrames[GMAC_RING_SLOTS];
    UCHAR TxCopy[GMAC_FRAME_NO_FCS_MAX];
    UCHAR Multicast[GMAC_MULTICAST_MAX][6];
    ULONG MulticastCount;
    ULONG Filter;
    ULONG Lookahead;
    volatile LONG Accessible;
    volatile LONG IrqRunning;
    BOOLEAN IrqHeld;
    BOOLEAN Faulted;
    BOOLEAN ResetQueued;
    BOOLEAN LinkIndicating;
    BOOLEAN LinkUpdating;
    BOOLEAN LowPower;
    BOOLEAN SurpriseRemoved;
    BOOLEAN Promiscuous;
    ULONG DpcActive;
    UCHAR LinkReadFailures;
    GMAC_U64 ResetEpoch;
    GMAC_MEDIA_COUNTERS TxCounters;
    GMAC_MEDIA_COUNTERS RxCounters;
} GMAC_ADAPTER;

static __forceinline void GmacDmaBarrier(void)
{
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static __forceinline BOOLEAN IsAccessible(GMAC_ADAPTER *a)
{
    return InterlockedCompareExchange(&a->Accessible, 0, 0) != 0;
}

static __forceinline void SignalTxIdle(GMAC_ADAPTER *a)
{
    if (!a->Drain.Sends && !a->Drain.Upcalls) KeSetEvent(&a->TxIdle, IO_NO_INCREMENT, FALSE);
    else KeClearEvent(&a->TxIdle);
}

static __forceinline BOOLEAN UpdateDrain(GMAC_ADAPTER *a)
{
    SignalTxIdle(a);
    return !a->ResetQueued && GmacDrainClaimPause(&a->Drain);
}

/* gmac_datapath.c */
void GmacCompleteSends(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *chain, BOOLEAN accepted);
void GmacCompleteOne(GMAC_NBL_CHAIN *done, PNET_BUFFER_LIST nbl, NDIS_STATUS status);
void GmacFinishTx(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done);
void GmacCancelTx(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done, PVOID cancelId, BOOLEAN all);

MINIPORT_DISABLE_INTERRUPT GmacDisableInterrupt;
MINIPORT_ENABLE_INTERRUPT GmacEnableInterrupt;
MINIPORT_SYNCHRONIZE_INTERRUPT GmacMask;
MINIPORT_SYNCHRONIZE_INTERRUPT GmacUnmask;
MINIPORT_ISR GmacInterrupt;
MINIPORT_INTERRUPT_DPC GmacDpc;

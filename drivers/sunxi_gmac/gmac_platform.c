/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <ndis.h>
#include "gmac_adapter.h"

#define GMAC_PLAT_TAG 'pMgS'

#define EQOS_MAC_CONFIGURATION        0x0000u
#define   EQOS_MAC_CONF_ACS             (1u << 20)
#define   EQOS_MAC_CONF_CST             (1u << 21)
#define EQOS_MAC_PACKET_FILTER        0x0008u
#define   EQOS_MAC_PF_PM                (1u << 4)
#define EQOS_MAC_Q0_TX_FLOW_CTRL      0x0070u
#define EQOS_MAC_RX_FLOW_CTRL         0x0090u
#define EQOS_MAC_RXQ_CTRL0            0x00A0u
#define   EQOS_MAC_RXQ0EN_MASK          0x3u
#define   EQOS_MAC_RXQ0EN_DCB           0x2u
#define EQOS_MAC_INTERRUPT_ENABLE     0x00B4u
#define EQOS_MAC_VERSION              0x0110u
#define EQOS_MAC_HW_FEATURE1          0x0120u
#define EQOS_MAC_ADDRESS0_HIGH        0x0300u
#define   EQOS_MAC_ADDR_AE              (1u << 31)
#define EQOS_MAC_ADDRESS0_LOW         0x0304u

#define EQOS_MTL_TXQ0_OPERATION_MODE  0x0D00u
#define   EQOS_MTL_TXQ_TSF              (1u << 1)
#define   EQOS_MTL_TXQ_TXQEN            (2u << 2)
#define   EQOS_MTL_TXQ_TQS_SHIFT        16u
#define EQOS_MTL_RXQ0_OPERATION_MODE  0x0D30u
#define   EQOS_MTL_RXQ_RSF              (1u << 5)
#define   EQOS_MTL_RXQ_RQS_SHIFT        20u

#define EQOS_DMA_MODE                 0x1000u
#define   EQOS_DMA_MODE_SWR             (1u << 0)
#define EQOS_DMA_SYSBUS_MODE          0x1004u
#define   EQOS_DMA_SYSBUS_FB            (1u << 0)
#define   EQOS_DMA_SYSBUS_BLEN4         (1u << 1)
#define   EQOS_DMA_SYSBUS_BLEN8         (1u << 2)
#define   EQOS_DMA_SYSBUS_BLEN16        (1u << 3)
#define   EQOS_DMA_SYSBUS_AAL           (1u << 12)
#define   EQOS_DMA_SYSBUS_RD_OSR(x)     (((x) & 0xFu) << 16)
#define   EQOS_DMA_SYSBUS_WR_OSR(x)     (((x) & 0xFu) << 24)
#define EQOS_DMA_CH0_CONTROL          0x1100u
#define EQOS_DMA_CH0_TX_CONTROL       0x1104u
#define   EQOS_DMA_CH_TX_OSF            (1u << 4)
#define   EQOS_DMA_CH_PBL(x)            (((x) & 0x3Fu) << 16)
#define EQOS_DMA_CH0_RX_CONTROL       0x1108u
#define   EQOS_DMA_CH_RX_RBSZ(x)        (((x) & 0x3FFFu) << 1)
#define EQOS_DMA_CH0_TXDESC_LIST_HI   0x1110u
#define EQOS_DMA_CH0_TXDESC_LIST_LO   0x1114u
#define EQOS_DMA_CH0_RXDESC_LIST_HI   0x1118u
#define EQOS_DMA_CH0_RXDESC_LIST_LO   0x111Cu
#define EQOS_DMA_CH0_TXDESC_TAIL      0x1120u
#define EQOS_DMA_CH0_RXDESC_TAIL      0x1128u
#define EQOS_DMA_CH0_TXDESC_RING_LEN  0x112Cu
#define EQOS_DMA_CH0_RXDESC_RING_LEN  0x1130u
#define EQOS_DMA_CH0_INTERRUPT_ENABLE 0x1134u
#define   EQOS_DMA_CH_IE_TIE            (1u << 0)
#define   EQOS_DMA_CH_IE_RIE            (1u << 6)
#define   EQOS_DMA_CH_IE_RBUE           (1u << 7)
#define   EQOS_DMA_CH_IE_AIE            (1u << 14)
#define   EQOS_DMA_CH_IE_NIE            (1u << 15)
#define EQOS_DMA_CH0_STATUS           0x1160u

typedef struct {
    PUCHAR Base;
    ULONG Length;
    GMAC_U32 TxDescBase;
    GMAC_U32 RxDescBase;
    GMAC_CSR_IO Csr;
} EQOS_CONTEXT;

static GMAC_U32 EqosRead(void *context, GMAC_U32 offset)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base || (offset & 3u) || ctx->Length < 4u || offset > ctx->Length - 4u)
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(ctx->Base + offset));
}

static void EqosWrite(void *context, GMAC_U32 offset, GMAC_U32 value)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base || (offset & 3u) || ctx->Length < 4u || offset > ctx->Length - 4u)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(ctx->Base + offset), value);
}

static void EqosStep(void *context)
{
    UNREFERENCED_PARAMETER(context);
    KeStallExecutionProcessor(10);
}

static NTSTATUS EqosStart(void *context, GMAC_U32 tx, GMAC_U32 rx,
    const GMAC_U8 mac[6], const GMAC_LINK *link)
{
    EQOS_CONTEXT *ctx = context;
    GMAC_U32 mode, feature1, rxShift, txShift, txFifo, rxFifo, i;
    if (!ctx || !ctx->Base) return STATUS_DEVICE_NOT_READY;

    if (GmacEqosStopDma(&ctx->Csr) != GmacOk) return STATUS_IO_TIMEOUT;
    // No cable: poll MDIO without depending on the PHY RX clock for reset.
    if (!link->Mbps) return GmacEqosProgramLink(&ctx->Csr, link) == GmacOk ?
        STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;

    // Software reset; completes on PHY RX clock (PHY was already brought up by UEFI).
    mode = EqosRead(ctx, EQOS_DMA_MODE);
    if (mode == 0xFFFFFFFFu) return STATUS_DEVICE_HARDWARE_ERROR;
    EqosWrite(ctx, EQOS_DMA_MODE, mode | EQOS_DMA_MODE_SWR);
    for (i = 0; i < 20000u; ++i) {
        mode = EqosRead(ctx, EQOS_DMA_MODE);
        if (mode == 0xFFFFFFFFu) return STATUS_DEVICE_HARDWARE_ERROR;
        if (!(mode & EQOS_DMA_MODE_SWR)) break;
        KeStallExecutionProcessor(10);
    }
    if (EqosRead(ctx, EQOS_DMA_MODE) & EQOS_DMA_MODE_SWR) return STATUS_IO_TIMEOUT;

    feature1 = EqosRead(ctx, EQOS_MAC_HW_FEATURE1);
    if (feature1 == 0xFFFFFFFFu) return STATUS_DEVICE_HARDWARE_ERROR;
    rxShift = feature1 & 0x1Fu;
    txShift = (feature1 >> 6) & 0x1Fu;
    rxFifo = (rxShift >= 1u && rxShift <= 11u) ? (128u << rxShift) : 8192u;
    txFifo = (txShift >= 1u && txShift <= 10u) ? (128u << txShift) : 4096u;

    EqosWrite(ctx, EQOS_MTL_TXQ0_OPERATION_MODE,
        EQOS_MTL_TXQ_TSF | EQOS_MTL_TXQ_TXQEN | (((txFifo / 256u) - 1u) << EQOS_MTL_TXQ_TQS_SHIFT));
    EqosWrite(ctx, EQOS_MTL_RXQ0_OPERATION_MODE,
        EQOS_MTL_RXQ_RSF | (((rxFifo / 256u) - 1u) << EQOS_MTL_RXQ_RQS_SHIFT));
    EqosWrite(ctx, EQOS_MAC_RXQ_CTRL0,
        (EqosRead(ctx, EQOS_MAC_RXQ_CTRL0) & ~EQOS_MAC_RXQ0EN_MASK) | EQOS_MAC_RXQ0EN_DCB);

    EqosWrite(ctx, EQOS_DMA_SYSBUS_MODE,
        EQOS_DMA_SYSBUS_FB | EQOS_DMA_SYSBUS_AAL |
        EQOS_DMA_SYSBUS_BLEN16 | EQOS_DMA_SYSBUS_BLEN8 | EQOS_DMA_SYSBUS_BLEN4 |
        EQOS_DMA_SYSBUS_RD_OSR(3u) | EQOS_DMA_SYSBUS_WR_OSR(3u));
    EqosWrite(ctx, EQOS_DMA_CH0_CONTROL, 0);
    EqosWrite(ctx, EQOS_DMA_CH0_TX_CONTROL, EQOS_DMA_CH_PBL(16u) | EQOS_DMA_CH_TX_OSF);
    EqosWrite(ctx, EQOS_DMA_CH0_RX_CONTROL,
        EQOS_DMA_CH_PBL(16u) | EQOS_DMA_CH_RX_RBSZ(GMAC_BUFFER_STRIDE));
    EqosWrite(ctx, EQOS_DMA_CH0_INTERRUPT_ENABLE, 0);
    EqosWrite(ctx, EQOS_DMA_CH0_STATUS, 0xFFFFFFFFu);

    ctx->TxDescBase = tx;
    ctx->RxDescBase = rx;
    EqosWrite(ctx, EQOS_DMA_CH0_TXDESC_LIST_HI, 0);
    EqosWrite(ctx, EQOS_DMA_CH0_TXDESC_LIST_LO, tx);
    EqosWrite(ctx, EQOS_DMA_CH0_TXDESC_RING_LEN, GMAC_RING_SLOTS - 1u);
    EqosWrite(ctx, EQOS_DMA_CH0_TXDESC_TAIL, tx);

    EqosWrite(ctx, EQOS_DMA_CH0_RXDESC_LIST_HI, 0);
    EqosWrite(ctx, EQOS_DMA_CH0_RXDESC_LIST_LO, rx);
    EqosWrite(ctx, EQOS_DMA_CH0_RXDESC_RING_LEN, GMAC_RING_SLOTS - 1u);

    EqosWrite(ctx, EQOS_MAC_ADDRESS0_HIGH,
        EQOS_MAC_ADDR_AE | (GMAC_U32)mac[4] | ((GMAC_U32)mac[5] << 8));
    EqosWrite(ctx, EQOS_MAC_ADDRESS0_LOW,
        (GMAC_U32)mac[0] | ((GMAC_U32)mac[1] << 8) |
        ((GMAC_U32)mac[2] << 16) | ((GMAC_U32)mac[3] << 24));
    // Pass multicast so IPv6/mDNS reaches the NDIS software filter.
    EqosWrite(ctx, EQOS_MAC_PACKET_FILTER, EQOS_MAC_PF_PM);
    EqosWrite(ctx, EQOS_MAC_Q0_TX_FLOW_CTRL, 0);
    EqosWrite(ctx, EQOS_MAC_RX_FLOW_CTRL, 0);
    EqosWrite(ctx, EQOS_MAC_INTERRUPT_ENABLE, 0);
    EqosWrite(ctx, EQOS_MAC_CONFIGURATION, EQOS_MAC_CONF_ACS | EQOS_MAC_CONF_CST);
    // Arm RX ring slots 0..62 (tail points to slot 63).
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
    EqosWrite(ctx, EQOS_DMA_CH0_RXDESC_TAIL, rx + (GMAC_RING_SLOTS - 1u) * GMAC_DESC_BYTES);
    return GmacEqosProgramLink(&ctx->Csr, link) == GmacOk ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

static NTSTATUS EqosConfigureLink(void *context, const GMAC_LINK *link)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base) return STATUS_DEVICE_NOT_READY;
    return GmacEqosProgramLink(&ctx->Csr, link) == GmacOk ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

static void EqosInterruptMask(void *context, GMAC_U32 mask)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base) return;
    EqosWrite(ctx, EQOS_DMA_CH0_INTERRUPT_ENABLE,
        mask ? (EQOS_DMA_CH_IE_NIE | EQOS_DMA_CH_IE_AIE |
                EQOS_DMA_CH_IE_RIE | EQOS_DMA_CH_IE_RBUE | EQOS_DMA_CH_IE_TIE) : 0u);
}

static void EqosKickTx(void *context, GMAC_U32 tailSlot)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base) return;
    EqosWrite(ctx, EQOS_DMA_CH0_TXDESC_TAIL,
        ctx->TxDescBase + (tailSlot % GMAC_RING_SLOTS) * GMAC_DESC_BYTES);
}

static void EqosKickRx(void *context, GMAC_U32 tailSlot)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base) return;
    EqosWrite(ctx, EQOS_DMA_CH0_RXDESC_TAIL,
        ctx->RxDescBase + (tailSlot % GMAC_RING_SLOTS) * GMAC_DESC_BYTES);
}

static BOOLEAN EqosFence(void *context)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx || !ctx->Base) return TRUE;
    return GmacEqosStopDma(&ctx->Csr) == GmacOk;
}

static void EqosRelease(void *context)
{
    EQOS_CONTEXT *ctx = context;
    if (!ctx) return;
    if (ctx->Base) {
        (void)GmacEqosStopDma(&ctx->Csr);
        MmUnmapIoSpace(ctx->Base, ctx->Length);
    }
    ExFreePoolWithTag(ctx, GMAC_PLAT_TAG);
}

NDIS_STATUS GmacAcquireVerifiedBackend(PDEVICE_OBJECT pdo, const GMAC_PLATFORM *platform,
    GMAC_BACKEND *backend)
{
    EQOS_CONTEXT *ctx;
    PHYSICAL_ADDRESS phys;
    GMAC_U32 ver;

    UNREFERENCED_PARAMETER(pdo);
    RtlZeroMemory(backend, sizeof(*backend));
    if (!platform || !platform->IsEqos) {
        return NDIS_STATUS_NOT_SUPPORTED;
    }

    ctx = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), GMAC_PLAT_TAG);
    if (!ctx) return NDIS_STATUS_RESOURCES;

    phys.QuadPart = (LONGLONG)platform->TranslatedMmio;
    ctx->Base = MmMapIoSpaceEx(phys, platform->MmioLength, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->Base) {
        ExFreePoolWithTag(ctx, GMAC_PLAT_TAG);
        return NDIS_STATUS_RESOURCES;
    }
    ctx->Length = platform->MmioLength;
    ctx->Csr.Context = ctx;
    ctx->Csr.Read = EqosRead;
    ctx->Csr.Write = EqosWrite;
    ctx->Csr.Step = EqosStep;

    ver = EqosRead(ctx, EQOS_MAC_VERSION);
    if ((ver & 0xFFu) < 0x40u || ver == 0xFFFFFFFFu) {
        MmUnmapIoSpace(ctx->Base, ctx->Length);
        ExFreePoolWithTag(ctx, GMAC_PLAT_TAG);
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }

    // Ensure DMA is quiesced before NDIS binds rings.
    (void)GmacEqosStopDma(&ctx->Csr);

    backend->Csr = ctx->Csr;
    backend->Start = EqosStart;
    backend->ConfigureLink = EqosConfigureLink;
    backend->InterruptMask = EqosInterruptMask;
    backend->KickTx = EqosKickTx;
    backend->KickRx = EqosKickRx;
    backend->Fence = EqosFence;
    backend->Release = EqosRelease;
    return NDIS_STATUS_SUCCESS;
}

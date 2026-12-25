/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "gmac_core.h"

// Acquired only from a verified platform provider. Start leaves IRQ masked.
// Fence must prove no further DMA, including prefetched descriptors, and be
// safe after loss of the MMIO window. Release also releases the provider ref.
// Interrupt functions and kicks are nonpaged. Other functions run at PASSIVE.
typedef struct {
    GMAC_CSR_IO Csr;
    NTSTATUS (*Start)(void *context, GMAC_U32 tx, GMAC_U32 rx,
        const GMAC_U8 mac[6], const GMAC_LINK *link);
    // Process a sampled link change without bypassing ownership of active DMA.
    NTSTATUS (*ConfigureLink)(void *context, const GMAC_LINK *link);
    void (*InterruptMask)(void *context, GMAC_U32 mask);
    void (*KickTx)(void *context, GMAC_U32 tailSlot);
    void (*KickRx)(void *context, GMAC_U32 tailSlot);
    BOOLEAN (*Fence)(void *context);
    void (*Release)(void *context);
} GMAC_BACKEND;

// Consumes the backend reference even when initialization fails.
NDIS_STATUS GmacAttach(NDIS_HANDLE adapter, PDEVICE_OBJECT pdo,
    const GMAC_PLATFORM *platform, const GMAC_BACKEND *backend);
NDIS_STATUS GmacAcquireVerifiedBackend(PDEVICE_OBJECT pdo, const GMAC_PLATFORM *platform,
    GMAC_BACKEND *backend);
// PASSIVE, called only by a routed event/worker holding adapter lifetime.
// A DPC timer schedules exactly one MDIO worker at a time.
NTSTATUS GmacRefreshLink(NDIS_HANDLE context);

MINIPORT_HALT GmacHalt;
MINIPORT_PAUSE GmacPause;
MINIPORT_RESTART GmacRestart;
MINIPORT_OID_REQUEST GmacOid;
MINIPORT_CANCEL_OID_REQUEST GmacCancelOid;
MINIPORT_SEND_NET_BUFFER_LISTS GmacSend;
MINIPORT_RETURN_NET_BUFFER_LISTS GmacReturn;
MINIPORT_CANCEL_SEND GmacCancelSend;
MINIPORT_DEVICE_PNP_EVENT_NOTIFY GmacPnpEvent;
MINIPORT_SHUTDOWN GmacShutdown;
MINIPORT_RESET GmacReset;

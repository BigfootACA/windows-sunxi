/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <ndis.h>
#include "gmac_adapter.h"

NDIS_STATUS GmacAcquireVerifiedBackend(PDEVICE_OBJECT pdo, const GMAC_PLATFORM *platform,
    GMAC_BACKEND *backend)
{
    UNREFERENCED_PARAMETER(pdo);
    UNREFERENCED_PARAMETER(platform);
    RtlZeroMemory(backend, sizeof(*backend));
    // A5E has no verified Windows resource/power/DMA-containment provider.
    // The candidate ACPI metadata alone cannot authorize a MAC mapping.
    return NDIS_STATUS_NOT_SUPPORTED;
}

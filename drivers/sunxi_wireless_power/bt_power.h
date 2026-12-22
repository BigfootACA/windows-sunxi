/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "power.h"

typedef struct {
    SUNXI_WLAN_POWER_INTERFACE_V2 Provider;
    ULONGLONG Registration;
    ULONGLONG Vote;
} SUNXI_BT_POWER;

// Must close transport admission, drain I/O and release wake ownership.
// On success the caller keeps transport parked until Start succeeds.
typedef NTSTATUS (*SUNXI_BT_DRAIN_TRANSPORT)(PVOID Context);

// PASSIVE_LEVEL. One serialized transport owner per initially zeroed state.
// Attach requires a referenced V2 interface to the independently verified
// RADXA410 instance, and an agreed recovery contract with the WLAN owner.
// A QI reference or PnP device identity gives no authority to enroll.
NTSTATUS SunxiBtPowerAttach(SUNXI_BT_POWER *Power,
    const SUNXI_WLAN_POWER_INTERFACE_V2 *Provider);

// Acquire a single aggregate vote before admitting any transport work.
NTSTATUS SunxiBtPowerStart(SUNXI_BT_POWER *Power);
NTSTATUS SunxiBtPowerPark(SUNXI_BT_POWER *Power,
    SUNXI_BT_DRAIN_TRANSPORT Drain, PVOID Transport);

NTSTATUS SunxiBtPowerDetach(SUNXI_BT_POWER *Power,
    SUNXI_BT_DRAIN_TRANSPORT Drain, PVOID Transport);

// The caller has independently confirmed supplier-side invalidation.
// Drain still has to stop the local transport before dropping the reference.
NTSTATUS SunxiBtPowerProviderLost(SUNXI_BT_POWER *Power,
    SUNXI_BT_DRAIN_TRANSPORT Drain, PVOID Transport);

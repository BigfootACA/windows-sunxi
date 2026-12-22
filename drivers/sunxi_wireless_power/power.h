/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER,
    0x50037746,0x5b63,0x470a,0xbe,0x51,0xfa,0x33,0xf9,0xd2,0x71,0xca);
DEFINE_GUID(GUID_SUNXI_WLAN_POWER_INTERFACE,
    0xcb414357,0x2b49,0x42ba,0xb1,0xce,0xae,0xb1,0x8b,0x7b,0x71,0x9d);
// Version 1. Query the approved provider's stack via IRP_MN_QUERY_INTERFACE.
// The trusted caller must quiesce every USB function on this shared supply.
// PASSIVE_LEVEL, synchronous. Release the interface reference after use.
typedef struct {
    INTERFACE Header;
    NTSTATUS (*PowerCycle)(PVOID Context);
} SUNXI_WLAN_POWER_INTERFACE;

DEFINE_GUID(GUID_SUNXI_WLAN_POWER_INTERFACE_V2,
    0xd0ecf39a,0x1338,0x486d,0x88,0xce,0x5f,0x5f,0xf1,0x27,0xb5,0x99);

typedef enum {
    SunxiWlanWifi = 0,
    SunxiWlanBluetooth = 1
} SUNXI_WLAN_FUNCTION;

// Kernel-only, synchronous at PASSIVE_LEVEL, exact size/version 2. Match the
// board's provider instance before enrolling. Each function aggregates its
// transport activity into one vote. Before marking quiesced, close transport
// admission and drain submitted I/O and wake ownership. Keep that condition
// until the registration is invalidated or SetQuiesced(FALSE) succeeds.
// Withdraw before releasing the interface. Treat device removal, GPIO recovery
// and supplier D0 loss as requiring a fresh enrollment before starting I/O.
typedef struct {
    INTERFACE Header;
    NTSTATUS (*Enroll)(PVOID Context, SUNXI_WLAN_FUNCTION Function, ULONGLONG *Registration);
    NTSTATUS (*Withdraw)(PVOID Context, ULONGLONG Registration);
    NTSTATUS (*Acquire)(PVOID Context, ULONGLONG Registration, ULONGLONG *Vote);
    NTSTATUS (*Release)(PVOID Context, ULONGLONG Registration, ULONGLONG Vote);
    NTSTATUS (*SetQuiesced)(PVOID Context, ULONGLONG Registration, BOOLEAN Quiesced);
    // WLAN admission policy. The function driver owns physical radio state.
    NTSTATUS (*SetRfkill)(PVOID Context, ULONGLONG Registration, BOOLEAN Blocked);
    // GPIO recovery only. Bus enumeration is owned by USB on this board.
    NTSTATUS (*PowerCycle)(PVOID Context, ULONGLONG Registration);
} SUNXI_WLAN_POWER_INTERFACE_V2;

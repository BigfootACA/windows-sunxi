/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <batclass.h>
#include "telemetry.h"

#define SUNXI_BATTERY_PROVIDER_VERSION 1
#define SUNXI_BATTERY_PROVIDER_GUID \
    { 0x30953460, 0x0ec9, 0x4b08, { 0xb0, 0xd5, 0xb6, 0x23, 0x3e, 0x66, 0x43, 0x15 } }

typedef VOID (*SUNXI_BATTERY_CHANGED)(PVOID Context);
typedef NTSTATUS (*SUNXI_BATTERY_RESOLVE_PARENT)(
    PDEVICE_OBJECT BatteryPdo, PDEVICE_OBJECT *ReferencedParentPdo);

// A successful resolver returns a referenced AXP515 PDO for this firmware
// child. Resolve the exact firmware relationship, never a global first match.
// QueryInterface.InterfaceSpecificData carries the referenced battery PDO.
// The supplier must verify the same relationship before returning the interface.
//
// All methods and notifications run at PASSIVE_LEVEL. Snapshot timestamps use
// KeQueryInterruptTime, in 100 ns units. Presence and pack replacement must
// be confirmed, and confirmed insertion/replacement must advance PackGeneration.
// DescribePack returns only the supplied generation's absolute-capacity data.
//
// Subscribe reports committed presence, critical status and power changes
// with provider locks released. It does not deliver callbacks from Read or
// DescribePack. Unsubscribe drains every callback before returning. A failed
// Subscribe leaves no registered callback. The provider owns all hardware I/O.
typedef struct {
    INTERFACE Header;
    PDEVICE_OBJECT ParentPdo;
    ULONGLONG MaxSampleAge100ns;
    NTSTATUS (*Read)(PVOID Context, SUNXI_BATTERY_TELEMETRY *Sample);
    NTSTATUS (*DescribePack)(PVOID Context, ULONGLONG Generation, PBATTERY_INFORMATION Info);
    NTSTATUS (*Subscribe)(PVOID Context, SUNXI_BATTERY_CHANGED Changed,
        PVOID ChangedContext, PVOID *Subscription);
    VOID (*Unsubscribe)(PVOID Context, PVOID Subscription);
} SUNXI_BATTERY_PROVIDER;

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
DEFINE_GUID(GUID_SUNXI_REGULATOR_INTERFACE,0x1304b856,0xa71a,0x48f1,0x93,0x55,0xce,0xfc,0x70,0xaa,0xd0,0x95);
// V1: Call only at PASSIVE_LEVEL. Get returns the physical rail's stable index.
// The consumer holds the interface reference until its last operation completes.
typedef struct {
    INTERFACE Header;
    NTSTATUS (*Get)(PVOID Context, PCSTR Name, ULONG *Rail);
    NTSTATUS (*Enable)(PVOID Context, ULONG Rail);
    NTSTATUS (*Disable)(PVOID Context, ULONG Rail);
    NTSTATUS (*SetVoltage)(PVOID Context, ULONG Rail, ULONG Microvolts);
    NTSTATUS (*GetVoltage)(PVOID Context, ULONG Rail, ULONG *Microvolts);
} SUNXI_REGULATOR_INTERFACE;

// Independent version 2. All calls require PASSIVE_LEVEL and a referenced QI.
// Claim uses the consumer's ACPI PDO. Release ends this claim even if hardware
// restoration fails. Clients release before removing their PDO or provider.
DEFINE_GUID(GUID_SUNXI_REGULATOR_INTERFACE_V2,0xdc25ae52,0x94e0,0x431c,0xab,0xd2,0x32,0x25,0xa8,0x7c,0x8e,0x73);
typedef struct {
    ULONG MinimumUv, MaximumUv, CurrentUv, Flags;
    // Flags: enabled=1, fixed/non-switchable=2, protected=4, parent known=8.
} SUNXI_RAIL_INFO;
typedef struct {
    INTERFACE Header;
    NTSTATUS (*Claim)(PVOID,PDEVICE_OBJECT,PCSTR,ULONGLONG *);
    NTSTATUS (*Info)(PVOID,ULONGLONG,SUNXI_RAIL_INFO *);
    NTSTATUS (*Vote)(PVOID,ULONGLONG,BOOLEAN,ULONG); // exact uV; zero abstains
    NTSTATUS (*Release)(PVOID,ULONGLONG);
} SUNXI_REGULATOR_INTERFACE_V2;

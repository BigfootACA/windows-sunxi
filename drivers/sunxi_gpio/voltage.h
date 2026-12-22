/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
// Enumerate providers, match the rooted ACPI path, then query the interface below.
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_GPIO_VOLTAGE_PROVIDER,
    0x01a24cee,0x0301,0x7ac6,0x85,0x8f,0x6d,0x34,0xec,0x03,0xff,0x3e);
#define SUNXI_GPIO_VOLTAGE_INTERFACE_GUID {0x805df9a3,0x8f04,0x4005,{0x9b,0xb4,0xaa,0xad,0xb3,0xc9,0x33,0xd4}}
// PASSIVE_LEVEL, with SD clock stopped. PF (bank 5) accepts 1800 or 3300 mV.
typedef struct {
    INTERFACE Header;
    NTSTATUS (*SetVoltage)(PVOID context, ULONG bank, ULONG millivolts);
} SUNXI_GPIO_VOLTAGE_INTERFACE;

// Same providers. PASSIVE_LEVEL: physical input level of one pin, read from the
// bank DATA register (no polarity applied); for consumers that own the meaning,
// such as an SD slot's external card detect.
#define SUNXI_GPIO_PIN_INTERFACE_GUID {0x1a1b8397,0xa78a,0x4763,{0x99,0x73,0xd5,0x77,0x49,0xf7,0x05,0xe8}}
typedef struct {
    INTERFACE Header;
    NTSTATUS (*ReadPin)(PVOID context, ULONG bank, ULONG pin, PBOOLEAN high);
} SUNXI_GPIO_PIN_INTERFACE;

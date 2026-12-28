#pragma once
/* SPDX-License-Identifier: MIT */
#include <ntddk.h>

/*
 * Kernel IRP_MN_QUERY_INTERFACE v1 ABI between the USB Type-C controller
 * (RADXA310, sunxi_usb_typec) and the display driver (RADXA801,
 * sunxi_display_dod) for USB-C DisplayPort Alternate Mode (SVID 0xFF01).
 *
 * All calls run at PASSIVE_LEVEL. The consumer holds an interface reference
 * across GetState / RegisterCallback / UnregisterCallback and must call
 * UnregisterCallback before releasing the interface or unloading.
 * UnregisterCallback must not be called re-entrantly from inside a
 * PFN_SUNXI_DP_ALT_CALLBACK invocation (the provider holds its callback lock
 * while invoking registered callbacks).
 *
 * When the port has sunxi,usb-device-role-locked = 1 (e.g. A7Z J4 KDNET),
 * the Type-C provider leaves the connector untouched and reports
 * PinAssignment = SunxiDpAltPinNone and HpdHigh = FALSE.
 */
DEFINE_GUID(
    GUID_SUNXI_DP_ALT_INTERFACE,
    0x7c8e94b1, 0x3a1d, 0x4f68, 0x9b, 0x22, 0x61, 0x4c, 0x8e, 0x5d, 0x10, 0x42);

#define SUNXI_DP_ALT_INTERFACE_VERSION 1u

typedef enum _SUNXI_DP_ALT_ORIENTATION {
    SunxiDpAltOrientationNone    = 0,
    SunxiDpAltOrientationNormal  = 1,
    SunxiDpAltOrientationReverse = 2,
} SUNXI_DP_ALT_ORIENTATION;

typedef enum _SUNXI_DP_ALT_PIN_ASSIGNMENT {
    SunxiDpAltPinNone = 0, /* Safe state or pure USB */
    SunxiDpAltPinC    = 1, /* 4-lane DisplayPort (USB-C receptacle) */
    SunxiDpAltPinD    = 2, /* 2-lane DisplayPort + USB 3.x concurrent */
    SunxiDpAltPinE    = 3, /* 4-lane DisplayPort (DP plug/cable) */
    SunxiDpAltPinF    = 4, /* 2-lane DisplayPort + USB 3.x concurrent */
} SUNXI_DP_ALT_PIN_ASSIGNMENT;

typedef struct _SUNXI_DP_ALT_STATE {
    ULONG Size;
    SUNXI_DP_ALT_ORIENTATION Orientation;
    SUNXI_DP_ALT_PIN_ASSIGNMENT PinAssignment;
    BOOLEAN HpdHigh;
    BOOLEAN HpdIrq;        /* Short-pulse IRQ_HPD from DP Status Update VDM */
    BOOLEAN MultiFunction; /* Sink requests USB3 + DP concurrency (Pin D/F) */
    BOOLEAN Reserved;
} SUNXI_DP_ALT_STATE;

typedef VOID (*PFN_SUNXI_DP_ALT_CALLBACK)(
    _In_ PVOID CallbackContext,
    _In_ const SUNXI_DP_ALT_STATE *State);

typedef struct _SUNXI_DP_ALT_INTERFACE {
    INTERFACE Header;
    NTSTATUS (*GetState)(
        _In_ PVOID Context,
        _Out_ SUNXI_DP_ALT_STATE *State);
    NTSTATUS (*RegisterCallback)(
        _In_ PVOID Context,
        _In_ PFN_SUNXI_DP_ALT_CALLBACK Callback,
        _In_ PVOID CallbackContext);
    VOID (*UnregisterCallback)(
        _In_ PVOID Context,
        _In_ PFN_SUNXI_DP_ALT_CALLBACK Callback,
        _In_ PVOID CallbackContext);
} SUNXI_DP_ALT_INTERFACE;

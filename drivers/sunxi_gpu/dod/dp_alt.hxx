#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "../../sunxi_usb_typec/sunxi_dp_alt_interface.h"

struct SUNXI_DP_ALT_CLIENT {
    PFILE_OBJECT FileObj;
    PDEVICE_OBJECT TargetDev;
    SUNXI_DP_ALT_INTERFACE Iface;
    PFN_SUNXI_DP_ALT_CALLBACK Callback;
    PVOID CallbackCtx;
    SUNXI_DP_ALT_STATE LastState;
    bool Bound;
};

/*
 * Discover and bind to the RADXA310 USB Type-C DP-Alt mode provider interface.
 * Safe no-op (returns STATUS_OBJECT_NAME_NOT_FOUND) when Type-C DP-Alt provider
 * is not published or is locked (e.g. A7Z J4 KDNET).
 */
NTSTATUS DpAltClientConnect(
    SUNXI_DP_ALT_CLIENT *client,
    const CHAR *acpiPath,
    PFN_SUNXI_DP_ALT_CALLBACK callback,
    PVOID callbackCtx);

VOID DpAltClientDisconnect(SUNXI_DP_ALT_CLIENT *client);

NTSTATUS DpAltClientGetState(
    SUNXI_DP_ALT_CLIENT *client,
    SUNXI_DP_ALT_STATE *state);

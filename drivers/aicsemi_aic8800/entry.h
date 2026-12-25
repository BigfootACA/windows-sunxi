/* SPDX-License-Identifier: GPL-2.0-or-later */
// One image serves two services: the firmware loader of a chip that waits in its
// boot ROM, and the Wi-Fi function of a chip that runs. Each half keeps its own
// ETW provider.
#pragma once
#include <ntddk.h>
#include <wdf.h>
#ifdef __cplusplus
extern "C" {
#endif
EVT_WDF_DRIVER_DEVICE_ADD BootAdd;
VOID BootEvents(BOOLEAN On);
EVT_WDF_DRIVER_DEVICE_ADD AicWifiAdd;
VOID AicWifiEvents(BOOLEAN On);
#ifdef __cplusplus
}
#endif

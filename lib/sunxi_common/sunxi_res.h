/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#ifndef SUNXI_WDM
#include <wdf.h>
// PrepareHardware, PASSIVE_LEVEL. Returned descriptor borrowed from resources.
PCM_PARTIAL_RESOURCE_DESCRIPTOR SunxiResource(WDFCMRESLIST resources, UCHAR type,
    UCHAR connectionClass, ULONG index);
#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../../lib/sunxi_common/sunxi_common.h"

typedef struct {
    CHAR Provider[128];
    HANDLE Lease;
    volatile LONG Ready;
    volatile LONG CoolingRequested;
} FAN;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FAN, FanContext)
NTSTATUS FanAcquire(FAN *fan);

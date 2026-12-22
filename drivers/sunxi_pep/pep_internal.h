/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "pep.h"

extern DEVICE_TABLE *PepDevices;
extern PEP_KERNEL_INFORMATION PepKernel;
extern KSPIN_LOCK PepStateLock;
extern ULONGLONG PepDisableMask;
extern BOOLEAN PepClockRemoved;

unsigned PepReadClock(void *context);
SUNXI_GATE_IO PepClockIo(const MANAGED_DEVICE *device);
BOOLEAN PepIsFx(const MANAGED_DEVICE *device);
BOOLEAN PepIsDx(const MANAGED_DEVICE *device);
BOOLEAN PepCanAccessClock(const MANAGED_DEVICE *device);
void PepForgetInitialD0(MANAGED_DEVICE *device);
void PepEnterFault(MANAGED_DEVICE *device, BOOLEAN *request);

PEPCALLBACKNOTIFYDPM PepNotify;

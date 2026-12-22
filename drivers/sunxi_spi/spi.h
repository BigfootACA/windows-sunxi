/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <wdf.h>
#include <spbcx.h>
#include "sunxi_common.h"
typedef struct { ULONG Tcr; BOOLEAN High; } SPI_TARGET;
typedef struct {
    SUNXI_MMIO Registers;
    ULONG Clock, Mask, TransferCount;
    SPI_TARGET Target;
    WDFINTERRUPT Interrupt;
    KEVENT InterruptEvent;
    WDFWORKITEM WorkItem;
    SPBREQUEST Request;
    volatile LONG Pending;
    BOOLEAN Fault;
} SPI_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPI_DEVICE,SpiGetDevice)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPI_TARGET,SpiGetTarget)
EVT_WDF_INTERRUPT_ISR SpiInterrupt;
EVT_WDF_WORKITEM SpiWorkItem;
NTSTATUS SpiPower(SPI_DEVICE *dev, BOOLEAN on);
NTSTATUS SpiValidateRequest(_In_ SPBREQUEST Request, ULONG Count);

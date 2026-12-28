/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <wdf.h>
#include <spbcx.h>
#include <spb.h>
#include "sunxi_common.h"
#define SPI_MIN_CLOCK 187500u
#define SPI_MAX_CLOCK 100000000u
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
    volatile LONG Online;
    BOOLEAN Fault, Duplex;
} SPI_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPI_DEVICE,SpiGetDevice)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPI_TARGET,SpiGetTarget)
EVT_WDF_INTERRUPT_ISR SpiInterrupt;
EVT_WDF_WORKITEM SpiWorkItem;
NTSTATUS SpiPower(SPI_DEVICE *dev, BOOLEAN on);
NTSTATUS SpiValidateRequest(_In_ SPBREQUEST Request, ULONG Count, BOOLEAN Duplex);
NTSTATUS SpiConfigureTarget(const SPI_DEVICE *s, SPI_TARGET *target, ULONG speed, UCHAR bits,
                            UCHAR phase, UCHAR polarity, USHORT select, BOOLEAN high);

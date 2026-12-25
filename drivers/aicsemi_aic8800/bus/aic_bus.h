/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What the Wi-Fi driver needs of a bus. The functions have the meaning, the
 * limits and the guarantees that aic_usb_transport.h gives for AicStream*.
 */
#pragma once
#include "../aic_usb_transport.h"
#include "../core/aic_data.h"
#include "../core/aic_rx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    NTSTATUS (*Start)(PVOID Stream);
    VOID (*Stop)(PVOID Stream);
    VOID (*Delete)(PVOID Stream);
    NTSTATUS (*Send)(PVOID Stream, BOOLEAN Message, const UCHAR *Data, ULONG Length);
    // The result goes to either Submit or Give.
    PVOID (*Take)(PVOID Stream, BOOLEAN Message, UCHAR **Data, ULONG *Capacity);
    NTSTATUS (*Submit)(PVOID Send, ULONG Length, PVOID Context);
    VOID (*Give)(PVOID Send);
    VOID (*Health)(PVOID Stream, BOOLEAN Message, AIC_PIPE_HEALTH *Health);
} AIC_BUS_OPERATIONS;

typedef struct {
    const AIC_BUS_OPERATIONS *Operations;
    PVOID Stream;
    aic_tx_bus Layout; // of transmitted data frames
    // For aic_split_init on what Received delivers.
    aic_split_mode DataSplit, MessageSplit;
    ULONG DataSends; // buffers for data frames: Take and Send fail beyond that
} AIC_BUS_LINK;

// AicStreamCreate, and the table for it. Layout: that of the running firmware.
NTSTATUS AicBusCreateUsb(WDFDEVICE Device, AIC_USB *Bus, aic_tx_bus Layout, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_BUS_LINK *Link);

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The PCIe chips under KMDF: resources, DMA memory, the interrupt, loading and
 * the functions of AIC_BUS_OPERATIONS. The protocol is in aic_pcie.c.
 */
#pragma once
#include "aic_bus.h"
#include "../chip/aic_load.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AIC_PCI AIC_PCI;
// As "image" in aic_load_ops: 0, or an NTSTATUS.
typedef int (*AIC_PCI_IMAGE)(void *Context, const aic_firmware *Firmware, const uint8_t **Bytes, uint32_t *Size, uint8_t Sha256[AIC_SHA256_SIZE]);

// PASSIVE_LEVEL. Open in PrepareHardware, Close in ReleaseHardware. Id is an
// entry of aic_pcie_device_get().
NTSTATUS AicPciOpen(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated, const aic_device_id *Id, AIC_PCI **Pci);
VOID AicPciClose(AIC_PCI *Pci);
// D0Entry, before every start of the stream: Stop halts the firmware, and a
// stopped chip does not keep it. Takes over the chip in any state. Loader is
// for the owner's log; it may be NULL.
NTSTATUS AicPciLoad(AIC_PCI *Pci, AIC_PCI_IMAGE Image, PVOID Context, aic_loader *Loader);
// SurpriseRemoval, at most DISPATCH_LEVEL. The stream reports it as Failed, if
// it runs and has not failed before.
VOID AicPciGone(AIC_PCI *Pci);
// The stream of this device; there is one. Call Delete before AicPciClose.
NTSTATUS AicBusCreatePci(AIC_PCI *Pci, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_BUS_LINK *Link);

#ifdef __cplusplus
}
#endif

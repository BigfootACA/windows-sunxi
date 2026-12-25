/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SDIO under KMDF, in two layers: one function of an SDIO card, through the SD
 * bus driver of Windows, which knows nothing of the AIC8800; and on top of it
 * loading and the functions of AIC_BUS_OPERATIONS. The protocol between the two
 * is in aic_sdio.c.
 */
#pragma once
#include "aic_bus.h"
#include "../chip/aic_load.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AIC_CARD AIC_CARD;
typedef struct {
    // The card asks for service. PASSIVE_LEVEL, one call at a time. No further
    // call comes until AicCardAcknowledge, which another thread may do.
    VOID (*Interrupt)(PVOID Owner);
    // The card is gone: once in the life of the AIC_CARD, however many
    // requests fail. At most APC_LEVEL. Requests fail at once from then on.
    VOID (*Gone)(PVOID Owner, NTSTATUS Status);
} AIC_CARD_EVENTS;

enum { AIC_CARD_BLOCK = 512, AIC_CARD_BLOCKS_MAX = 511 };

// PASSIVE_LEVEL. Open in PrepareHardware, Close in ReleaseHardware, which is
// before the bus driver sees the removal, as it requires.
NTSTATUS AicCardOpen(WDFDEVICE Device, const AIC_CARD_EVENTS *Events, PVOID Owner, AIC_CARD **Card);
VOID AicCardClose(AIC_CARD *Card);
// D0Entry and D0Exit. Stop turns the interrupt off and returns when no request
// and no callback is left. It waits only for requests that the bus driver
// already has, each of which ends with the timeout of the host controller. It
// may be called twice, but not from a callback.
NTSTATUS AicCardStart(AIC_CARD *Card);
VOID AicCardStop(AIC_CARD *Card);
// SurpriseRemoval; any IRQL up to APC_LEVEL.
VOID AicCardGone(AIC_CARD *Card, NTSTATUS Status);
VOID AicCardAcknowledge(AIC_CARD *Card);

// PASSIVE_LEVEL. The number of the function that the device object stands for;
// the bus driver may refuse access to other functions, except function 0.
UCHAR AicCardFunction(const AIC_CARD *Card);
NTSTATUS AicCardRead(AIC_CARD *Card, UCHAR Function, ULONG Address, UCHAR *Value);
NTSTATUS AicCardWrite(AIC_CARD *Card, UCHAR Function, ULONG Address, UCHAR Value);
// Length: whole blocks, sent in block mode, or less than one block, sent in
// byte mode. The address does not advance. Data is nonpaged and shares no
// cache line with anything else.
NTSTATUS AicCardTransfer(AIC_CARD *Card, BOOLEAN ToCard, UCHAR Function, ULONG Address, UCHAR *Data, ULONG Length);

/* ---- The AIC8800 on such a card ----------------------------------------- */

typedef struct AIC_SDIO AIC_SDIO;
// As "image" in aic_load_ops: 0, or an NTSTATUS. The same as AIC_PCI_IMAGE.
typedef int (*AIC_SDIO_IMAGE)(void *Context, const aic_firmware *Firmware, const uint8_t **Bytes, uint32_t *Size, uint8_t Sha256[AIC_SHA256_SIZE]);

// PASSIVE_LEVEL. Open in PrepareHardware, Close in ReleaseHardware. Find goes
// by the hardware ID; the result, or an entry of aic_sdio_device_get(), is Id.
// The device object has to be that of function 1.
NTSTATUS AicSdioFind(WDFDEVICE Device, const aic_device_id **Id);
NTSTATUS AicSdioOpen(WDFDEVICE Device, const aic_device_id *Id, AIC_SDIO **Sdio);
VOID AicSdioClose(AIC_SDIO *Sdio);
// D0Entry, before every start of the stream. It talks to the boot ROM, so the
// chip must have lost its power, or have been reset, since the last time:
// there is no command that ends the firmware. Loader is for the owner's log; it
// may be NULL.
NTSTATUS AicSdioLoad(AIC_SDIO *Sdio, AIC_SDIO_IMAGE Image, PVOID Context, aic_loader *Loader);
// SurpriseRemoval, at most APC_LEVEL. The stream reports it as Failed, if it
// runs and has not failed before.
VOID AicSdioGone(AIC_SDIO *Sdio);
// The stream of this device; there is one. Call Delete before AicSdioClose.
// Messages and data arrive in the same transfers, which Received gets with
// Message FALSE. All events come at PASSIVE_LEVEL. A data frame has to be a
// multiple of 4 bytes long, as Layout makes it.
NTSTATUS AicBusCreateSdio(AIC_SDIO *Sdio, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_BUS_LINK *Link);

#ifdef __cplusplus
}
#endif

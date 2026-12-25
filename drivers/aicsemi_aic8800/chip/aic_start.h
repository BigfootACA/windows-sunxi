/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 on USB: the messages of the station start that differ from chip to
 * chip.
 *
 * The rest of the start is common: AIC_MM_SET_STACK_START_REQ with
 * aic_chip.vendor_info, AIC_MM_GET_FW_VERSION_REQ, then aic_start_radio()
 * once per firmware load, the address, AIC_MM_RESET_REQ, the configuration,
 * AIC_MM_START_REQ, and after every confirmed AIC_MM_START_REQ
 * aic_start_running().
 *
 * The transmit powers are those of the vendor's USB firmware package. SDIO
 * and PCIe have packages of their own, which this does not cover.
 */
#pragma once
#include "aic_chip.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t id;      /* the destination task is id >> 10 */
    uint16_t confirm; /* wait for it before the next message */
    uint16_t length;
} aic_start_message;

/*
 * Message number index, counted from 0, into out, which is best
 * AIC_REQUEST_MAX bytes long. Returns 1, 0 when there is none left, or -1 for
 * an unknown chip or a buffer that is too short.
 *
 * h_variant is that of aic_loader. Only the AIC8800DC and DW look at it.
 */
int aic_start_radio(uint8_t chip, int h_variant, unsigned index,
                    aic_start_message *message, uint8_t *out,
                    size_t capacity);
int aic_start_running(uint8_t chip, unsigned index,
                      aic_start_message *message, uint8_t *out,
                      size_t capacity);

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: GPL-2.0-only */
/* Radio tables of the AIC8800DC and AIC8800DW, see aic_dcdw.c. */
#pragma once
#include "../core/aic_types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_DCDW_LDPC_WORDS = 335,
    AIC_DCDW_AGC_WORDS = 512,
    AIC_DCDW_TX_MAP_WORDS = 96,
    AIC_DCDW_TX_GAIN_WORDS = 32,
    AIC_DCDW_RX_GAIN_WORDS = 64
};

/* Written to the chip's memory before the firmware starts. */
extern const uint32_t aic_dcdw_ldpc[AIC_DCDW_LDPC_WORDS];
extern const uint32_t aic_dcdw_agc[AIC_DCDW_AGC_WORDS];
extern const uint32_t aic_dcdw_tx_map[2][AIC_DCDW_TX_MAP_WORDS]; /* [H] */

/* Sent as messages to the running firmware. */
extern const uint32_t
    aic_dcdw_tx_gain[2][2][AIC_DCDW_TX_GAIN_WORDS]; /* [H][half] */
extern const uint32_t
    aic_dcdw_rx_gain[2][AIC_DCDW_RX_GAIN_WORDS]; /* 20 and 40 MHz */

#ifdef __cplusplus
}
#endif

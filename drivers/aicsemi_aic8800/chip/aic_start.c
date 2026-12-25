/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Start messages of each chip, see aic_start.h. Ported from the vendor driver
 * (rwnx_ic_rf_init() and the functions it calls; radxa-pkg/aic8800;
 * Copyright (C) RivieraWaves, AICSemi).
 *
 * The power values are those of the aic_userconfig files in the vendor's
 * firmware directory, not the driver's built-in ones, which are for a missing
 * file. The same files turn the adjustments per channel, the offsets and the
 * loss compensation off, and the vendor's driver then sends no message for
 * them; neither do we. The gain table file of the AIC8800DLN is not there in
 * the size that its driver accepts, so that driver sends none either.
 */
#include "aic_start.h"
#include "aic_load.h"
#include <string.h>

enum {
    POWER_SIZE = 95,       /* a union, sized by its largest member */
    POWER_INDEX_SIZE = 10, /* a structure of its own */
    CALIBRATION_V1_SIZE = 24,
    CALIBRATION_V2_SIZE = 576
};

/* 2.4 GHz: 11b and low rates 1-54 Mbit/s, HT/VHT MCS 0-9, HE MCS 0-11.
 * 5 GHz: the same; V3 has four unused places before 6 Mbit/s, V4 does not. */
static const int8_t power_8800[9] = {
    /* indices: 11b, then OFDM low rate, 64, 256 and 1024-QAM per band */
    9, 10, 10, 9, 8, 10, 9, 9, 8
};
static const int8_t power_dcdw[34] = {
    20, 20, 20, 20, 20, 20, 20, 20, 18, 18, 16, 16,
    20, 20, 20, 20, 18, 18, 16, 16, 16, 16,
    20, 20, 20, 20, 18, 18, 16, 16, 16, 16, 15, 15
};
static const int8_t power_dln[34] = {
    18, 18, 18, 18, 18, 18, 18, 18, 16, 16, 15, 15,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14, 13, 13
};
static const int8_t power_d80[68] = {
    18, 18, 18, 18, 18, 18, 18, 18, 16, 16, 15, 15,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14, 13, 13,
    -128, -128, -128, -128, 18, 18, 18, 18, 16, 16, 15, 15,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14,
    18, 18, 18, 18, 16, 16, 14, 14, 13, 13, 12, 12
};
static const int8_t power_d80n[68] = {
    22, 22, 22, 22, 22, 22, 22, 22, 21, 21, 20, 20,
    20, 20, 20, 20, 18, 18, 18, 18, 17, 17,
    22, 22, 22, 20, 20, 20, 20, 20, 19, 19, 17, 17,
    -128, -128, -128, -128, 20, 19, 19, 19, 19, 19, 19, 18,
    20, 20, 20, 19, 19, 19, 18, 17, 14, 14,
    20, 20, 20, 19, 19, 19, 19, 18, 13, 13, 13, 13
};
/* The 6 GHz part that follows stays 0. */
static const int8_t power_d80x2[64] = {
    18, 18, 18, 18, 18, 18, 18, 18, 16, 16, 15, 15,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14, 13, 13,
    18, 18, 18, 18, 16, 16, 15, 15,
    18, 18, 18, 18, 16, 16, 15, 15, 14, 14,
    18, 18, 18, 18, 16, 16, 14, 14, 13, 13, 12, 12
};

static const struct {
    const int8_t *values;
    size_t count;
} powers[AIC_CHIP_COUNT] = {
    /* in the order of aic_chip_id */
    { power_8800, sizeof(power_8800) },
    { power_dcdw, sizeof(power_dcdw) },
    { power_dln, sizeof(power_dln) },
    { power_d80, sizeof(power_d80) },
    { power_d80n, sizeof(power_d80n) },
    { power_d80x2, sizeof(power_d80x2) }
};

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static size_t put_power(uint8_t *out, size_t capacity, uint8_t chip)
{
    const size_t size = aic_chip_get(chip)->power_format == AIC_POWER_INDEX
                            ? POWER_INDEX_SIZE : POWER_SIZE;

    if (capacity < size)
        return 0;
    memset(out, 0, size);
    out[0] = 1;
    memcpy(out + 1, powers[chip].values, powers[chip].count);
    return size;
}

static size_t put_calibration(uint8_t *out, size_t capacity, uint8_t chip)
{
    aic_rf_calibration calibration;
    size_t size;

    if (!aic_chip_rf_calibration(chip, &calibration))
        return 0;
    size = aic_put_rf_calibration(out, capacity, AIC_ABI_USB, &calibration);
    if (size != CALIBRATION_V1_SIZE ||
        aic_chip_get(chip)->rf_calibration_version == 1)
        return size;
    /* Version 2 goes on with room for saved results. This asks for them;
     * the magic number is another one to hand results in. */
    if (capacity < CALIBRATION_V2_SIZE)
        return 0;
    memset(out + size, 0, CALIBRATION_V2_SIZE - size);
    put32(out + 24, 0x52435747);
    put32(out + 28, 0);    /* the vendor calls it info_flag, */
    put32(out + 32, 0x4f); /* and this calib_flag */
    return CALIBRATION_V2_SIZE;
}

int aic_start_radio(uint8_t chip, int h_variant, unsigned index,
                    aic_start_message *message, uint8_t *out, size_t capacity)
{
    const unsigned tables = chip == AIC_CHIP_DCDW ? 4 : 0;
    size_t length;

    if (!aic_chip_get(chip) || !message || !out)
        return -1;
    if (index == 0) {
        message->id = AIC_MM_SET_TXPWR_LVL_REQ;
        message->confirm = AIC_MM_SET_TXPWR_LVL_CFM;
        length = put_power(out, capacity, chip);
    } else if (index <= tables) {
        message->id = AIC_CHIP_RF_TABLE_REQ;
        message->confirm = AIC_CHIP_RF_TABLE_CFM;
        length = aic_chip_put_rf_table(out, capacity, chip, h_variant,
                                       index - 1);
    } else if (index == tables + 1) {
        message->id = AIC_MM_SET_RF_CALIB_REQ;
        message->confirm = AIC_MM_SET_RF_CALIB_CFM;
        length = put_calibration(out, capacity, chip);
    } else {
        return 0;
    }
    message->length = (uint16_t)length;
    return length ? 1 : -1;
}

int aic_start_running(uint8_t chip, unsigned index,
                      aic_start_message *message, uint8_t *out,
                      size_t capacity)
{
    if (!aic_chip_get(chip) || !message || !out)
        return -1;
    if (chip != AIC_CHIP_DCDW || index)
        return 0;
    if (capacity < 12)
        return -1;
    /* The vendor driver calls it rx_gain and sends it after each start. */
    message->id = AIC_DBG_MEM_MASK_WRITE_REQ;
    message->confirm = AIC_DBG_MEM_MASK_WRITE_CFM;
    message->length = 12;
    put32(out, 0x4033b300);
    put32(out + 4, 0xff);
    put32(out + 8, 0x0e);
    return 1;
}

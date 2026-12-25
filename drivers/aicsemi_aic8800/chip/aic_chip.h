/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 chips: device identifiers, properties and firmware files.
 *
 * The numbers come from the vendor driver (radxa-pkg/aic8800; Copyright (C)
 * RivieraWaves, AICSemi). Nothing here depends on the WDK or on the bus.
 */
#pragma once
#include "../core/aic_msg.h"
#include "../core/aic_rx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AIC_CHIP_8800,  /* AIC8800, AIC8801 once its firmware runs */
    AIC_CHIP_DCDW,  /* AIC8800DC, AIC8800DW */
    AIC_CHIP_DLN,   /* AIC8800DLN, AIC8800DWN */
    AIC_CHIP_D80,   /* AIC8800D80, AIC8800D40 */
    AIC_CHIP_D80N,  /* AIC8800D80N, D80LN, D80WN, D40N, D40LN, D40WN */
    AIC_CHIP_D80X2, /* AIC8800D80X2, D40X2, D89X2 */
    AIC_CHIP_COUNT
} aic_chip_id;

/* What a device with a given product number still needs. */
typedef enum {
    /* Boot ROM: load all firmware, then the chip leaves the bus and returns
     * with the product number of an AIC_STAGE_RUNNING device. */
    AIC_STAGE_BOOT,
    /* The firmware that the boot stage loaded is running. */
    AIC_STAGE_RUNNING,
    /* The device stays on the bus and carries the network traffic once its
     * firmware runs. On USB these are the chips with firmware in ROM; on
     * SDIO and PCIe this is every chip. */
    AIC_STAGE_ROM
} aic_stage;

/* The message that sets the transmit power (AIC_MM_SET_TXPWR_LVL_REQ). */
typedef enum {
    AIC_POWER_INDEX,    /* nine gain indices */
    AIC_POWER_LEVEL_V2, /* dBm per rate, 2.4 GHz only */
    AIC_POWER_LEVEL_V3, /* dBm per rate, both bands: aic_power_levels */
    AIC_POWER_LEVEL_V4  /* as V3, for two antennas */
} aic_power_format;

typedef enum {
    AIC_BUS_USB,
    AIC_BUS_SDIO,
    AIC_BUS_PCIE
} aic_bus;

typedef struct {
    const char *name;
    /* Upper limits. The firmware reports in AIC_MM_VERSION_CFM the width and
     * streams it supports, and after the stack start whether it has 5 GHz. */
    uint8_t has_5g;
    uint8_t max_width;      /* AIC_WIDTH_* */
    uint8_t max_streams;
    uint8_t he_max_mcs;     /* 802.11ax */
    uint8_t short_guard_80; /* VHT at 80 MHz; see aic_device_radio() */
    uint8_t power_format;   /* aic_power_format */
    uint8_t rf_calibration_version; /* layout of AIC_MM_SET_RF_CALIB_REQ */
    uint8_t vendor_info;    /* third byte of AIC_MM_SET_STACK_START_REQ */
    uint8_t usb_message_in; /* messages may have a bulk IN pipe of their own */
    uint32_t calibrate_2g4, calibrate_5g;
} aic_chip;

typedef struct {
    uint8_t bus;   /* aic_bus */
    uint8_t chip;  /* aic_chip_id */
    uint8_t stage; /* aic_stage */
    uint16_t vendor, product;
    /* AIC_STAGE_BOOT: the product number it returns with, as the names in the
     * vendor driver suggest; 0: the source does not settle it. For messages
     * to people only, since the vendor number may change as well. */
    uint16_t returns_as;
} aic_device_id;

/* Every firmware file the driver accepts: those for USB devices from 0 on,
 * those for SDIO and PCIe devices from AIC_FIRMWARE_SDIO_FIRST and
 * AIC_FIRMWARE_PCIE_FIRST on. */
typedef enum {
#define AIC_FIRMWARE(id, chip, abi, name, size, ...) AIC_FIRMWARE_##id,
#include "../firmware_hashes.inc"
#undef AIC_FIRMWARE
    AIC_FIRMWARE_COUNT,
    AIC_FIRMWARE_SDIO_FIRST = 0x80,
    AIC_FIRMWARE_SDIO_BEFORE = AIC_FIRMWARE_SDIO_FIRST - 1,
#define AIC_FIRMWARE(id, chip, abi, name, size, ...) AIC_FIRMWARE_##id,
#include "../sdio_firmware_hashes.inc"
#undef AIC_FIRMWARE
    AIC_FIRMWARE_SDIO_END,
    AIC_FIRMWARE_PCIE_FIRST = 0xc0,
    AIC_FIRMWARE_PCIE_BEFORE = AIC_FIRMWARE_PCIE_FIRST - 1,
#define AIC_FIRMWARE(id, chip, abi, name, size, ...) AIC_FIRMWARE_##id,
#include "../pcie_firmware_hashes.inc"
#undef AIC_FIRMWARE
    AIC_FIRMWARE_PCIE_END
} aic_firmware_id;

enum { AIC_SHA256_SIZE = 32, AIC_FIRMWARE_NAME_MAX = 40 };

typedef struct {
    const char *name; /* ASCII, no path */
    uint32_t size;
    uint8_t chip;     /* aic_chip_id */
    uint8_t abi;      /* aic_abi: which message layouts it speaks */
    uint8_t sha256[AIC_SHA256_SIZE];
} aic_firmware;

const aic_chip *aic_chip_get(uint8_t chip);
const aic_firmware *aic_firmware_get(uint32_t id);
/* NULL for a device that is not supported. */
const aic_device_id *aic_device_find(aic_bus bus, uint16_t vendor,
                                     uint16_t product);
/*
 * The same from the hardware IDs of a USB device: count characters of UTF-16,
 * each ID with a zero behind it. NULL also for another bus.
 */
const aic_device_id *aic_device_from_ids(const uint16_t *ids, size_t count);
/* The devices of each bus. NULL past the end. */
const aic_device_id *aic_device_get(size_t index);
const aic_device_id *aic_sdio_device_get(size_t index);
const aic_device_id *aic_pcie_device_get(size_t index);
/*
 * What to tell the firmware and the system about the radio of a device: the
 * limits of its chip, except where the vendor driver treats the same chip
 * differently on another bus. NULL: no such device; returns 0.
 */
int aic_device_radio(const aic_device_id *device, aic_radio *radio);
/* Message layouts (aic_abi) of the firmware for this device. */
uint8_t aic_device_abi(const aic_device_id *device);
/* How to split what the data pipe of a USB device delivers. */
aic_split_mode aic_chip_usb_split(uint8_t chip, int super_speed);

/* The vendor's calibration request for a chip. */
int aic_chip_rf_calibration(uint8_t chip, aic_rf_calibration *calibration);

/*
 * Gain tables that the AIC8800DC and DW need after AIC_MM_SET_STACK_START_REQ
 * and after the transmit power, before the RF calibration. Each is one
 * AIC_CHIP_RF_TABLE_REQ to AIC_TASK_MM. The function returns the length of
 * request number index, or 0 when there is none left for this chip.
 */
enum {
    AIC_CHIP_RF_TABLE_REQ = 103,
    AIC_CHIP_RF_TABLE_CFM = 104,
    AIC_CHIP_RF_TABLE_SIZE = 260
};
size_t aic_chip_put_rf_table(uint8_t *out, size_t capacity, uint8_t chip,
                             int h_variant, unsigned index);

#ifdef __cplusplus
}
#endif

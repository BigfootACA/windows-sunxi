/* SPDX-License-Identifier: GPL-2.0-only */
/* AIC8800 chip table, see aic_chip.h. */
#include "aic_chip.h"
#include "aic_dcdw.h"
#include <string.h>

/* Vendor numbers of USB and PCIe, then those of SDIO. */
enum {
    VENDOR_AIC = 0xa69c,
    VENDOR_AIC_V2 = 0x368b,
    VENDOR_SDIO_8801 = 0x5449,
    VENDOR_SDIO = 0xc8a1
};

static const aic_firmware firmwares[AIC_FIRMWARE_COUNT] = {
#define AIC_FIRMWARE(id, chip, abi, name, size, ...) \
    { name, size, chip, abi, { __VA_ARGS__ } },
#include "../firmware_hashes.inc"
#undef AIC_FIRMWARE
};

static const aic_firmware
    sdio_firmwares[AIC_FIRMWARE_SDIO_END - AIC_FIRMWARE_SDIO_FIRST] = {
#define AIC_FIRMWARE(id, chip, abi, name, size, ...) \
    { name, size, chip, abi, { __VA_ARGS__ } },
#include "../sdio_firmware_hashes.inc"
#undef AIC_FIRMWARE
};

static const aic_firmware
    pcie_firmwares[AIC_FIRMWARE_PCIE_END - AIC_FIRMWARE_PCIE_FIRST] = {
#define AIC_FIRMWARE(id, chip, abi, name, size, ...) \
    { name, size, chip, abi, { __VA_ARGS__ } },
#include "../pcie_firmware_hashes.inc"
#undef AIC_FIRMWARE
};

static const aic_chip chips[AIC_CHIP_COUNT] = {
    /* name, 5 GHz, width, streams, HE MCS, short guard interval at 80 MHz,
     * power, calibration version, vendor_info, message pipe, calibration
     * steps. The vendor driver uses at most 40 MHz with the AIC8800, on USB
     * and on SDIO. */
    { "AIC8800", 1, AIC_WIDTH_40, 1, 9, 0, AIC_POWER_INDEX, 1, 0x20, 0,
      0xbf, 0x3f },
    { "AIC8800DC/DW", 0, AIC_WIDTH_40, 1, 9, 0, AIC_POWER_LEVEL_V2, 1, 0, 1,
      0x0f8f, 0 },
    /* The vendor driver leaves both calibration masks at zero here. */
    { "AIC8800DLN/DWN", 0, AIC_WIDTH_40, 1, 11, 0, AIC_POWER_LEVEL_V2, 1, 0, 1,
      0, 0 },
    { "AIC8800D80", 1, AIC_WIDTH_80, 1, 11, 1, AIC_POWER_LEVEL_V3, 1, 0x20, 1,
      0x0f8f, 0x0f0f },
    { "AIC8800D80N", 1, AIC_WIDTH_80, 1, 11, 0, AIC_POWER_LEVEL_V3, 1, 0x20, 1,
      0x0f8f, 0x0f0f },
    { "AIC8800D80X2", 1, AIC_WIDTH_80, 2, 11, 1, AIC_POWER_LEVEL_V4, 2, 0x20, 1,
      0x0f8f, 0x0f0f },
};

#define USB(vendor, product, chip, stage, returns_as) \
    { AIC_BUS_USB, chip, AIC_STAGE_##stage, vendor, product, returns_as }

static const aic_device_id devices[] = {
    USB(VENDOR_AIC, 0x8800, AIC_CHIP_8800, BOOT, 0x8801),
    USB(VENDOR_AIC, 0x8801, AIC_CHIP_8800, RUNNING, 0),
    USB(VENDOR_AIC, 0x88dc, AIC_CHIP_DCDW, ROM, 0),     /* DC */
    USB(VENDOR_AIC, 0x88dd, AIC_CHIP_DCDW, ROM, 0),     /* DW */
    USB(VENDOR_AIC, 0x88de, AIC_CHIP_DCDW, ROM, 0),     /* DC */
    USB(VENDOR_AIC, 0x8d40, AIC_CHIP_D80, BOOT, 0x8d41),
    USB(VENDOR_AIC, 0x8d41, AIC_CHIP_D80, RUNNING, 0),
    USB(VENDOR_AIC, 0x8d80, AIC_CHIP_D80, BOOT, 0x8d81),
    USB(VENDOR_AIC, 0x8d81, AIC_CHIP_D80, RUNNING, 0),
    USB(VENDOR_AIC_V2, 0x8870, AIC_CHIP_DLN, ROM, 0),   /* DWN */
    USB(VENDOR_AIC_V2, 0x8871, AIC_CHIP_DLN, ROM, 0),   /* DLN */
    USB(VENDOR_AIC_V2, 0x8d45, AIC_CHIP_D80N, ROM, 0),
    USB(VENDOR_AIC_V2, 0x8d46, AIC_CHIP_D80N, ROM, 0),  /* D80LN */
    USB(VENDOR_AIC_V2, 0x8d47, AIC_CHIP_D80N, ROM, 0),  /* D80WN */
    USB(VENDOR_AIC_V2, 0x8d48, AIC_CHIP_D80N, ROM, 0),  /* D40N */
    USB(VENDOR_AIC_V2, 0x8d49, AIC_CHIP_D80N, ROM, 0),  /* D40LN */
    USB(VENDOR_AIC_V2, 0x8d4a, AIC_CHIP_D80N, ROM, 0),  /* D40WN */
    /* Seen on one D80 adapter that boots as a69c:8d80. */
    USB(VENDOR_AIC_V2, 0x8d81, AIC_CHIP_D80, RUNNING, 0),
    USB(VENDOR_AIC_V2, 0x8d90, AIC_CHIP_D80X2, BOOT, 0x8d91),
    USB(VENDOR_AIC_V2, 0x8d91, AIC_CHIP_D80X2, RUNNING, 0),
    USB(VENDOR_AIC_V2, 0x8d92, AIC_CHIP_D80X2, BOOT, 0),    /* D40X2 */
    USB(VENDOR_AIC_V2, 0x8d99, AIC_CHIP_D80X2, RUNNING, 0), /* D89X2 */
};

/* The device numbers of function 1. The vendor numbers function 2 of the
 * AIC8801 as 0146 and that of the AIC8800D80 as 0182. */
#define SDIO(vendor, product, chip) \
    { AIC_BUS_SDIO, chip, AIC_STAGE_ROM, vendor, product, 0 }

static const aic_device_id sdio_devices[] = {
    SDIO(VENDOR_SDIO_8801, 0x0145, AIC_CHIP_8800),
    SDIO(VENDOR_SDIO, 0xc08d, AIC_CHIP_DCDW),
    SDIO(VENDOR_SDIO, 0x0082, AIC_CHIP_D80),
    SDIO(VENDOR_SDIO, 0x9081, AIC_CHIP_D80N),
    SDIO(VENDOR_SDIO, 0x9082, AIC_CHIP_D80N), /* D80LN */
    SDIO(VENDOR_SDIO, 0x9083, AIC_CHIP_D80N), /* D80WN: no Bluetooth */
    SDIO(VENDOR_SDIO, 0x9084, AIC_CHIP_D80N), /* D40N */
    SDIO(VENDOR_SDIO, 0x9085, AIC_CHIP_D80N), /* D40LN */
    SDIO(VENDOR_SDIO, 0x9086, AIC_CHIP_D80N), /* D40WN: no Bluetooth */
    SDIO(VENDOR_SDIO, 0x2082, AIC_CHIP_D80X2),
};

#define PCIE(product, chip) \
    { AIC_BUS_PCIE, chip, AIC_STAGE_ROM, VENDOR_AIC, product, 0 }

static const aic_device_id pcie_devices[] = {
    PCIE(0x8d80, AIC_CHIP_D80),
    PCIE(0x8d90, AIC_CHIP_D80X2),
};

const aic_chip *aic_chip_get(uint8_t chip)
{
    return chip < AIC_CHIP_COUNT ? &chips[chip] : NULL;
}

const aic_firmware *aic_firmware_get(uint32_t id)
{
    if (id >= AIC_FIRMWARE_PCIE_FIRST)
        return id < AIC_FIRMWARE_PCIE_END
                   ? &pcie_firmwares[id - AIC_FIRMWARE_PCIE_FIRST] : NULL;
    if (id >= AIC_FIRMWARE_SDIO_FIRST)
        return id < AIC_FIRMWARE_SDIO_END
                   ? &sdio_firmwares[id - AIC_FIRMWARE_SDIO_FIRST] : NULL;
    return id < AIC_FIRMWARE_COUNT ? &firmwares[id] : NULL;
}

const aic_device_id *aic_device_get(size_t index)
{
    return index < sizeof(devices) / sizeof(devices[0]) ? &devices[index]
                                                        : NULL;
}

const aic_device_id *aic_sdio_device_get(size_t index)
{
    return index < sizeof(sdio_devices) / sizeof(sdio_devices[0])
               ? &sdio_devices[index] : NULL;
}

const aic_device_id *aic_pcie_device_get(size_t index)
{
    return index < sizeof(pcie_devices) / sizeof(pcie_devices[0])
               ? &pcie_devices[index] : NULL;
}

const aic_device_id *aic_device_find(aic_bus bus, uint16_t vendor,
                                     uint16_t product)
{
    const aic_device_id *id;

    for (size_t i = 0; (id = bus == AIC_BUS_SDIO ? aic_sdio_device_get(i)
                           : bus == AIC_BUS_PCIE ? aic_pcie_device_get(i)
                                                 : aic_device_get(i)) != NULL;
         i++) {
        if (id->bus == bus && id->vendor == vendor && id->product == product)
            return id;
    }
    return NULL;
}

static int hex4(const uint16_t *text, uint16_t *value)
{
    *value = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t c = text[i];

        c = c >= '0' && c <= '9' ? c - '0'
          : c >= 'A' && c <= 'F' ? c - 'A' + 10
          : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
        if (c == 16)
            return 0;
        *value = (uint16_t)(*value << 4 | c);
    }
    return 1;
}

const aic_device_id *aic_device_from_ids(const uint16_t *ids, size_t count)
{
    /* '#': the four digits of a number. */
    static const char form[] = "USB\\VID_#&PID_#";
    uint16_t number[2];

    for (size_t at = 0; at < count; at++) {
        size_t next = at, found = 0, i;

        if (at && ids[at - 1])
            continue;       /* not the start of an ID */
        for (i = 0; form[i]; i++) {
            size_t need = form[i] == '#' ? 4 : 1;

            if (count - next < need)
                break;
            if (form[i] == '#' ? !hex4(ids + next, &number[found])
                               : (ids[next] & ~0x20) != (form[i] & ~0x20))
                break;
            found += form[i] == '#';
            next += need;
        }
        if (!form[i])
            return aic_device_find(AIC_BUS_USB, number[0], number[1]);
    }
    return NULL;
}

int aic_device_radio(const aic_device_id *device, aic_radio *radio)
{
    const aic_chip *chip = device ? aic_chip_get(device->chip) : NULL;

    if (!chip || !radio)
        return 0;
    radio->max_width = chip->max_width;
    radio->streams = chip->max_streams;
    radio->he_max_mcs = chip->he_max_mcs;
    radio->short_guard_80 = chip->short_guard_80;
    if (device->bus == AIC_BUS_SDIO && device->chip == AIC_CHIP_D80N) {
        radio->short_guard_80 = 1;
        if (device->product == 0x9083 || device->product == 0x9086) {
            /* D80WN and D40WN: the vendor gives them the capabilities of a
             * chip without 80 MHz and only the width of a D80N. That looks
             * like an oversight; the smaller set is right in both cases. */
            radio->max_width = AIC_WIDTH_40;
            radio->he_max_mcs = 9;
            radio->short_guard_80 = 0;
        }
    }
    return 1;
}

uint8_t aic_device_abi(const aic_device_id *device)
{
    switch (device->bus) {
    case AIC_BUS_USB:
        return AIC_ABI_USB;
    case AIC_BUS_SDIO:
        return AIC_ABI_SDIO;
    default:
        return device->chip == AIC_CHIP_D80X2 ? AIC_ABI_PCIE_X2
                                              : AIC_ABI_PCIE;
    }
}

aic_split_mode aic_chip_usb_split(uint8_t chip, int super_speed)
{
    if (chip == AIC_CHIP_8800 || chip == AIC_CHIP_DCDW ||
        (chip == AIC_CHIP_D80X2 && super_speed))
        return AIC_SPLIT_SINGLE;
    return AIC_SPLIT_USB_DATA;
}

int aic_chip_rf_calibration(uint8_t chip, aic_rf_calibration *calibration)
{
    if (chip >= AIC_CHIP_COUNT)
        return 0;
    calibration->calibrate_2g4 = chips[chip].calibrate_2g4;
    calibration->calibrate_5g = chips[chip].calibrate_5g;
    calibration->alpha = 0x0c34c008;
    calibration->bt_enable = 0;
    calibration->bt_parameter = 0x264203;
    calibration->xtal_cap = 0;
    calibration->xtal_fine = 0;
    return 1;
}

size_t aic_chip_put_rf_table(uint8_t *out, size_t capacity, uint8_t chip,
                             int h_variant, unsigned index)
{
    const uint32_t *words;
    size_t count;
    uint8_t select, offset;

    if (chip != AIC_CHIP_DCDW || index >= 4 ||
        capacity < AIC_CHIP_RF_TABLE_SIZE)
        return 0;
    if (index < 2) {
        words = aic_dcdw_tx_gain[h_variant ? 1 : 0][index];
        count = AIC_DCDW_TX_GAIN_WORDS;
        select = 1;
        offset = (uint8_t)(index * 16);
    } else {
        words = aic_dcdw_rx_gain[index - 2];
        count = AIC_DCDW_RX_GAIN_WORDS;
        select = 0;
        offset = (uint8_t)((index - 2) * 32);
    }
    memset(out, 0, AIC_CHIP_RF_TABLE_SIZE);
    out[0] = select;
    out[1] = offset;
    out[2] = 16; /* entries; out[3] is the default page */
    for (size_t i = 0; i < count; i++) {
        out[4 + i * 4] = (uint8_t)words[i];
        out[5 + i * 4] = (uint8_t)(words[i] >> 8);
        out[6 + i * 4] = (uint8_t)(words[i] >> 16);
        out[7 + i * 4] = (uint8_t)(words[i] >> 24);
    }
    return AIC_CHIP_RF_TABLE_SIZE;
}

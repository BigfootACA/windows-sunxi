/* SPDX-License-Identifier: GPL-2.0-only */
/* See test_radio.sh; compiled once for every tree of the vendor's driver. */
#include "chip/aic_chip.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16_l;
enum { IEEE80211_HE_MCS_SUPPORT_0_7, IEEE80211_HE_MCS_SUPPORT_0_9,
       IEEE80211_HE_MCS_SUPPORT_0_11 };
enum { USB_SPEED_HIGH = 3, AICWF_USB_MAX_AMSDU_PKT_SIZE = 1 };
struct parameters { int he_mcs_map, nss; bool sgi80, use_80, use_2040; };
struct udev { int speed; };
struct bus_device { int CHIP_FIELD; struct udev *udev; };
#define aic_usb_dev bus_device
#define aic_sdio_dev bus_device
struct rwnx_hw {
    struct bus_device *usbdev, *sdiodev, *pcidev;
    struct parameters *mod_params;
};
static bool aicwf_usb_rx_aggr;
static int aicwf_usb_max_pkt_size;
#define COMMON_PARAM(name, softmac, fullmac) .name = fullmac,
#define AICWFDBG(...) ((void)0)
#include "vendor.inc"

static int vendor_chip(struct bus_device *device, const aic_device_id *id)
{
#if defined(BUS_USB)
    return !aicwf_usb_chipmatch(device, id->vendor, id->product);
#elif defined(BUS_SDIO)
    return !aicwf_sdio_chipmatch(device, id->vendor, id->product);
#else
    device->CHIP_FIELD = id->product == 0x8d80 ? PRODUCT_ID_AIC8800D80
                                               : PRODUCT_ID_AIC8800D80X2;
    return 1;
#endif
}

int main(int argc, char **argv)
{
    const aic_device_id *id;
    unsigned compared = 0, skipped = 0, failed = 0;
    aic_radio radio;

    for (size_t i = 0; (id = BUS == AIC_BUS_USB ? aic_device_get(i)
                             : BUS == AIC_BUS_SDIO ? aic_sdio_device_get(i)
                                                   : aic_pcie_device_get(i));
         i++) {
        struct udev speed = { USB_SPEED_HIGH };
        struct bus_device device = { 0, &speed };
        struct parameters p = defaults;
        struct rwnx_hw hw = { &device, &device, &device, &p };
        int width, mcs, nss;

        /* The vendor's Wi-Fi module does not know the boot devices. */
        if (id->stage == AIC_STAGE_BOOT || !vendor_chip(&device, id)) {
            skipped++;
            continue;
        }
        limits(&hw);
        width = p.use_80 ? AIC_WIDTH_80 : p.use_2040 ? AIC_WIDTH_40
                                                     : AIC_WIDTH_20;
        mcs = p.he_mcs_map == IEEE80211_HE_MCS_SUPPORT_0_11 ? 11 : 9;
        nss = streams(&hw);
        if (!aic_device_radio(id, &radio))
            return 1;
        compared++;
        /* Two streams are the default of the vendor's module where the chip
         * does not decide; the firmware's version then lowers it. */
        if (radio.max_width != width || radio.he_max_mcs != mcs ||
            radio.short_guard_80 != p.sgi80 || radio.streams > nss) {
            printf("%04x:%04x: %d %d %d %d, vendor %d %d %d %d\n", id->vendor,
                   id->product, radio.max_width, radio.streams,
                   radio.he_max_mcs, radio.short_guard_80, width, nss, mcs,
                   p.sgi80);
            failed++;
        } else if (radio.streams != nss) {
            printf("%04x:%04x: one stream here, the vendor asks the "
                   "firmware\n", id->vendor, id->product);
        }
    }
    if (aic_device_radio(NULL, &radio))
        failed++;
    printf("%s: %u devices compared, %u not in the vendor's module, "
           "%u differ\n", argc > 1 ? argv[1] : "", compared, skipped, failed);
    return failed || !compared;
}

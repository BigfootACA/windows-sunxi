#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Compares aic_device_radio() with what the code of the vendor's Linux driver
# decides for every device on every bus:
#   AIC_VENDOR_SOURCE=<radxa-pkg/aic8800>/src tests/test_radio.sh
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
vendor=${AIC_VENDOR_SOURCE:-$root/../../out/ref/radxa-aic8800/src}
if [[ ! -d $vendor ]]; then
    echo "AIC8800 radio limits: skipped, no vendor source"
    exit 0
fi
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
# compare <bus> <tree> <header> <chip field> <file with the chip match>
compare() {
    local dir=$vendor/$2/aic8800_fdrv
    {
        echo 'enum {'
        grep -hE '^[[:space:]]+PRODUCT_ID_AIC' "$dir/$3"
        echo '};'
        grep -hE '^#define (USB_PRODUCT|SDIO_(VENDOR|DEVICE))_ID_AIC' \
            "$dir/$3" || :
        # The defaults, then the part that depends on the chip.
        echo 'static const struct parameters defaults = {'
        grep -hE '^[[:space:]]+COMMON_PARAM\((he_mcs_map|sgi80|use_80|use_2040|nss),' \
            "$dir/rwnx_mod_params.c"
        echo '};'
        echo 'static void limits(struct rwnx_hw *rwnx_hw) {'
        sed -n '/^int rwnx_handle_dynparams/,/Set wiphy parameters/p' \
            "$dir/rwnx_mod_params.c" |
            sed -n '/check he_mcs max\|^ *if (rwnx_hw->sdiodev->chipid == \|^\trwnx_hw->mod_params->sgi80 = true;/,$p'
        echo '}'
        echo 'static int streams(struct rwnx_hw *rwnx_hw) {'
        echo '    int nss = rwnx_hw->mod_params->nss;'
        # "if (the chip) nss = 1;", on two lines and in one tree with braces
        sed -n '/^static void rwnx_set_vht_capa/,/^}/{
            /if *(rwnx_hw->[a-z]*->chip_\{0,1\}id [<=]= /{N;s/{//;p;q}
            }' "$dir/rwnx_mod_params.c"
        echo '    return nss; }'
        case $1 in
        PCIE) ;;
        *) sed -n "/^static int aicwf_[a-z]*_chipmatch/,/^}/p" "$dir/$5" ;;
        esac
    } > "$tmp/vendor.inc"
    "${CC:-cc}" -std=gnu11 -O1 -g -w -fsanitize=address,undefined \
        -fno-sanitize-recover=all -DBUS_"$1" -DBUS=AIC_BUS_"$1" \
        -DCHIP_FIELD="$4" -I "$tmp" -I "$root" -o "$tmp/test" \
        "$root/tests/test_radio.c" "$root/chip/aic_chip.c" \
        "$root/chip/aic_dcdw.c"
    "$tmp/test" "$2"
}
compare USB USB/driver_fw/drivers/aic8800 aicwf_usb.h chipid aicwf_usb.c
compare SDIO SDIO/driver_fw/driver/aic8800 aicwf_sdio.h chipid aicwf_sdio.c
compare PCIE PCIE/driver_fw/driver/aic8800 aicwf_pcie.h chip_id -
compare PCIE PCIE/driver_fw/driver/aic8800d80x2 aicwf_pcie.h chip_id -

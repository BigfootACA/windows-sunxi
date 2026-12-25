#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the portable transmit code with the address and undefined
# behaviour sanitizers. With AIC_VENDOR (the "src" folder of the vendor's
# Linux driver) and AIC_VENDOR_STUB (a folder with minimal linux/ headers) set,
# the layouts are also compared with the headers of all four driver trees.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Wconversion -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -c -o "$tmp/data.o" "$root/core/aic_data.c"
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "$root/tests/test_data.c" "$tmp/data.o"
"$tmp/test"
[ -n "${AIC_VENDOR:-}" ] || exit 0
common=(-DCONFIG_RWNX_FULLMAC -DNX_VIRT_DEV_MAX=4 -DNX_REMOTE_STA_MAX=32
    -DNX_REMOTE_STA_MAX_FOR_OLD_IC=8 -DNX_TXDESC_CNT=64 -DNX_TX_MAX_RATES=4
    -DNX_CHAN_CTXT_CNT=3 -DNX_MU_GROUP_MAX=62 -DNX_TXQ_CNT=5
    -DCONFIG_USER_MAX=1 -DAICWF_RX_REORDER)
check() {
    local name=$1 tree=$2
    shift 2
    # Vendor headers do not compile without warnings.
    "${CC:-cc}" -std=gnu11 -O1 -w -fsanitize=address,undefined \
        -fno-sanitize-recover=all "${common[@]}" "$@" \
        -DAIC_VENDOR_HEADERS -DAIC_VENDOR_NAME="\"$name\"" \
        -I"$AIC_VENDOR_STUB" -I"$AIC_VENDOR/$tree" \
        -o "$tmp/vendor" "$root/tests/test_data.c" "$tmp/data.o"
    "$tmp/vendor"
}
check usb USB/driver_fw/drivers/aic8800/aic8800_fdrv \
    -DAICWF_USB_SUPPORT -DAIC_VENDOR_BUS=AIC_TX_USB
check sdio SDIO/driver_fw/driver/aic8800/aic8800_fdrv \
    -DAICWF_SDIO_SUPPORT -DAIC_VENDOR_BUS=AIC_TX_SDIO
check pcie PCIE/driver_fw/driver/aic8800/aic8800_fdrv \
    -DAICWF_PCIE_SUPPORT -DAIC_VENDOR_BUS=AIC_TX_PCIE
check pcie-x2 PCIE/driver_fw/driver/aic8800d80x2/aic8800_fdrv \
    -DAICWF_PCIE_SUPPORT -DCONFIG_RWNX_SPLIT_TX_BUF \
    -DAIC_VENDOR_BUS=AIC_TX_PCIE_X2

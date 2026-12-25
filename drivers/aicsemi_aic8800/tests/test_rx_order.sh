#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the receive order. With AIC_VENDOR (the "src" folder of the
# vendor's Linux driver) set, the functions that reorder are taken from the
# four driver trees and must deliver the same frames in the same order.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-fsanitize=address,undefined -fno-sanitize-recover=all)
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Wconversion -Werror \
    "${sanitize[@]}" -c -o "$tmp/rx.o" "$root/core/aic_rx.c"
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_rx_order.c" "$tmp/rx.o" \
    "$root/wifi/meter.c" "$root/core/aic_msg.c"
"$tmp/test"
[ -n "${AIC_VENDOR:-}" ] || exit 0
check() {
    local name=$1 tree=$AIC_VENDOR/$2 arguments=$3 function
    grep -hE '^#define (REORDER_UPDATE_TIME|AICWF_REORDER_WINSIZE|SN_LESS|SN_EQUAL)' \
        "$tree/aicwf_txrxif.h" >"$tmp/order.h"
    for function in 'int reord_need_check' 'int reord_rxframe_enqueue' \
        'bool reord_rxframes_process' 'void reord_rxframes_ind' \
        'void reord_timeout_worker' 'int reord_process_unit'; do
        sed -n "/^$function(/,/^}/p" "$tree/rwnx_rx.c"
    done >"$tmp/order.c"
    # The vendor's code does not compile without warnings.
    "${CC:-cc}" -std=gnu11 -O1 -g -w "${sanitize[@]}" -include "$tmp/order.h" \
        -DAIC_VENDOR_ORDER="\"$tmp/order.c\"" -DAIC_VENDOR_NAME="\"$name\"" \
        -DAIC_VENDOR_ARGUMENTS="$arguments" -o "$tmp/vendor" \
        "$root/tests/test_rx_order.c" "$tmp/rx.o" "$root/wifi/meter.c" \
        "$root/core/aic_msg.c"
    "$tmp/vendor"
}
check usb USB/driver_fw/drivers/aic8800/aic8800_fdrv 7
check sdio SDIO/driver_fw/driver/aic8800/aic8800_fdrv 6
check pcie PCIE/driver_fw/driver/aic8800/aic8800_fdrv 5
check pcie-x2 PCIE/driver_fw/driver/aic8800d80x2/aic8800_fdrv 7

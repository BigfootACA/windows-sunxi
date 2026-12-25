#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the first key message to a client of our access point. With
# AIC_VENDOR and AIC_VENDOR_STUB (see test_data.sh) the descriptor is also
# compared with the vendor's structure.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for name in aic_msg aic_ap aic_data; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror \
        "${sanitize[@]}" -c -o "$tmp/$name.o" "$root/core/$name.c"
    objects+=("$tmp/$name.o")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_group_tx.c" "${objects[@]}"
"$tmp/test"
[ -n "${AIC_VENDOR:-}" ] || exit 0
# Vendor headers do not compile without warnings.
"${CC:-cc}" -std=gnu11 -w "${sanitize[@]}" \
    -DCONFIG_RWNX_FULLMAC -DNX_VIRT_DEV_MAX=4 -DNX_REMOTE_STA_MAX=32 \
    -DNX_REMOTE_STA_MAX_FOR_OLD_IC=8 -DNX_TXDESC_CNT=64 -DNX_TX_MAX_RATES=4 \
    -DNX_CHAN_CTXT_CNT=3 -DNX_MU_GROUP_MAX=62 -DNX_TXQ_CNT=5 \
    -DCONFIG_USER_MAX=1 -DAICWF_RX_REORDER -DAICWF_USB_SUPPORT \
    -DAIC_VENDOR_HEADERS -I"$AIC_VENDOR_STUB" \
    -I"$AIC_VENDOR/USB/driver_fw/drivers/aic8800/aic8800_fdrv" \
    -o "$tmp/vendor" "$root/tests/test_group_tx.c" "${objects[@]}"
"$tmp/vendor"

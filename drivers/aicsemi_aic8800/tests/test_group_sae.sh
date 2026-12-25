#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# WPA3 for a group of our own, from the messages of the system to the transfers
# on the bus, once with the address and once with the thread sanitizer.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/include/net/wifi"
for header in ntddk wdf usb usbdlib wdfusb; do
    echo '#include "fake_wdk.h"' > "$tmp/include/$header.h"
done
for header in net/ieee8021q.h net/virtualaddress.h net/wifi/exemptionaction.h \
    netadaptercx.h wificx.h TlvGeneratorParser.hpp; do
    echo '#include "fake_wificx.h"' > "$tmp/include/$header"
done
for sanitizer in ${AIC_SANITIZERS:-address,undefined thread}; do
    flags=(-g -O1 -Wall -Wextra -Werror -Wno-multichar -Wno-unused-function
        "-fsanitize=$sanitizer" -fno-sanitize-recover=all
        -I "$tmp/include" -I "$root/tests")
    objects=()
    for unit in core/aic_ack core/aic_ap core/aic_data core/aic_msg core/aic_rx core/aic_share core/aic_sta chip/aic_chip chip/aic_dcdw chip/aic_start wifi/bss_list wifi/elements wifi/meter tests/fake_wdk; do
        objects+=("$tmp/$(basename "$unit").o")
        "${CC:-cc}" -std=gnu11 "${flags[@]}" -c -o "${objects[-1]}" "$root/$unit.c"
    done
    "${CXX:-c++}" -std=gnu++20 "${flags[@]}" -pthread -o "$tmp/test" \
        "$root/tests/test_group_sae.cpp" "$root"/wifi/{owner,sae,security,data}.cpp "${objects[@]}"
    "$tmp/test"
done

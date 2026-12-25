#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The production transport stream, session, engine and WDI code on a small
# model of the WDK, once with the address and once with the thread sanitizer.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/include"
for header in ntddk wdf usb usbdlib wdfusb; do
    echo '#include "fake_wdk.h"' > "$tmp/include/$header.h"
done
mkdir -p "$tmp/include/net/wifi"
for header in net/ieee8021q.h net/virtualaddress.h net/wifi/exemptionaction.h \
    netadaptercx.h wificx.h TlvGeneratorParser.hpp; do
    echo '#include "fake_wificx.h"' > "$tmp/include/$header"
done
for sanitizer in address,undefined thread; do
    flags=(-g -O1 -Wall -Wextra -Werror -Wno-multichar -Wno-unused-function
        "-fsanitize=$sanitizer" -fno-sanitize-recover=all
        -I "$tmp/include" -I "$root/tests")
    objects=()
    for unit in stream wire bus/aic_bus_usb core/aic_ack core/aic_ap core/aic_data core/aic_msg core/aic_p2p core/aic_rx core/aic_share core/aic_sta chip/aic_chip chip/aic_dcdw chip/aic_start wifi/bss_list wifi/elements wifi/meter tests/fake_wdk; do
        objects+=("$tmp/$(basename "$unit").o")
        "${CC:-cc}" -std=gnu11 "${flags[@]}" -c -o "${objects[-1]}" "$root/$unit.c"
    done
    "${CXX:-c++}" -std=gnu++20 "${flags[@]}" -pthread -o "$tmp/test" \
        "$root/tests/test_wifi_session.cpp" "$root"/wifi/{session,data,engine,command,scan,connect,direct,owner,sae,pmf,recovery,security,standby,adapter}.cpp \
        "${objects[@]}"
    "$tmp/test"
done

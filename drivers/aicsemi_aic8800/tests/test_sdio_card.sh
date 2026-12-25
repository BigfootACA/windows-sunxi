#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host tests of bus/sdio_kmdf.c against a synthetic SD bus driver: the access to
# the card on its own, then the stream with threads and a simulated AIC8800. The
# latter runs once more with the thread sanitizer.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for name in ntddk wdf ntddsd initguid usb usbdlib wdfusb; do
    echo '#include "test_sdio_card.h"' > "$tmp/$name.h"
done
# The Wi-Fi driver is C++.
for name in sdio_kmdf pcie_kmdf aic_bus aic_sdio aic_pcie; do
    printf '#include "test_sdio_card.h"\n#include "%s"\n' "$root/bus/$name.h" |
        "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -fsyntax-only \
            -I"$tmp" -I"$root/tests" -x c++ -
done
build() { # output, sanitizers, sources
    local out=$1 sanitizers=$2
    shift 2
    "${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -Wno-multichar -O1 -g -pthread \
        "-fsanitize=$sanitizers" -fno-sanitize-recover=all \
        -I"$tmp" -I"$root/tests" -o "$tmp/$out" "$@" \
        "$root/tests/test_sdio_windows.c" "$root/bus/aic_sdio.c" \
        "$root/core/aic_data.c" "$root/core/aic_rx.c" "$root/chip/aic_chip.c" \
        "$root/chip/aic_dcdw.c"
}
build card address,undefined "$root/tests/test_sdio_card.c" "$root/chip/aic_load.c"
"$tmp/card"
build stream address,undefined "$root/tests/test_sdio_stream.c"
"$tmp/stream"
build threads thread "$root/tests/test_sdio_stream.c"
"$tmp/threads"

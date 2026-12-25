#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of bus/pcie_kmdf.c with stand-ins for Windows and the chip.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for name in ntddk wdf usb usbdlib wdfusb wdmguid initguid; do
    echo '#include "test_pcie_card.h"' > "$tmp/$name.h"
done
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -Wno-multichar -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$tmp" -I"$root/tests" -o "$tmp/test" "$root/tests/test_pcie_card.c"
"$tmp/test"

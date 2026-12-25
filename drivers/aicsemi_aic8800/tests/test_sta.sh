#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the station state machine with the address and undefined
# behaviour sanitizers.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for unit in core/aic_msg core/aic_sta chip/aic_chip chip/aic_dcdw chip/aic_start; do
    "${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Wconversion -Werror \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        -c -o "$tmp/$(basename "$unit").o" "$root/$unit.c"
done
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "$root/tests/test_sta.c" "$tmp"/aic_*.o
"$tmp/test"

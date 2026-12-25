#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the receive statistics.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "$root/tests/test_meter.c" "$root/wifi/meter.c" \
    "$root/core/aic_msg.c"
"$tmp/test"

#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of bus/aic_sdio.c against a synthetic card.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "$root/tests/test_sdio_bus.c" "$root/bus/aic_sdio.c" \
    "$root/core/aic_data.c" "$root/core/aic_rx.c" "$root/chip/aic_chip.c" \
    "$root/chip/aic_dcdw.c"
"$tmp/test"

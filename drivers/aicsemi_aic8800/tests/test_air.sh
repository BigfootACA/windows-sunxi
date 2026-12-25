#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the beacon and the probe response of core/aic_ap.c. With an
# argument the frames are printed.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sources=("$root/tests/test_air.c")
for name in aic_msg aic_ap aic_p2p; do
    sources+=("$root/core/$name.c")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Wshadow -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "${sources[@]}"
"$tmp/test" "$@"

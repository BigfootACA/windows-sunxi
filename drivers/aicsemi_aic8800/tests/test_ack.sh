#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the merging of TCP acknowledgements with the address and
# undefined behaviour sanitizers.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Wconversion -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -c -o "$tmp/ack.o" "$root/core/aic_ack.c"
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "$root/tests/test_ack.c" "$tmp/ack.o"
"$tmp/test"

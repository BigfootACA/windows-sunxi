#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the information elements that a connection depends on.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for unit in wifi/elements; do
    "${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Wconversion -Werror \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        -c -o "$tmp/$(basename "$unit").o" "$root/$unit.c"
done
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -o "$tmp/test" "$root/tests/test_elements.c" \
    "$tmp/elements.o"
"$tmp/test"

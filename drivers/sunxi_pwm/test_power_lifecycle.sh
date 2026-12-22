#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
cd "$(dirname "$0")"
tmp_gcc="/tmp/test_pwm2_lifecycle_gcc_$$"
tmp_clang="/tmp/test_pwm2_lifecycle_clang_$$"
trap 'rm -f "$tmp_gcc" "$tmp_clang"' EXIT
cc -std=c11 -Wall -Wextra -Werror -Wconversion -pedantic test_power_lifecycle.c -o "$tmp_gcc"
"$tmp_gcc"
clang -std=c11 -Wall -Wextra -Werror -Wconversion -pedantic -fsanitize=address,undefined -fno-omit-frame-pointer test_power_lifecycle.c -o "$tmp_clang"
"$tmp_clang"

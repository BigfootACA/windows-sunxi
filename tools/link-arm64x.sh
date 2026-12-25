#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Link one library of two Mesa builds of the same configuration, one for ARM64
# and one for ARM64EC, into an ARM64X library: ARM64 processes run its native
# half, emulated x64 processes the ARM64EC half.
#   link-arm64x.sh NATIVE_BUILD EC_BUILD TARGET.dll OUTPUT.dll
# Both builds must have linked TARGET before. llvm-mingw must be on PATH.
set -euo pipefail
native=$(realpath "${1:?native build}"); ec=$(realpath "${2:?ARM64EC build}")
target=${3:?target}; out=$(realpath -m "${4:?output}")
cd "$ec"
read -r -a cmd < <(ninja -t commands "$target" | awk '{l=$0} END{print l}')
[[ ${cmd[0]} == *arm64ec-w64-mingw32-clang++ ]] || { echo "unexpected link command: ${cmd[0]}" >&2; exit 1; }
args=()
for ((i = 1; i < ${#cmd[@]}; i++)); do
    a=${cmd[i]}
    case $a in
    -o) args+=(-o "$out"); i=$((i + 1)) ;;
    -Wl,--out-implib=*) ;;
    *.a|*.o|*.obj)
        [[ -e $native/$a ]] || { echo "not in the ARM64 build: $a" >&2; exit 1; }
        args+=("$a" "$native/$a") ;;
    *) args+=("$a") ;;
    esac
done
"${cmd[0]}" -marm64x "${args[@]}"

#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build from the actual MFT mapping and writer. No board or GPU is required.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-"$root/out/ve2-queue-tests"}
mkdir -p "$out"
out=$(cd "$out" && pwd)
if [[ -n ${LLVM_MINGW_BIN:-} ]]; then
    export PATH="$LLVM_MINGW_BIN:$PATH"
fi
cd "$root"
mft=umd/sunxi_video_mft
ve=drivers/sunxi_cedar_ve
{
    sed '/^#pragma once/d; s/^class VeTranscode {$/class VeTranscode { public:/' tests/video/ve-mft-transcode.h
    echo
    echo '#define VE_ENCODER_DEFINE_GUIDS'
    sed '/^#pragma once/d; s/^class Slot {$/class Slot { public:/' "$mft/ve_encoder_internal.h"
    echo
    sed '/^#define VE_ENCODER_DEFINE_GUIDS$/d; /^#include "ve_encoder_internal\.h"$/d' "$mft/ve_encoder_slot.cpp"
    cat tests/video/test-ve2-writer.inc
} >"$out/test-ve2-writer.cpp"
for arch in i686 aarch64; do
    "$arch-w64-mingw32-clang++" -O2 -Wall -Wextra -Werror -std=c++17 -static \
        -Itests/video -I"$mft" -I"$ve" "$out/test-ve2-writer.cpp" -o "$out/test-ve2-writer-$arch.exe" \
        -ld3d11 -ldxgi -lmfplat -lmfuuid -luuid -lole32 -lcfgmgr32 -lstrmiids
done

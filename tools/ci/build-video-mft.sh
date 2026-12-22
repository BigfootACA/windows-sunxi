#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Cross-build ARM64/x86 Video MFT DLLs and optional VE2 writer tests with llvm-mingw.
# Usage: build-video-mft.sh [arm64|x86|all]
set -euo pipefail

mode="${1:-all}"
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"

if [[ -n "${LLVM_MINGW_BIN:-}" ]]; then
    export PATH="$LLVM_MINGW_BIN:$PATH"
fi

ccache_cmd=()
if [[ "${NO_CCACHE:-0}" != "1" ]] && command -v ccache >/dev/null 2>&1; then
    ccache_cmd=(ccache)
fi

build_arm64() {
    local out="out/video-mft-arm64"
    local umd="external/mesa/src/gallium/frontends/d3d10umd"
    local mft="umd/sunxi_video_mft"
    local flags=(-O2 -Wall -Wextra -Werror -I"$umd" -Idrivers/sunxi_cedar_ve)
    mkdir -p "$out"
    for parser in sunxi_mjpeg_parse sunxi_mpeg4_parse; do
        "${ccache_cmd[@]}" aarch64-w64-mingw32-clang "${flags[@]}" -std=c11 \
            -c "$umd/$parser.c" -o "$out/$parser.o"
    done
    for src in sunxi_video_mft video_mft_decode video_mft_output; do
        "${ccache_cmd[@]}" aarch64-w64-mingw32-clang++ "${flags[@]}" -std=c++17 \
            -fno-exceptions -fno-rtti \
            -c "$mft/$src.cpp" -o "$out/$src.o"
    done
    aarch64-w64-mingw32-clang++ "${flags[@]}" -std=c++17 \
        -fno-exceptions -fno-rtti -shared -static \
        -o "$out/sunxi_video_mft.dll" \
        "$out/sunxi_video_mft.o" "$out/video_mft_decode.o" "$out/video_mft_output.o" \
        "$out/sunxi_mjpeg_parse.o" "$out/sunxi_mpeg4_parse.o" \
        "$mft/sunxi_video_mft.def" \
        -ld3d11 -ldxgi -lmfplat -lmfuuid -luuid -lole32 -ladvapi32
    llvm-strip --strip-unneeded "$out/sunxi_video_mft.dll"
}

build_x86() {
    bash tools/build-video-mft-x86.sh out/video-mft-x86
    llvm-strip --strip-unneeded out/video-mft-x86/sunxi_video_mft_x86.dll
}

case "$mode" in
    arm64)
        build_arm64
        ls -lh out/video-mft-arm64/sunxi_video_mft.dll
        ;;
    x86)
        build_x86
        ls -lh out/video-mft-x86/sunxi_video_mft_x86.dll
        ;;
    all)
        build_x86
        build_arm64
        bash tools/build-ve2-writer-test.sh out/ve2-queue-tests
        ls -lh out/video-mft-arm64/sunxi_video_mft.dll \
            out/video-mft-x86/sunxi_video_mft_x86.dll \
            out/ve2-queue-tests/test-ve2-writer-*.exe
        ;;
    *)
        echo "Usage: $0 [arm64|x86|all]" >&2
        exit 2
        ;;
esac

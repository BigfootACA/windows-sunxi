#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the WOW64 decoder and probes without changing the Mesa checkout.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-"$root/out/video-mft-x86"}
mkdir -p "$out"
out=$(cd "$out" && pwd)
if [[ -n ${LLVM_MINGW_BIN:-} ]]; then
    export PATH="$LLVM_MINGW_BIN:$PATH"
fi
cd "$root"
umd=external/mesa/src/gallium/frontends/d3d10umd
mft=umd/sunxi_video_mft
flags=(-O2 -Wall -Wextra -Werror -I"$umd" -Idrivers/sunxi_cedar_ve)
cxx=(i686-w64-mingw32-clang++ "${flags[@]}" -std=c++17 -fno-exceptions -fno-rtti)
for parser in sunxi_mjpeg_parse sunxi_mpeg4_parse; do
    i686-w64-mingw32-clang "${flags[@]}" -std=c11 -c "$umd/$parser.c" -o "$out/$parser.o"
done
for src in sunxi_video_mft video_mft_decode video_mft_output; do
    "${cxx[@]}" -c "$mft/$src.cpp" -o "$out/$src.o"
done
sed 's/^LIBRARY sunxi_video_mft$/LIBRARY sunxi_video_mft_x86/' "$mft/sunxi_video_mft.def" >"$out/sunxi_video_mft_x86.def"
"${cxx[@]}" -shared -static -o "$out/sunxi_video_mft_x86.dll" \
    "$out"/{sunxi_video_mft.o,video_mft_decode.o,video_mft_output.o,sunxi_mjpeg_parse.o,sunxi_mpeg4_parse.o,sunxi_video_mft_x86.def} \
    -ld3d11 -ldxgi -lmfplat -lmfuuid -luuid -lole32 -ladvapi32
"${cxx[@]}" -municode -static -I"$mft" tests/video/test-video-mft.cpp -o "$out/test-video-mft-x86.exe" \
    -lmfplat -lmfuuid -luuid -lole32
"${cxx[@]}" -static tests/video/g1-dxva-mf.cpp -o "$out/g1-dxva-mf-x86.exe" \
    -ld3d11 -ldxgi -lmfplat -lmfuuid -luuid -lole32 -loleaut32 -lstrmiids

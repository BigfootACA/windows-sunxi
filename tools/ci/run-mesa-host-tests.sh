#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build and run standalone Mesa/DXVA host C tests under ASan/UBSan and
# compile-check all DXVA host harnesses.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cc -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -Iexternal/mesa/src/imagination/gallium \
    external/mesa/src/imagination/gallium/tests/pvr_dead_maps_test.c \
    -o "$tmp/pvr_dead_maps_test"
"$tmp/pvr_dead_maps_test"

umd=external/mesa/src/gallium/frontends/d3d10umd
inc=external/mesa/src
ve=drivers/sunxi_cedar_ve

cc -std=c11 -O1 -g -Wall -Wextra \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I"$umd/tests/dxva_host" -I"$umd" -I"$ve" \
    "$umd/tests/sunxi_dxva_status_test.c" "$umd/sunxi_dxva_status.c" \
    -o "$tmp/sunxi_dxva_status_test"
"$tmp/sunxi_dxva_status_test"

cc -std=c11 -O1 -g -Wall -Wextra \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I"$umd" \
    "$umd/tests/sunxi_vc1_parse_test.c" "$umd/sunxi_vc1_parse.c" \
    -o "$tmp/sunxi_vc1_parse_test"
"$tmp/sunxi_vc1_parse_test"

cflags=(
    -std=c11 -O1 -g -Wall -Wextra
    -I"$umd/tests/dxva_host" -I"$umd" -I"$inc" -I"$ve" -I"$ve/umd"
)

cc "${cflags[@]}" -o "$tmp/sunxi_dxva_h264_test" \
    "$umd/tests/sunxi_dxva_h264_test.c" "$umd/sunxi_dxva_h264.c" "$ve/ve_hw.c" \
    "$ve/umd/sunxi_h264_dec_parse.c" "$ve/umd/sunxi_h264_dec_dpb.c"
cc "${cflags[@]}" -o "$tmp/sunxi_dxva_hevc_test" \
    "$umd/tests/sunxi_dxva_hevc_test.c" "$umd/sunxi_dxva_hevc.c" "$ve/ve_hw.c" "$ve/ve_hw_hevc.c"
cc "${cflags[@]}" -o "$tmp/sunxi_dxva_mjpeg_test" \
    "$umd/tests/sunxi_dxva_mjpeg_test.c" "$umd/sunxi_dxva_mjpeg.c" "$umd/sunxi_mjpeg_parse.c" "$ve/ve_hw_jpeg.c"
cc "${cflags[@]}" -o "$tmp/sunxi_dxva_mpeg12_test" \
    "$umd/tests/sunxi_dxva_mpeg12_test.c" "$umd/sunxi_dxva_mpeg12.c" "$ve/ve_hw.c" "$ve/ve_hw_mpeg12.c"
cc "${cflags[@]}" -o "$tmp/sunxi_dxva_mpeg4_test" \
    "$umd/tests/sunxi_dxva_mpeg4_test.c" "$umd/sunxi_dxva_mpeg4.c" "$umd/sunxi_mpeg4_parse.c" "$ve/ve_hw.c" "$ve/ve_hw_mpeg4.c"
cc "${cflags[@]}" -o "$tmp/sunxi_dxva_vp8_test" \
    "$umd/tests/sunxi_dxva_vp8_test.c" "$umd/sunxi_dxva_vp8.c" "$ve/ve_hw.c" "$ve/ve_hw_vp8.c"
cc "${cflags[@]}" -o "$tmp/sunxi_dxva_vp9_test" \
    "$umd/tests/sunxi_dxva_vp9_test.c" "$umd/sunxi_dxva_vp9.c" "$umd/sunxi_vp9_prob.c" "$ve/ve_hw_vp9.c"
cc "${cflags[@]}" -o "$tmp/sunxi_mpeg4_parse_test" \
    "$umd/tests/sunxi_mpeg4_parse_test.c" "$umd/sunxi_mpeg4_parse.c"

echo "Standalone Mesa tests passed and all 8 DXVA host test binaries compiled cleanly."

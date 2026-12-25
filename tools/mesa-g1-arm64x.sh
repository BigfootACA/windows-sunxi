#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Linux-hosted ARM64X build of the 64-bit user mode libraries of sunxi_gpu and
# of the video encoder MFT of sunxi_cedar_ve.
#
# Windows loads the same 64-bit driver libraries into ARM64 processes and into
# emulated x64 processes. An ARM64 library cannot be loaded by the latter, so
# each library here holds two halves: the ARM64 one from mesa-g1-arm64.sh and
# an ARM64EC one built here from the same sources.
#
# Run tools/mesa-g1-arm64.sh first (or have its two build trees up to date).
# Output in $root/out/umd-arm64x:
#   sunxi_gpu_umd.dll, sunxi_gpu_wgl.dll, vulkan_powervr_mesa.dll,
#   sunxi_gpu_opencl.dll, sunxi_gpu_d3d12.dll, sunxi_video_mft.dll,
#   sunxi_ve_encoder.dll (part of the sunxi_cedar_ve package)
# Environment: WDK_INCLUDE, MESA_PRECOMP_BIN, LLVM_MINGW_BIN, G1_JOBS as there.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
mesa="$root/external/mesa"
wdk="${WDK_INCLUDE:-$root/out/wdk-include}"
precomp_bin="${MESA_PRECOMP_BIN:-$root/out/mesa-precomp-cache/bin}"
jobs="${G1_JOBS:-12}"
out="$root/out/umd-arm64x"
obj="$root/out/arm64x-obj"
export PATH="$precomp_bin:${LLVM_MINGW_BIN:+$LLVM_MINGW_BIN:}$PATH"
command -v arm64ec-w64-mingw32-clang >/dev/null || { echo "llvm-mingw with ARM64EC is not on PATH" >&2; exit 1; }
mkdir -p "$out" "$obj"

# 1. The ARM64EC halves of the Mesa libraries.
common=(--wrap-mode=nofallback --buildtype=release -Dplatforms=windows -Dllvm=disabled
        -Dshader-cache=disabled -Dzlib=disabled -Dzstd=disabled
        -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled
        -Dmesa-clc=system -Dprecomp-compiler=system "-Dc_args=-I$wdk" "-Dcpp_args=-I$wdk")
setup() { # DIR MESON_OPTION...
    local dir="$root/out/$1" cache=
    shift
    mkdir -p "$dir"
    if [[ "${NO_CCACHE:-0}" != "1" ]] && command -v ccache >/dev/null 2>&1; then cache="'ccache', "; fi
    cat > "$dir/arm64ec.ini" <<CROSS
[binaries]
c = [$cache'arm64ec-w64-mingw32-clang']
cpp = [$cache'arm64ec-w64-mingw32-clang++']
ar = 'llvm-ar'
strip = 'llvm-strip'
windres = 'arm64ec-w64-mingw32-windres'
pkg-config = '/usr/bin/false'
llvm-config = '/usr/bin/false'
[host_machine]
system = 'windows'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
needs_exe_wrapper = true
CROSS
    [[ -f "$dir/build/build.ninja" ]] || meson setup "$dir/build" "$mesa" --cross-file "$dir/arm64ec.ini" "${common[@]}" "$@"
}
umd=src/gallium/targets/d3d10umd/sunxi_gpu_umd.dll
wgl=src/gallium/targets/wgl/sunxi_gpu_wgl.dll
vk=src/imagination/vulkan/vulkan_powervr_mesa.dll
setup mesa-arm64ec -Dvulkan-drivers= -Dgallium-drivers=softpipe,zink,powervr -Dgallium-d3d10umd=true \
    -Dgallium-d3d10-dll-name=sunxi_gpu_umd -Dgallium-wgl-dll-name=sunxi_gpu_wgl \
    -Dd3d10umd-dxbc-spirv="$root/external/dxbc-spirv"
setup mesa-vk-arm64ec -Dgallium-drivers= -Dvulkan-drivers=imagination
ninja -j"$jobs" -C "$root/out/mesa-arm64ec/build" "$umd" "$wgl"
ninja -j"$jobs" -C "$root/out/mesa-vk-arm64ec/build" "$vk"
"$root/tools/link-arm64x.sh" "$root/out/mesa-arm64/build" "$root/out/mesa-arm64ec/build" "$umd" "$out/sunxi_gpu_umd.dll"
"$root/tools/link-arm64x.sh" "$root/out/mesa-arm64/build" "$root/out/mesa-arm64ec/build" "$wgl" "$out/sunxi_gpu_wgl.dll"
"$root/tools/link-arm64x.sh" "$root/out/mesa-vk-arm64/build" "$root/out/mesa-vk-arm64ec/build" "$vk" "$out/vulkan_powervr_mesa.dll"

# 2. The small libraries: both halves are compiled here.
cd "$root"
halves() { # NAME COMPILER FLAGS -- SOURCE...   -> objects in $obj/NAME
    local name=$1 cc=$2 flags=() t s
    shift 2
    while [[ $1 != -- ]]; do flags+=("$1"); shift; done
    shift
    mkdir -p "$obj/$name"
    for t in aarch64 arm64ec; do
        for s in "$@"; do "$t-w64-mingw32-$cc" "${flags[@]}" -c "$s" -o "$obj/$name/$t-$(basename "${s%.*}").o"; done
    done
}
link() { # NAME DEF LIBRARY...
    local name=$1 def=$2
    shift 2
    arm64ec-w64-mingw32-clang++ -marm64x -shared -static -o "$out/$name.dll" "$obj/$name"/*.o "$def" "$@"
}
d=drivers/sunxi_gpu/umd/opencl
halves sunxi_gpu_opencl clang++ -O2 -std=c++17 -I"$mesa/include" -I"$d" -- "$d"/{sunxi_gpu_opencl,opencl_program,opencl_mem,opencl_interop}.cpp
link sunxi_gpu_opencl "$d/sunxi_gpu_opencl.def"
d=drivers/sunxi_gpu/umd/d3d12
halves sunxi_gpu_d3d12 clang++ -std=c++17 -O2 -fms-extensions -fno-exceptions -fno-rtti -DUNICODE -D_UNICODE \
    -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D__out= -w -isystem "$wdk" -- "$d"/*.cpp
link sunxi_gpu_d3d12 "$d/sunxi_gpu_d3d12.def" -ladvapi32 -lgdi32 -lkernel32 -luuid
d=umd/sunxi_video_mft
p=external/mesa/src/gallium/frontends/d3d10umd
halves sunxi_video_mft clang -O2 -std=c11 -I"$p" -Idrivers/sunxi_cedar_ve -- "$p"/{sunxi_mjpeg_parse,sunxi_mpeg4_parse}.c
halves sunxi_video_mft clang++ -O2 -std=c++17 -fno-exceptions -fno-rtti -I"$p" -Idrivers/sunxi_cedar_ve -- \
    "$d"/{sunxi_video_mft,video_mft_decode,video_mft_output}.cpp
link sunxi_video_mft "$d/sunxi_video_mft.def" -ld3d11 -ldxgi -lmfplat -lmfuuid -luuid -lole32 -ladvapi32
halves sunxi_ve_encoder clang++ -O2 -std=c++17 -Wall -Wextra -Werror -Idrivers/sunxi_cedar_ve -- "$d"/{sunxi_ve_encoder,ve_encoder_slot}.cpp
link sunxi_ve_encoder "$d/sunxi_ve_encoder.def" -lmfplat -lmfuuid -ldxgi -ld3d11 -lcfgmgr32 -lstrmiids -lole32 -luuid -ladvapi32

for f in "$out"/*.dll; do
    llvm-strip --strip-unneeded "$f"
    # No grep -q: it ends early and pipefail then reports the broken pipe.
    [[ "$(llvm-readobj --file-headers "$f")" == *ARM64X* ]] || { echo "not ARM64X: $f" >&2; exit 1; }
done
ls -l "$out"

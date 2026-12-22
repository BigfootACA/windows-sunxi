#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Linux-hosted Windows ARM64 G1 build. Run each profile in its own directory.
set -euo pipefail
profile=${1:?usage: mesa-g1.sh zink|d3d10umd|d3d10umd-patched|sunxi-umd|lavapipe|pvr|sunxi-pvr}
case "$profile" in zink|d3d10umd|d3d10umd-patched|sunxi-umd|lavapipe|pvr|sunxi-pvr) ;; *) exit 2;; esac
root=$(cd "$(dirname "$0")/.." && pwd)
work=${G1_WORK:-$root/out/mesa-g1-repro}
mkdir -p "$work/$profile"
cd "$work/$profile"
# Mesa comes only from the external/mesa submodule (mesa-26.2.7 plus our
# commits): no tarballs, and no copies or worktrees of it anywhere else (user
# rule 2026-12-12). Each profile builds out of tree from the submodule
# checkout itself, into $work/$profile/build; nothing is written into the
# source (WDK headers go to $work/wdk-include and are passed with -I).
mesa="$root/external/mesa"
[[ -e "$mesa/.git" ]] || { echo "external/mesa missing: git submodule update --init external/mesa" >&2; exit 1; }
bash "$root/tools/apply-patches.sh"
echo "mesa source: external/mesa $(git -C "$mesa" describe --tags --always) ($(git -C "$mesa" rev-parse HEAD)) on $(git -C "$mesa" branch --show-current)"
tc=llvm-mingw-20261202-ucrt-ubuntu-22.04-x86_64
fetch() {
    if [[ ! -f "$2" ]]; then curl --fail --location --retry 2 -o "$2.part" "$1"; mv "$2.part" "$2"; fi
    echo "$3  $2" | sha256sum -c -
}
fetch "https://github.com/mstorsjo/llvm-mingw/releases/download/20261202/$tc.tar.xz" "$tc.tar.xz" a6e2251b0e80035795726afe6b8f5be7c095826ff28434188ce18c4b82f0802b
if [[ ! -d "$tc" ]]; then tar xf "$tc.tar.xz"; fi
if [[ ! -d venv ]]; then uv venv --python 3.12 venv; fi
uv pip install --python venv/bin/python meson==1.12.1 Mako==1.3.10 MarkupSafe==3.0.3 packaging==25.0 PyYAML==6.0.3
export PATH="$PWD/venv/bin:$PWD/$tc/bin:$PATH"
cat > arm64.ini <<'CROSS'
[binaries]
c = 'aarch64-w64-mingw32-clang'
cpp = 'aarch64-w64-mingw32-clang++'
ar = 'llvm-ar'
strip = 'llvm-strip'
windres = 'aarch64-w64-mingw32-windres'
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
opts=(-Dplatforms=windows -Dllvm=disabled -Dvulkan-drivers=)
targets=()
case "$profile" in
zink) opts+=(-Dgallium-drivers=zink); targets=(src/gallium/targets/wgl/libgallium_wgl.dll src/gallium/targets/libgl-gdi/opengl32.dll);;
d3d10umd*|sunxi-umd)
    : "${WDK_INCLUDE:?provide authorized local Windows Kits 10 Include/10.0.28000.0 directory}"
    wdk="$work/wdk-include"
    mkdir -p "$wdk"
    for f in um/d3d10umddi.h um/d3dumddi.h um/dxgiddi.h um/dxmini.h um/d3d11TokenizedProgramFormat.hpp shared/d3dkmddi.h shared/d3dkmdt.h shared/d3dkmthk.h shared/d3dukmdt.h km/wmidata.h; do s="$WDK_INCLUDE/$f"; [[ -f $s ]] || s="$WDK_INCLUDE/${f##*/}"; cp "$s" "$wdk/" || exit 1; done
    opts+=("-Dc_args=-I$wdk" "-Dcpp_args=-I$wdk")
    if [[ "$profile" == sunxi-umd ]]; then
        # The UMD of sunxi_gpu: the PowerVR native Gallium driver under the
        # D3D10/11 frontend. Its shaders need the host-built mesa_clc,
        # vtn_bindgen2, uscgen and pdsc on PATH (-Dmesa-clc=system), and the
        # DXBC -> SPIR-V -> NIR path builds dxbc-spirv from the
        # external/dxbc-spirv submodule.
        dxbc_spirv="$root/external/dxbc-spirv"
        [[ -f "$dxbc_spirv/dxbc/dxbc_converter.cpp" ]] || { echo "external/dxbc-spirv missing: git submodule update --init --recursive external/dxbc-spirv" >&2; exit 1; }
        opts+=(-Dgallium-drivers=softpipe,zink,powervr -Dgallium-d3d10umd=true -Dgallium-d3d10-dll-name=sunxi_gpu_umd
               -Dmesa-clc=system -Dprecomp-compiler=system -Dd3d10umd-dxbc-spirv="$dxbc_spirv"
               -Dgallium-wgl-dll-name=sunxi_gpu_wgl)
        # sunxi_gpu_wgl.dll: the OpenGL ICD (WGL) on the same PowerVR Gallium driver.
        targets=(src/gallium/targets/d3d10umd/sunxi_gpu_umd.dll src/gallium/targets/wgl/sunxi_gpu_wgl.dll)
    else
        opts+=(-Dgallium-drivers=softpipe -Dgallium-d3d10umd=true)
        targets=(src/gallium/targets/d3d10umd/libgallium_d3d10.dll)
    fi;;
lavapipe) opts=(-Dplatforms=windows -Dgallium-drivers= -Dvulkan-drivers=swrast -Dllvm=enabled);;
pvr) opts=(-Dplatforms=windows -Dgallium-drivers= -Dvulkan-drivers=imagination);;
sunxi-pvr)
    opts=(-Dplatforms=windows -Dgallium-drivers= -Dvulkan-drivers=imagination -Dmesa-clc=system -Dprecomp-compiler=system -Dllvm=disabled)
    targets=(src/imagination/vulkan/vulkan_powervr_mesa.dll);;
esac
cross=(--cross-file arm64.ini)
# An additional target-aware cross file may override LLVM/pkg-config for actual target libraries.
if [[ -n "${G1_TARGET_CROSS:-}" ]]; then cross+=(--cross-file "$G1_TARGET_CROSS"); fi
reconf=(); [[ -f build/build.ninja ]] && reconf=(--reconfigure)
# G1_MESON_EXTRA: more meson options, e.g. -Db_ndebug=false for a build with asserts and NIR validation.
meson setup "${reconf[@]}" build "$mesa" "${cross[@]}" --wrap-mode=nofallback --buildtype release -Dshader-cache=disabled -Dzlib=disabled -Dzstd=disabled -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled "${opts[@]}" ${G1_MESON_EXTRA:-} 2>&1 | tee configure.log
ninja -j"${G1_JOBS:-12}" -C build "${targets[@]}" 2>&1 | tee build.log
for f in "${targets[@]}"; do file "build/$f"; sha256sum "build/$f"; done

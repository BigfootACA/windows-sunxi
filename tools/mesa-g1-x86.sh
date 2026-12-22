#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Linux-hosted Windows 32-bit x86 (WOW64) UMD build for sunxi_gpu.
# Builds out-of-tree from external/mesa + external/dxbc-spirv + external/dxil-spirv
# into $root/out/{mesa-x86,mesa-vk-x86,umd-x86}:
#   - sunxi_gpu_umd_x86.dll       (D3D9 / D3D10 / D3D11 + DXVA + PowerVR Gallium + D12/OpenCL bridges)
#   - sunxi_gpu_wgl_x86.dll       (OpenGL 4.0 WGL ICD)
#   - vulkan_powervr_mesa_x86.dll (Vulkan 1.3/1.4 PowerVR ICD) + powervr_icd.i686.json
#   - sunxi_gpu_opencl_x86.dll    (OpenCL 3.0 / 1.2 CDM ICD)
#   - g1-wow64-test.exe           (32-bit x86 WOW64 end-to-end hardware test suite)
#
# Note: sunxi_gpu_d3d12_x86.dll is built on Windows with WDK MSBuild:
#   MSBuild drivers\sunxi_gpu\umd\d3d12\sunxi_gpu_d3d12.vcxproj /p:Configuration=Release /p:Platform=Win32
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
mesa="$root/external/mesa"
dxbc_spirv="$root/external/dxbc-spirv"
wdk="${WDK_INCLUDE:-$root/out/wdk-include}"
precomp_bin="${MESA_PRECOMP_BIN:-$root/out/mesa-precomp-cache/bin}"
llvm_mingw_bin="${LLVM_MINGW_BIN:-}"
jobs="${G1_JOBS:-12}"

[[ -e "$mesa/.git" ]] || { echo "external/mesa missing" >&2; exit 1; }
[[ -f "$dxbc_spirv/dxbc/dxbc_converter.cpp" ]] || { echo "external/dxbc-spirv missing" >&2; exit 1; }
[[ -d "$wdk" ]] || { echo "WDK include dir missing: $wdk" >&2; exit 1; }

bash "$root/tools/apply-patches.sh"

export PATH="$precomp_bin:${llvm_mingw_bin:+$llvm_mingw_bin:}$PATH"
command -v i686-w64-mingw32-clang >/dev/null 2>&1 || {
    echo "i686-w64-mingw32-clang not found (add llvm-mingw/bin to PATH or set LLVM_MINGW_BIN)" >&2
    exit 1
}

# Ensure DirectX-Headers shims exist for Vulkan Win32 WSI (MinGW already ships d3d12.h)
mkdir -p "$wdk/directx" "$wdk/dxguids"
[[ -f "$wdk/directx/d3d12.h" ]] || printf '#pragma once\n#include <d3d12.h>\n' > "$wdk/directx/d3d12.h"
[[ -f "$wdk/dxguids/dxguids.h" ]] || printf '#pragma once\n#include <initguid.h>\n' > "$wdk/dxguids/dxguids.h"

write_cross() {
    local cc_line="c = 'i686-w64-mingw32-clang'"
    local cxx_line="cpp = 'i686-w64-mingw32-clang++'"
    if [[ "${NO_CCACHE:-0}" != "1" ]] && command -v ccache >/dev/null 2>&1; then
        cc_line="c = ['ccache', 'i686-w64-mingw32-clang']"
        cxx_line="cpp = ['ccache', 'i686-w64-mingw32-clang++']"
    fi
    cat > "$1" <<CROSS
[binaries]
$cc_line
$cxx_line
ar = 'llvm-ar'
strip = 'llvm-strip'
windres = 'i686-w64-mingw32-windres'
pkg-config = '/usr/bin/false'
llvm-config = '/usr/bin/false'
[host_machine]
system = 'windows'
cpu_family = 'x86'
cpu = 'i686'
endian = 'little'
[properties]
needs_exe_wrapper = true
CROSS
}

out_dir="$root/out/umd-x86"
mkdir -p "$out_dir"

# 1. D3D9/10/11 + WGL (sunxi_gpu_umd_x86.dll + sunxi_gpu_wgl_x86.dll)
work_umd="$root/out/mesa-x86"
mkdir -p "$work_umd"
write_cross "$work_umd/i686.ini"
reconf=(); [[ -f "$work_umd/build/build.ninja" ]] && reconf=(--reconfigure)
meson setup "${reconf[@]}" "$work_umd/build" "$mesa" \
    --cross-file "$work_umd/i686.ini" \
    --wrap-mode=nofallback \
    --buildtype=release \
    -Dplatforms=windows -Dllvm=disabled -Dvulkan-drivers= \
    -Dshader-cache=disabled -Dzlib=disabled -Dzstd=disabled \
    -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
    -Dgallium-drivers=softpipe,zink,powervr \
    -Dgallium-d3d10umd=true \
    -Dgallium-d3d10-dll-name=sunxi_gpu_umd_x86 \
    -Dgallium-wgl-dll-name=sunxi_gpu_wgl_x86 \
    -Dmesa-clc=system -Dprecomp-compiler=system \
    -Dd3d10umd-dxbc-spirv="$dxbc_spirv" \
    "-Dc_args=-I$wdk" "-Dcpp_args=-I$wdk"
ninja -j"$jobs" -C "$work_umd/build" \
    src/gallium/targets/d3d10umd/sunxi_gpu_umd_x86.dll \
    src/gallium/targets/wgl/sunxi_gpu_wgl_x86.dll
cp "$work_umd/build/src/gallium/targets/d3d10umd/sunxi_gpu_umd_x86.dll" "$out_dir/"
cp "$work_umd/build/src/gallium/targets/wgl/sunxi_gpu_wgl_x86.dll" "$out_dir/"

# 2. Vulkan ICD (vulkan_powervr_mesa_x86.dll + powervr_icd.i686.json)
work_vk="$root/out/mesa-vk-x86"
mkdir -p "$work_vk"
write_cross "$work_vk/i686.ini"
reconf_vk=(); [[ -f "$work_vk/build/build.ninja" ]] && reconf_vk=(--reconfigure)
meson setup "${reconf_vk[@]}" "$work_vk/build" "$mesa" \
    --cross-file "$work_vk/i686.ini" \
    --wrap-mode=nofallback \
    --buildtype=release \
    -Dplatforms=windows -Dllvm=disabled -Dgallium-drivers= \
    -Dvulkan-drivers=imagination \
    -Dmesa-clc=system -Dprecomp-compiler=system \
    -Dshader-cache=disabled -Dzlib=disabled -Dzstd=disabled \
    -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
    "-Dc_args=-I$wdk" "-Dcpp_args=-I$wdk"
ninja -j"$jobs" -C "$work_vk/build" src/imagination/vulkan/vulkan_powervr_mesa.dll
cp "$work_vk/build/src/imagination/vulkan/vulkan_powervr_mesa.dll" "$out_dir/vulkan_powervr_mesa_x86.dll"
cat > "$out_dir/powervr_icd.i686.json" <<'JSON'
{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": ".\\vulkan_powervr_mesa_x86.dll",
        "api_version": "1.4.354",
        "library_arch": "32"
    }
}
JSON

# 3. OpenCL 3.0 / 1.2 ICD (sunxi_gpu_opencl_x86.dll)
ocl_dir="$root/drivers/sunxi_gpu/umd/opencl"
sed 's/^LIBRARY .*/LIBRARY sunxi_gpu_opencl_x86/' "$ocl_dir/sunxi_gpu_opencl.def" > "$out_dir/sunxi_gpu_opencl_x86.def"
i686-w64-mingw32-clang++ -shared -O2 -std=c++17 -static \
    -I"$mesa/include" -I"$ocl_dir" \
    "$ocl_dir/sunxi_gpu_opencl.cpp" \
    "$ocl_dir/opencl_program.cpp" \
    "$ocl_dir/opencl_mem.cpp" \
    "$ocl_dir/opencl_interop.cpp" \
    "$out_dir/sunxi_gpu_opencl_x86.def" \
    -Wl,--enable-stdcall-fixup -Wl,--kill-at \
    -o "$out_dir/sunxi_gpu_opencl_x86.dll"

# 4. 32-bit x86 WOW64 test suite (g1-wow64-test.exe)
i686-w64-mingw32-clang++ -O2 -std=c++17 -static \
    "$root/tests/gpu/g1-wow64-test.cpp" \
    -o "$out_dir/g1-wow64-test.exe" \
    -ld3d9 -ldxgi -ld3d11 -ld3d12 -lopengl32 -luser32 -lgdi32 -ladvapi32

for f in sunxi_gpu_umd_x86.dll sunxi_gpu_wgl_x86.dll vulkan_powervr_mesa_x86.dll sunxi_gpu_opencl_x86.dll; do
    llvm-strip --strip-unneeded "$out_dir/$f"
done

ls -lh "$out_dir"

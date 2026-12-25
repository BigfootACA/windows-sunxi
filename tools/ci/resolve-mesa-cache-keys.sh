#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Emit LLVM version, external/mesa SHA, and combined UMD input hash to GITHUB_OUTPUT.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"

llvm_ver=$(llvm-config --version)
mesa_sha=$(git -C external/mesa rev-parse HEAD)
dxbc_sha=$(git -C external/dxbc-spirv rev-parse HEAD)
dxil_sha=$(git -C external/dxil-spirv rev-parse HEAD)
wdk_sha=$(sha256sum out/wdk-include/* | sha256sum | awk '{print $1}')
local_sha=$(sha256sum \
    tools/apply-patches.sh \
    tools/mesa-g1-arm64.sh tools/mesa-g1-x86.sh tools/build-video-mft-x86.sh \
    tools/mesa-g1-arm64x.sh tools/link-arm64x.sh \
    tools/ci/build-video-mft.sh tools/ci/build-mesa-umd.sh \
    patches/*/*.patch \
    drivers/sunxi_gpu/umd/opencl/* \
    drivers/sunxi_gpu/umd/d3d12/*.{cpp,h,def} \
    drivers/sunxi_gpu/gpu/sunxi_gpu_uapi.h drivers/sunxi_gpu/gpu/sunxi_wddm_alloc_priv.h \
    umd/sunxi_video_mft/*.{cpp,h,def} \
    drivers/sunxi_cedar_ve/*.h \
    | sha256sum | awk '{print $1}')
umd_hash=$(printf '%s\n' \
    "$mesa_sha" "$dxbc_sha" "$dxil_sha" "$wdk_sha" "$local_sha" "${LLVM_MINGW_SHA256:-}" \
    | sha256sum | awk '{print $1}')

if [[ -n "${GITHUB_OUTPUT:-}" ]]; then
    {
        echo "llvm_ver=$llvm_ver"
        echo "mesa_sha=$mesa_sha"
        echo "umd_hash=$umd_hash"
    } >> "$GITHUB_OUTPUT"
fi

echo "Host LLVM=$llvm_ver, mesa=$mesa_sha, umd_hash=$umd_hash"

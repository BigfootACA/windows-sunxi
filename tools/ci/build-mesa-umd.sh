#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build Mesa graphics UMDs and Video MFT for a single target architecture (arm64 or x86).
# Usage: build-mesa-umd.sh <arm64|x86>
set -euo pipefail

arch="${1:?Usage: build-mesa-umd.sh <arm64|x86>}"
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"

export G1_JOBS="$(nproc)"
if [[ -n "${LLVM_MINGW_BIN:-}" ]]; then
    export PATH="$LLVM_MINGW_BIN:$PATH"
fi

if command -v ccache >/dev/null 2>&1; then
    ccache --zero-stats
fi

out_stage="out/ci-mesa-${arch}"
mkdir -p "$out_stage/umd" "$out_stage/tools" "$out_stage/licenses/mesa"

if [[ "$arch" == "arm64" ]]; then
    cp -f external/mesa/docs/license.rst "$out_stage/licenses/mesa/"
    cp -rf external/mesa/licenses/. "$out_stage/licenses/mesa/"
    cp -f external/dxbc-spirv/LICENSE "$out_stage/licenses/LICENSE.dxbc-spirv"
    cp -f external/dxil-spirv/LICENSE.MIT "$out_stage/licenses/LICENSE.dxil-spirv"
fi

case "$arch" in
    arm64)
        echo "::group::Build ARM64 Mesa UMDs"
        bash tools/mesa-g1-arm64.sh
        echo "::endgroup::"

        echo "::group::Build ARM64 Video MFT"
        bash tools/ci/build-video-mft.sh arm64
        echo "::endgroup::"

        # The released 64-bit libraries also serve emulated x64 processes.
        # This includes D3D12, which replaces the ARM64-only one of the WDK job.
        echo "::group::Build ARM64X UMDs (ARM64 + x64 processes)"
        bash tools/mesa-g1-arm64x.sh
        echo "::endgroup::"

        cp out/umd-arm64/powervr_icd.aarch64.json out/umd-arm64x/*.dll "$out_stage/umd/"
        ;;
    x86)
        echo "::group::Build WOW64 x86 Mesa UMDs"
        bash tools/mesa-g1-x86.sh
        echo "::endgroup::"

        echo "::group::Build WOW64 x86 Video MFT"
        bash tools/ci/build-video-mft.sh x86
        echo "::endgroup::"

        cp out/umd-x86/{sunxi_gpu_umd_x86.dll,sunxi_gpu_wgl_x86.dll,vulkan_powervr_mesa_x86.dll,powervr_icd.i686.json,sunxi_gpu_opencl_x86.dll} \
            out/video-mft-x86/sunxi_video_mft_x86.dll \
            "$out_stage/umd/"
        cp out/umd-x86/g1-wow64-test.exe \
            out/video-mft-x86/test-video-mft-x86.exe \
            out/video-mft-x86/g1-dxva-mf-x86.exe \
            "$out_stage/tools/"
        ;;
    *)
        echo "Unsupported arch: $arch (expected arm64 or x86)" >&2
        exit 2
        ;;
esac

if command -v ccache >/dev/null 2>&1; then
    ccache --show-stats
fi

ls -lh "$out_stage/umd/" "$out_stage/tools/" || true

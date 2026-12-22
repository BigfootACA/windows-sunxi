#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build Mesa host precomp tools (mesa_clc, vtn_bindgen2, pco_clc, pdsc_precomp).
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"

meson setup out/mesa-host-precomp external/mesa \
    --buildtype=release \
    --wrap-mode=nofallback \
    -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers=imagination \
    -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
    -Dllvm=enabled -Dshared-llvm=enabled \
    -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
    -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true \
    -Dshader-cache=disabled -Dzstd=disabled

ninja -j"$(nproc)" -C out/mesa-host-precomp \
    src/compiler/clc/mesa_clc \
    src/compiler/spirv/vtn_bindgen2 \
    src/imagination/pco/uscgen/pco_clc \
    src/imagination/pdsc/pdsc_precomp

mkdir -p out/mesa-precomp-cache/bin
cp out/mesa-host-precomp/src/compiler/clc/mesa_clc \
    out/mesa-host-precomp/src/compiler/spirv/vtn_bindgen2 \
    out/mesa-host-precomp/src/imagination/pco/uscgen/pco_clc \
    out/mesa-host-precomp/src/imagination/pdsc/pdsc_precomp \
    out/mesa-precomp-cache/bin/

ls -lh out/mesa-precomp-cache/bin/

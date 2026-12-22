#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# All dependencies and optional model fixtures must already be local.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/sunxi-vip-test.XXXXXXXX")
trap 'rm -rf -- "$build"' EXIT
cc=${CC:-cc}
cxx=${CXX:-c++}
python=${PYTHON:-python3}
export PYTHONDONTWRITEBYTECODE=1
export PYTHONOPTIMIZE=0
options=(-std=c11 -Wall -Wextra -Wconversion -Werror -DSUNXI_NPU_EP_STATIC)
san=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all)
if [[ $# -gt 1 ]]; then echo "Usage: $0 [directory-with-model-and-dog.npy]" >&2; exit 2; fi
args=()
if [[ $# == 1 ]]; then args+=(--mobile "$(realpath "$1")"); fi
cd "$root"
check_c() {
    local name=$1
    shift
    "$cc" "${options[@]}" "${san[@]}" "$@" -o "$build/$name"
    "$build/$name"
}
check_c hw npu_hw.c test_npu_hw.c
check_c power npu_hw.c vip_v83.c tests/test_power.c
check_c core npu_core.c test_npu_core.c
check_c ep winml_ep/npu_ep_core.c winml_ep/test_npu_ep_core.c
check_c v83 npu_hw.c vip_v83.c test_vip_v83.c
check_c coefficients npu_hw.c vip_v83.c tests/test_coefficients.c
check_c batch npu_hw.c vip_v83.c tests/test_tile_batch.c
check_c compact tests/test_compact.c
check_c nbg_output npu_hw.c vip_v83.c vip_nbg.c tests/test_nbg_output.c
for src in winml_ep/npu_ep_core.c vip_nbg.c tests/graph_mock.c; do
    "$cc" "${options[@]}" "${san[@]}" -c "$src" -o "$build/$(basename "$src").o"
done
"$cxx" -std=c++17 -Wall -Wextra -Werror "${san[@]}" -DSUNXI_NPU_EP_STATIC tests/test_nbg_graph.cpp \
    "$build/npu_ep_core.c.o" "$build/vip_nbg.c.o" "$build/graph_mock.c.o" -o "$build/graph"
"$build/graph"
"$cc" "${options[@]}" -O2 -shared -fPIC winml_ep/npu_ep_core.c -lm -o "$build/graph_meta.so"
"$python" -B tests/test_nbg_cli.py "$build/graph_meta.so"
check_c gpu_layout tests/test_gpuva_layout.c
"$cxx" -std=c++17 -pthread -Wall -Wextra -Werror "${san[@]}" -DSUNXI_NPU_EP_STATIC \
    tests/test_discovery.cpp -o "$build/discovery"
"$build/discovery"
"$python" -B tests/test_discovery.py
for src in vip_v83 npu_hw; do
    "$cc" "${options[@]}" "${san[@]}" -c "$src.c" -o "$build/$src.o"
done
"$cxx" -std=c++17 -Wall -Wextra -Werror "${san[@]}" -DSUNXI_NPU_EP_STATIC \
    -DVIP_OFFLINE_TEST -Itests/dml_mock tests/test_gpuva.cpp \
    "$build/vip_v83.o" "$build/npu_hw.o" "$build/vip_nbg.c.o" "$build/graph_mock.c.o" \
    -o "$build/test_gpuva"
"$build/test_gpuva"
if [[ -n ${VIP_NBG_FIXTURES:-} ]]; then
    "$cc" "${options[@]}" "${san[@]}" vip_nbg.c test_nbg.c -o "$build/nbg"
    shopt -s nullglob
    inputs=("$VIP_NBG_FIXTURES"/*.nb "$VIP_NBG_FIXTURES"/*.nbg)
    if [[ ${#inputs[@]} == 0 ]]; then echo "No NBG fixtures found" >&2; exit 2; fi
    for f in "${inputs[@]}"; do
        "$build/nbg" "$f"
        "$python" -B winml_ep/run_nbg.py "$build/graph_meta.so" "$f" --inspect
    done
fi

if [[ -n ${VIP_NBG_REFERENCE:-} ]]; then
    OPENBLAS_NUM_THREADS=1 "$python" -B tests/nbg_reference.py "$VIP_NBG_REFERENCE" \
        --cross-check --save "$build/ref"
    "$python" -B tests/check_shuffle.py "$VIP_NBG_REFERENCE/shuffle3.nb" \
        "$VIP_NBG_REFERENCE/shuffle3.dat" "$build/ref"
fi

build_offline_ep() {
    local src=$1 name=$2
    local graph_objects=()
    if [[ $name == current ]]; then
        "$cc" "${options[@]}" -O3 -fPIC -c vip_nbg.c -o "$build/graph_vip.o"
        "$cc" "${options[@]}" -O3 -fPIC -c tests/graph_mock.c -o "$build/graph_mock.o"
        graph_objects=("$build/graph_vip.o" "$build/graph_mock.o")
    fi
    "$cc" "${options[@]}" -O3 -fPIC -c "$src/vip_v83.c" -o "$build/vip.o"
    "$cc" "${options[@]}" -O3 -fPIC -c "$src/npu_hw.c" -o "$build/hw.o"
    "$cxx" -std=c++17 -O3 -fPIC -Wall -Wextra -Werror -DSUNXI_NPU_EP_STATIC \
        -DVIP_OFFLINE_TEST -shared -Wl,-z,defs "$src/tests/offline_provider.cpp" \
        "$build/vip.o" "$build/hw.o" "${graph_objects[@]}" -o "$build/$name.so"
}
if [[ -n ${VIP_BASELINE:-} ]]; then
    # Compile the identical test device against an unmodified r7s driver.
    mkdir -p "$build/previous/tests"
    cp -r "$VIP_BASELINE"/winml_ep "$VIP_BASELINE"/*.h "$VIP_BASELINE"/*.c "$build/previous/"
    cp tests/offline_provider.cpp tests/decode_v83.h "$build/previous/tests/"
    build_offline_ep "$build/previous" previous
    echo "Baseline with the original single-tile planner"
    "$python" -B tests/offline_suite.py "$build/previous.so" --single --baseline "${args[@]}"
fi
build_offline_ep "$root" current
context_args=()
if [[ -n ${VIP_NBG_FIXTURES:-} ]]; then context_args+=(--fixtures "$VIP_NBG_FIXTURES"); fi
"$python" -B tests/test_epcontext.py "$build/current.so" "${context_args[@]}"
"$python" -B tests/test_graph_lifetime.py "$build/current.so"
"$python" -B tests/offline_suite.py "$build/current.so" --single "${args[@]}"
"$python" -B tests/offline_suite.py "$build/current.so" "${args[@]}"
"$python" -B tests/offline_suite.py "$build/current.so" --compact "${args[@]}"

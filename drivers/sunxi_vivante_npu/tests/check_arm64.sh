#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Code generation and ABI checks only. No Windows libraries, WDK or hardware.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(mktemp -d "${TMPDIR:-/tmp}/sunxi-vip-arm64.XXXXXXXX")
trap 'rm -rf -- "$build"' EXIT
flags=(--target=aarch64-pc-windows-msvc -ffreestanding -Wall -Wextra -Wconversion -Werror
       -I"$build" -I. -DSUNXI_NPU_EP_STATIC -O2)
# Declare the four CRT operations referenced by the portable sources.
cat >"$build/string.h" <<'EOF'
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
int strcmp(const char *, const char *);
#ifdef __cplusplus
}
#endif
EOF
cat >"$build/assert.h" <<'EOF'
#pragma once
void vip_host_assert_failed(void);
#define assert(x) ((x) ? (void)0 : vip_host_assert_failed())
EOF
cat >"$build/stdlib.h" <<'EOF'
#pragma once
#include <stddef.h>
void *malloc(size_t);
void free(void *);
EOF
cat >"$build/capture.c" <<'EOF'
#include "sunxi_npu_compact.h"
_Static_assert(sizeof(SUNXI_NPU_ESCAPE_GRAPH) == 56, "graph prefix");
_Static_assert(sizeof(SUNXI_NPU_ESCAPE_REUSE) == 80, "reusable graph header");
_Static_assert(offsetof(SUNXI_NPU_ESCAPE_REUSE, RequestId) == 56, "graph request id");
_Static_assert(offsetof(SUNXI_NPU_ESCAPE_REUSE, Generation) == 64, "graph generation");
_Static_assert(sizeof(SUNXI_NPU_ESCAPE_WIDE) == 4448, "v4 wide size");
_Static_assert(sizeof(SUNXI_NPU_ESCAPE_BATCH) == 25088, "fixed batch size");
_Static_assert(sizeof(SUNXI_NPU_COMPACT) == 72, "compact prefix size");
_Static_assert(offsetof(SUNXI_NPU_COMPACT, RequestId) == 64, "compact request id");
_Static_assert(offsetof(SUNXI_COMPACT_PACKET, Data) == 72, "compact payload");
int Capture(SUNXI_NPU_ESCAPE_HEADER *p, uint32_t size, SUNXI_NPU_ESCAPE_BATCH *job)
{
    return p->Op == SunxiNpuEscCompactTiles ?
        SunxiCompactDecode((SUNXI_NPU_COMPACT *)p, size, job) : SunxiFixedCapture(p, size, job);
}
int Publish(SUNXI_NPU_ESCAPE_HEADER *p, uint32_t size, SUNXI_NPU_ESCAPE_BATCH *job)
{
    return p->Op == SunxiNpuEscCompactTiles ?
        SunxiCompactComplete((SUNXI_NPU_COMPACT *)p, size, job) : SunxiFixedPublish(p, size, job);
}
EOF
cat >"$build/gpuva.c" <<'EOF'
#include <string.h>
#include "vip_v83.h"
#include "sunxi_npu_gpuva.h"
_Static_assert(sizeof(SUNXI_QCONV_CREATE) == 32, "metacommand creation size");
_Static_assert(sizeof(SUNXI_QCONV_EXECUTE) == 32, "metacommand execution size");
_Static_assert(sizeof(SUNXI_NPU_CMD_PACKET) == 72, "v4 packet size");
_Static_assert(sizeof(NPU_VA_OUTPUT) + sizeof(SUNXI_NPU_ESCAPE_WIDE) <=
               sizeof(SUNXI_NPU_ESCAPE_BATCH), "GPUVA reuses the tile scratch space");
typedef struct NPU_CONTEXT_OBJ NPU_CONTEXT_OBJ;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN;
typedef uint64_t UINT64;
typedef size_t SIZE_T;
typedef int32_t NTSTATUS;
#define PAGE_SIZE 4096u
#define FALSE 0
#define TRUE 1
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER (-1)
#define STATUS_DEVICE_DATA_ERROR (-2)
#define RtlCopyMemory memcpy
#define min(x,y) ((x) < (y) ? (x) : (y))
PUCHAR NpuVaPage(NPU_CONTEXT_OBJ *, UINT64, SIZE_T, BOOLEAN);
#include "sunxi_npu_gpuva_io.inl"
int Copy(NPU_CONTEXT_OBJ *ctx, SUNXI_NPU_CMD_PACKET *p, NPU_VA_COPY *copy)
{
    return NpuCaptureVaCopy(ctx,p,copy);
}
int Prepare(NPU_CONTEXT_OBJ *ctx, SUNXI_NPU_CMD_PACKET *p, SUNXI_NPU_ESCAPE_WIDE *j, NPU_VA_OUTPUT *d)
{
    return NpuPrepareVaJob(ctx,p,j,d);
}
int Publish(const NPU_VA_OUTPUT *d, const SUNXI_NPU_ESCAPE_WIDE *job)
{
    return NpuPublishVaJob(d,job);
}
EOF
cat >"$build/queue.cpp" <<'EOF'
#include "sunxi_npu_gpuva.h"
using HRESULT = long;
#define S_OK 0
#define E_INVALIDARG (-1)
#define DXGI_ERROR_DEVICE_REMOVED (-2)
#define E_OUTOFMEMORY (-3)
#define SUCCEEDED(x) ((x) >= 0)
#define FAILED(x) ((x) < 0)
#include "umd12/gpu_convolution.inl"
#include "umd12/ordered_queue.h"
HRESULT Submit(const SUNXI_NPU_CMD_PACKET &cmd);
HRESULT Dispatch(const SUNXI_QCONV_CREATE &op, const SUNXI_QCONV_EXECUTE &exec)
{
    return RunGpuConvolution(op, exec, Submit);
}
HRESULT Copy(uint64_t dst, uint64_t src, uint64_t length)
{
    return RunGpuCopy(dst,src,length,Submit);
}
struct Storage { void *CpuBase; uint64_t GpuVa; };
HRESULT Grow(PacketPage<Storage> **);
HRESULT AllocatePacket(PacketPage<Storage> *page, uint64_t sent, uint64_t done, void **cpu, uint64_t *va)
{
    return AcquirePacket(page,sent,done,Grow,cpu,va);
}
EOF
cat >"$build/transport.cpp" <<'EOF'
#include "winml_ep/sunxi_npu_ep.h"
struct _SUNXI_NPU_EP_HANDLE {
    SUNXI_NPU_ADAPTER_PRIVATE_DATA Priv;
};
uint64_t NextTileRequestId(SUNXI_NPU_EP_HANDLE);
long InvokeEscape(SUNXI_NPU_EP_HANDLE, void *, unsigned);
#include "winml_ep/tile_transport.inl"
EOF
clang --version | head -1
for src in npu_core.c npu_hw.c vip_nbg.c vip_v83.c tests/graph_mock.c "$build/capture.c" "$build/transport.cpp" "$build/gpuva.c" "$build/queue.cpp"; do
    output="$build/$(basename "$src").obj"
    standard=c11
    if [[ $src == *.cpp ]]; then standard=c++17; fi
    clang "${flags[@]}" -std="$standard" -c "$src" -o "$output"
    llvm-readobj --file-headers "$output" | grep -q 'IMAGE_FILE_MACHINE_ARM64'
    echo "PASS ARM64 Windows COFF $(basename "$src")"
done
echo "PASS Shared packet layout. Compile only, no linking or WDK validation."

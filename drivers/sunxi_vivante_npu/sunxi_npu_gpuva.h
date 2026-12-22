/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stddef.h>
#include "sunxi_npu_mcdm_uapi.h"

// One recorded 3x3, stride-one, unpadded convolution. The queue submits
// individual output rectangles. Every VA is translated by the KMD.
#define SUNXI_GPU_MAX_DIM 4096u
#define SUNXI_GPU_MAX_CHANNELS 1536u
#define SUNXI_GPU_MAX_BATCH 64u
#define SUNXI_GPU_MAX_BYTES (64u << 20)

typedef struct _SUNXI_GPU_PLAN {
    uint32_t Width, Height, Depth, Outputs, Groups, Images;
    uint32_t Scale, Zeros, StepX, StepY, Across, Down, Commands;
    uint32_t Bytes[4]; // input, filter, bias, output
} SUNXI_GPU_PLAN;

static inline int SunxiGpuPlan(const SUNXI_QCONV_CREATE *op, SUNXI_GPU_PLAN *plan)
{
    if (!op || !plan || op->Width < 3 || op->Width > SUNXI_GPU_MAX_DIM ||
        op->Height < 3 || op->Height > SUNXI_GPU_MAX_DIM ||
        op->ScaleBits < 0x00800000u || op->ScaleBits >= 0x7f800000u ||
        (op->ZeroPoints >> 60) || ((op->ZeroPoints >> 8) & 255u) != 128u) return 0;
    SUNXI_GPU_PLAN p;
    p.Width = (uint32_t)op->Width;
    p.Height = (uint32_t)op->Height;
    p.Scale = (uint32_t)op->ScaleBits;
    p.Zeros = (uint32_t)op->ZeroPoints & 0xffffffu;
    p.Depth = 1u + (uint32_t)((op->ZeroPoints >> 24) & 255u);
    p.Outputs = 1u + (uint32_t)((op->ZeroPoints >> 32) & 2047u);
    p.Groups = 1u + (uint32_t)((op->ZeroPoints >> 43) & 2047u);
    p.Images = 1u + (uint32_t)(op->ZeroPoints >> 54);
    if (p.Depth > SUNXI_WIDE_CHANNELS || p.Outputs > SUNXI_GPU_MAX_CHANNELS ||
        p.Depth * p.Groups > SUNXI_GPU_MAX_CHANNELS || p.Images > SUNXI_GPU_MAX_BATCH ||
        p.Outputs % p.Groups) return 0;

    const uint64_t inBytes = (uint64_t)p.Width * p.Height * p.Depth * p.Groups * p.Images;
    const uint64_t outBytes = (uint64_t)(p.Width - 2u) * (p.Height - 2u) * p.Outputs * p.Images;
    if (inBytes > SUNXI_GPU_MAX_BYTES || outBytes > SUNXI_GPU_MAX_BYTES) return 0;
    p.Bytes[0] = (uint32_t)inBytes;
    p.Bytes[1] = 9u * p.Depth * p.Outputs;
    p.Bytes[2] = 4u * p.Outputs;
    p.Bytes[3] = (uint32_t)outBytes;
    p.StepX = p.StepY = p.Across = p.Down = p.Commands = 0;

    // Minimize the number of packets, preferring a wider tile on ties.
    const uint32_t budget = SUNXI_QCONV_MAX_INPUT / p.Depth;
    for (uint32_t w = 3; w <= SUNXI_QCONV_MAX_SIDE && w <= p.Width; ++w) {
        uint32_t h = budget / w;
        if (h < 3) break;
        if (h > SUNXI_QCONV_MAX_SIDE) h = SUNXI_QCONV_MAX_SIDE;
        if (h > p.Height) h = p.Height;
        const uint32_t across = (p.Width - 2u + w - 3u) / (w - 2u);
        const uint32_t down = (p.Height - 2u + h - 3u) / (h - 2u);
        if (!p.Commands || across * down <= p.Commands) {
            p.StepX = w - 2u;
            p.StepY = h - 2u;
            p.Across = across;
            p.Down = down;
            p.Commands = across * down;
        }
    }
    if (!p.Commands) return 0;
    p.Commands *= p.Images * p.Outputs; // bounded by the output byte count
    *plan = p;
    return 1;
}

static inline int SunxiGpuNeedsPitch(const SUNXI_GPU_PLAN *p)
{
    return p->Depth > SUNXI_QCONV_MAX_CHANNELS || p->Across != 1 || p->Down != 1;
}

static inline int SunxiGpuRange(uint64_t base, uint64_t bytes)
{
    return base && base < 0x100000000ULL && bytes && bytes <= 0x100000000ULL - base;
}

// GPU inputs live across several submissions. Reject any output view
// that could overwrite an input needed by a later tile, image or group.
static inline int SunxiGpuBindings(const SUNXI_GPU_PLAN *p, const SUNXI_QCONV_EXECUTE *v)
{
    if (!p || !v || !SunxiGpuRange(v->Output, p->Bytes[3])) return 0;
    const uint64_t src[3] = {v->Input, v->Filter, v->Bias};
    for (uint32_t i = 0; i < 3; ++i) {
        if (i == 2 && !src[i]) continue;
        if (!SunxiGpuRange(src[i], p->Bytes[i]) ||
            (src[i] < v->Output + p->Bytes[3] && v->Output < src[i] + p->Bytes[i])) return 0;
    }
    return 1;
}

// Call only with an immutable validated plan and bindings. Tile origins
// need byte alignment, even when the original binding was DWORD aligned.
static inline int SunxiGpuPacket(const SUNXI_GPU_PLAN *p, const SUNXI_QCONV_EXECUTE *v,
                                 uint32_t index, SUNXI_NPU_CMD_PACKET *cmd)
{
    if (!p || !v || !cmd || index >= p->Commands) return 0;
    const uint32_t x = index % p->Across * p->StepX;
    index /= p->Across;
    const uint32_t y = index % p->Down * p->StepY;
    const uint32_t plane = index / p->Down;
    const uint32_t channel = plane % p->Outputs;
    const uint32_t group = plane / (p->Outputs / p->Groups);
    cmd->Magic = SUNXI_NPU_CMD_MAGIC;
    cmd->Op = SunxiNpuCmdDmlConv;
    cmd->CmdDwords = 0;
    cmd->Flags = SunxiGpuNeedsPitch(p) ? (p->Height << 16) | p->Width : 0;
    cmd->InputGpuVa = v->Input + (group * p->Depth * p->Height + y) * p->Width + x;
    cmd->WeightGpuVa = v->Filter + 9u * p->Depth * channel;
    cmd->AuxGpuVa = v->Bias ? v->Bias + 4u * channel : 0;
    cmd->OutputGpuVa = v->Output + (plane * (p->Height - 2u) + y) * (p->Width - 2u) + x;
    cmd->DimN = 1;
    cmd->DimC = p->Depth;
    cmd->DimW = p->Width - x;
    cmd->DimH = p->Height - y;
    if (cmd->DimW > p->StepX + 2u) cmd->DimW = p->StepX + 2u;
    if (cmd->DimH > p->StepY + 2u) cmd->DimH = p->StepY + 2u;
    cmd->Param0 = p->Scale;
    cmd->Param1 = p->Zeros;
    return 1;
}

// The kernel validates the captured command independently of the UMD.
// No client-supplied byte length is used for a copy into the private tile.
typedef struct _SUNXI_GPU_LAYOUT {
    uint32_t InputPitch, PlaneBytes, OutputPitch;
} SUNXI_GPU_LAYOUT;

static inline int SunxiGpuLayout(const SUNXI_NPU_CMD_PACKET *cmd, SUNXI_GPU_LAYOUT *out)
{
    if (!cmd || !out || cmd->Magic != SUNXI_NPU_CMD_MAGIC || cmd->Op != SunxiNpuCmdDmlConv ||
        cmd->CmdDwords || cmd->DimN != 1 || (cmd->Param1 & 0xff000000u) ||
        !SunxiTileLimit(cmd->DimW, cmd->DimH, cmd->DimC) ||
        (!cmd->Flags && cmd->DimC > SUNXI_QCONV_MAX_CHANNELS)) return 0;
    const uint32_t w = cmd->Flags ? cmd->Flags & 0xffffu : cmd->DimW;
    const uint32_t h = cmd->Flags ? cmd->Flags >> 16 : cmd->DimH;
    if (w < cmd->DimW || h < cmd->DimH || w > SUNXI_GPU_MAX_DIM || h > SUNXI_GPU_MAX_DIM ||
        (uint64_t)w * h * cmd->DimC > SUNXI_GPU_MAX_BYTES) return 0;
    const uint32_t input = (cmd->DimC - 1u) * w * h + (cmd->DimH - 1u) * w + cmd->DimW;
    const uint32_t output = (cmd->DimH - 3u) * (w - 2u) + cmd->DimW - 2u;
    if (!SunxiGpuRange(cmd->InputGpuVa, input) || !SunxiGpuRange(cmd->OutputGpuVa, output) ||
        !SunxiGpuRange(cmd->WeightGpuVa, cmd->DimC * 9u) ||
        (cmd->AuxGpuVa && !SunxiGpuRange(cmd->AuxGpuVa, 4u))) return 0;
    out->InputPitch = w;
    out->PlaneBytes = w * h;
    out->OutputPitch = w - 2u;
    return 1;
}

// Private CPU scratch. A row or a contiguous tile may cross a page.
typedef struct _NPU_SPAN {
    uint8_t *First;
    uint8_t *Second;
    size_t Head;
    size_t Size;
} NPU_SPAN;

typedef struct _NPU_VA_OUTPUT {
    NPU_SPAN Rows[SUNXI_QCONV_MAX_SIDE - 2u];
    uint32_t Count, Bytes;
} NPU_VA_OUTPUT;

// Copies travel through the same virtual context as compute. Capture a
// page at most per packet. No CPU or physical pointer crosses the ABI.
#define SUNXI_GPU_COPY_BYTES 4096u
static inline int SunxiGpuCopyRange(uint64_t dst, uint64_t src, uint64_t bytes)
{
    return SunxiGpuRange(dst, bytes) && SunxiGpuRange(src, bytes) &&
           (src + bytes <= dst || dst + bytes <= src);
}

static inline int SunxiGpuValidCopy(const SUNXI_NPU_CMD_PACKET *p)
{
    return p && p->Magic == SUNXI_NPU_CMD_MAGIC && p->Op == SunxiNpuCmdCopyBuffer &&
           !p->CmdDwords && !p->Flags && !p->WeightGpuVa && !p->AuxGpuVa &&
           !p->DimN && !p->DimC && !p->DimH && !p->Param0 && !p->Param1 &&
           p->DimW <= SUNXI_GPU_COPY_BYTES &&
           SunxiGpuCopyRange(p->OutputGpuVa, p->InputGpuVa, p->DimW);
}

// Fill packets have no source address. At most one page worth of a
// little-endian pattern is written per job, even across a VA boundary.
static inline int SunxiGpuFillPeriod(uint32_t n)
{
    return n == 1 || n == 2 || n == 4 || n == 8 || n == 12 || n == 16;
}

static inline int SunxiGpuValidFill(const SUNXI_NPU_CMD_PACKET *p)
{
    return p && p->Magic == SUNXI_NPU_CMD_MAGIC && p->Op == SunxiNpuCmdFillBuffer &&
           !p->CmdDwords && !p->Flags && !p->InputGpuVa && !p->WeightGpuVa && !p->AuxGpuVa &&
           SunxiGpuFillPeriod(p->Param1) && p->DimW <= SUNXI_GPU_COPY_BYTES &&
           SunxiGpuRange(p->OutputGpuVa,p->DimW) && p->DimW % p->Param1 == 0 &&
           (p->Param1 > 1 || p->DimN <= 255u) && (p->Param1 > 2 || p->DimN <= 65535u) &&
           (p->Param1 > 4 || !p->DimC) && (p->Param1 > 8 || !p->DimH) && (p->Param1 > 12 || !p->Param0);
}

typedef struct _NPU_VA_COPY {
    NPU_SPAN Dest;
    uint8_t Data[SUNXI_GPU_COPY_BYTES];
} NPU_VA_COPY;

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stddef.h>
#include <string.h>
#include "npu_hw.h"

/* Little-endian VPMN fixed header and table directory. Format references:
 * VeriSilicon TIM-VX gc_vip_nbg_format.h and nbg_parser.c.
 * The v3 operator and relocation records used on A733 are larger than
 * the old public structures. Never overlay compiler-native structs. */
#define VIP_NBG_MAGIC   0x4e4d5056u
#define VIP_NBG_SMALL_BLOB (2u << 20)
#define VIP_NBG_MAX_BLOB (6u << 20)
// The extended aperture is independent of the 4 MiB small-model arena.
// Two second-level tables live in their own 32 KiB DMA allocation.
#define VIP_LARGE_VA        0x02000000u
#define VIP_LARGE_CODE      0x00008000u
#define VIP_LARGE_INPUT     0x00600000u
#define VIP_LARGE_OUTPUT    0x00800000u
#define VIP_LARGE_POOL      0x01100000u
#define VIP_LARGE_TENSORS   0x01900000u
#define VIP_LARGE_TABLES    0x01980000u
#define VIP_LARGE_TABLE_BYTES 0x00008000u
#define VIP_LARGE_BLOCK_BYTES 0x00080000u
#define VIP_LARGE_MIN_BLOCK   0x00010000u
#define VIP_LARGE_MAX_BLOCKS  (VIP_LARGE_TABLES / VIP_LARGE_MIN_BLOCK)

typedef struct VIP_LARGE_BLOCK {
    uint8_t *Cpu;
    uint64_t Bus;
} VIP_LARGE_BLOCK;

typedef struct VIP_LARGE_MAP {
    VIP_LARGE_BLOCK Tables;
    uint32_t BlockBytes;
    uint32_t Count;
    VIP_LARGE_BLOCK Blocks[VIP_LARGE_MAX_BLOCKS];
} VIP_LARGE_MAP;

static inline bool VipLargeLayout(const VIP_LARGE_MAP *map)
{
    return map && (map->BlockBytes == VIP_LARGE_BLOCK_BYTES ||
                   map->BlockBytes == VIP_LARGE_MIN_BLOCK) &&
           map->Count == VIP_LARGE_TABLES / map->BlockBytes;
}
#define VIP_LARGE_IN_MAX    (VIP_LARGE_OUTPUT - VIP_LARGE_INPUT)
#define VIP_LARGE_OUT_MAX   (VIP_LARGE_POOL - VIP_LARGE_OUTPUT)
#define VIP_NBG_GRAPH_VA 0x01100000u
#define VIP_NBG_GRAPH_BYTES 0x00400000u
#define VIP_NBG_TENSORS 0x00380000u
#define VIP_NBG_DESC    0x00010000u
#define VIP_NBG_COEFF   0x00030000u
#define VIP_NBG_INPUT   0x00130000u
#define VIP_NBG_OUTPUT  0x00170000u
#define VIP_NBG_POOL    0x00200000u
#define VIP_NBG_IO_MAX  0x00040000u
#define VIP_NBG_SRAM    0x00080000u

// A CPU-only snapshot in the existing unmapped gap. The VIP cannot
// modify the first result during the independent second execution.
#define VIP_NBG_SNAPSHOT (VIP_NBG_OUTPUT + VIP_NBG_IO_MAX)
#if (VIP_NBG_SNAPSHOT + VIP_NBG_IO_MAX > VIP_NBG_POOL) || (VIP_NBG_SNAPSHOT & 4095u)
#error Invalid NBG snapshot layout
#endif

typedef struct VIP_NBG_WRITEBACK {
    const uint8_t *Arena;
    uint32_t Bytes;
} VIP_NBG_WRITEBACK;

// One local token per invocation, consumed even on failed publication.
bool VipNbgCaptureOutput(VIP_NBG_WRITEBACK *token, uint8_t *arena, uint32_t bytes);
bool VipNbgPublishOutput(VIP_NBG_WRITEBACK *token, const uint8_t *arena,
                         uint8_t *result, uint32_t bytes);

// Wire tensors are dense in table order. The device sees 256-byte
// aligned slots. Offsets are derived from the reviewed file, never
// supplied by an application. Each direction has a separate 256 KiB cap.
#define VIP_NBG_MAX_PORTS 16u
#define VIP_NBG_PORT_ENTRY 116u
typedef struct VIP_NBG_PORT {
    uint32_t Offset, Bytes;
} VIP_NBG_PORT;

typedef struct VIP_NBG_INFO {
    uint32_t Version, Target, Layers, Operations, Inputs, Outputs;
    uint32_t InputBytes, OutputBytes, InputFormat, OutputFormat;
    uint32_t PoolBytes, SramBytes, CommandBytes, ImmutableBytes;
    uint32_t Large;
    uint32_t PoolPrefixBytes, PoolStart, PoolSteps;
    VIP_NBG_PORT In[VIP_NBG_MAX_PORTS], Out[VIP_NBG_MAX_PORTS];
} VIP_NBG_INFO;

// The two optional, adapter-owned CPU images contain only driver-built
// commands, descriptors and constant data. No input or output is cached.
typedef struct VIP_NBG_IMAGE {
    VIP_NBG_INFO Info;
    uint8_t Digest[32];
    uint64_t Generation;
    // ImmutableBytes follow in the same allocation.
} VIP_NBG_IMAGE;

static inline bool VipNbgNeedsPorts(const VIP_NBG_INFO *info)
{
    return info->Inputs > 1u || info->Outputs > 1u || info->InputFormat > 3u || info->OutputFormat > 3u;
}

static inline uint32_t VipNbgSlotBytes(uint32_t bytes)
{
    return (bytes + 255u) & ~255u;
}

bool VipNbgStageInputs(const VIP_NBG_INFO *info, uint8_t *arena, const uint8_t *input, uint32_t bytes);
bool VipNbgCapturePorts(VIP_NBG_WRITEBACK *token, const VIP_NBG_INFO *info, uint8_t *arena);
bool VipNbgPublishPorts(VIP_NBG_WRITEBACK *token, const VIP_NBG_INFO *info, const uint8_t *arena,
                        uint8_t *result, uint32_t bytes);

static inline uint32_t VipNbgU32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool VipNbgTensorBytes(const uint8_t *entry, uint32_t *bytes, uint32_t *format)
{
    const uint32_t rank = VipNbgU32(entry);
    const uint32_t type = VipNbgU32(entry + 28);
    if (!rank || rank > 6) return false;
    // VIPLite byte-aligned numeric formats. Packed nibbles, opaque
    // character data and unsupported type codes have no dense layout.
    uint32_t size;
    switch (type) {
    case 2: case 3: case 16: size = 1; break;
    case 1: case 4: case 5: case 7: size = 2; break;
    case 0: case 8: case 9: size = 4; break;
    case 10: case 11: case 12: size = 8; break;
    default: return false;
    }
    for (uint32_t i = 0; i < rank; ++i) {
        const uint32_t dim = VipNbgU32(entry + 4 + 4*i);
        if (!dim || dim > VIP_LARGE_OUT_MAX / size) return false;
        size *= dim;
    }
    *bytes = size;
    *format = type;
    return true;
}

static inline bool VipNbgPorts(const uint8_t *entries, uint32_t count, VIP_NBG_PORT *ports,
                                uint32_t *total, uint32_t *firstFormat, uint32_t capacity)
{
    uint32_t end = 0, dense = 0;
    if (!count || count > VIP_NBG_MAX_PORTS) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t size, type;
        if (!VipNbgTensorBytes(entries + i * VIP_NBG_PORT_ENTRY, &size, &type)) return false;
        const uint32_t padded = VipNbgSlotBytes(size);
        if (padded > capacity - end) return false;
        if (!i) *firstFormat = type;
        ports[i].Offset = end;
        ports[i].Bytes = size;
        end += padded;
        dense += size;
    }
    *total = dense;
    return true;
}

static inline bool VipNbgReadInfo(const uint8_t *p, size_t len, VIP_NBG_INFO *out)
{
    if (!p || !out || len < 376u || len > VIP_NBG_MAX_BLOB || VipNbgU32(p) != VIP_NBG_MAGIC)
        return false;
    VIP_NBG_INFO v;
    memset(&v, 0, sizeof(v));
    v.Version = VipNbgU32(p + 4);
    if (v.Version != 0x10014 && v.Version != 0x10016 &&
        v.Version != 0x1001e && v.Version != 0x10020) return false;
    const bool v3 = v.Version >= 0x1001e;
    const unsigned entries = v.Version == 0x10020 ? 34u : v3 ? 27u : 16u;
    const size_t fixed = 376u + 8u * entries;
    if (len < fixed) return false;
    v.Target = VipNbgU32(p + 8);
    v.Layers = VipNbgU32(p + 76);
    v.Operations = VipNbgU32(p + 80);
    v.Inputs = VipNbgU32(p + 84);
    v.Outputs = VipNbgU32(p + 88);
    v.PoolBytes = VipNbgU32(p + 348);
    v.SramBytes = VipNbgU32(p + 372);
    v.Large = (uint32_t)(len > VIP_NBG_SMALL_BLOB);
    if (v.Large && !v3) return false;
    if (!v.Target || !v.Layers || v.Layers > 512 || !v.Operations || v.Operations > 512 ||
        !v.Inputs || v.Inputs > VIP_NBG_MAX_PORTS || !v.Outputs || v.Outputs > VIP_NBG_MAX_PORTS ||
        v.SramBytes > VIP_NBG_SRAM ||
        v.PoolBytes > (v.Large ? VIP_LARGE_TENSORS-VIP_LARGE_POOL : VIP_NBG_TENSORS-VIP_NBG_POOL)) return false;
    uint32_t start[34], size[34];
    for (unsigned i = 0; i < entries; ++i) {
        start[i] = VipNbgU32(p + 376 + i * 8);
        size[i] = VipNbgU32(p + 380 + i * 8);
        if (!size[i]) continue;
        if (start[i] < fixed || start[i] > len || (start[i] & 3u) || size[i] > len - start[i])
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (size[j] && start[i] < start[j] + size[j] && start[j] < start[i] + size[i])
                return false;
    }
    if (size[0] != VIP_NBG_PORT_ENTRY * v.Inputs || size[1] != VIP_NBG_PORT_ENTRY * v.Outputs ||
        size[2] != v.Layers * 76u ||
        size[3] != v.Operations * (v3 ? 32u : 28u) ||
        !VipNbgPorts(p + start[0], v.Inputs, v.In, &v.InputBytes, &v.InputFormat, v.Large ? VIP_LARGE_IN_MAX : VIP_NBG_IO_MAX) ||
        !VipNbgPorts(p + start[1], v.Outputs, v.Out, &v.OutputBytes, &v.OutputFormat, v.Large ? VIP_LARGE_OUT_MAX : VIP_NBG_IO_MAX) ||
        (!v3 && VipNbgNeedsPorts(&v))) return false;
    *out = v;
    return true;
}

typedef bool (*VIP_NBG_PROGRAM_CHECK)(const uint8_t *code, uint32_t size);
bool VipNbgPrepareLarge(const uint8_t *p, size_t len, uint32_t cid, uint8_t *arena,
                        VIP_NBG_INFO *out, VIP_NBG_PROGRAM_CHECK check);

/* Validate every relocation and emit only driver-built FE operations.
 * A null arena performs exactly the same checks without device writes. */
bool VipNbgPrepare(const uint8_t *p, size_t len, uint32_t cid,
                   uint8_t *arena, VIP_NBG_INFO *out);

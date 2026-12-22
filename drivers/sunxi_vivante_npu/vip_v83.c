/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A733 VIP9000 rev 9202. Format references: Mesa etnaviv_ml_nn[_v8].c,
 * cubie-a5e A733 HW_V83 notes and VIP2 hardware register documentation.
 * All device-visible addresses and commands are generated in kernel space.
 */
#include "vip_v83.h"
#include "vip_nbg.h"
#include <string.h>

#define VIP_PD_ENTRY     0x3b4u
#define VIP_COMPRESSION  0x090u
#define VIP_L2_CONFIG    0x55cu

bool Vip83Identity(const SUNXI_NPU_CHIP_INFO *chip)
{
    return chip && chip->ChipId == 0x9000u && chip->ChipRev == 0x9202u &&
           chip->CustomerId == 0x1000003bu;
}

static bool ValidArena(uint64_t bus)
{
    return bus && !(bus & 4095u) && bus <= 0x100000000ULL - VIP_ARENA_BYTES;
}

bool Vip83BuildTables(void *arena, uint64_t bus)
{
    if (!arena || !ValidArena(bus)) return false;
    uint8_t *base = (uint8_t *)arena;
    uint32_t *root = (uint32_t *)(base + VIP_ROOT_OFFSET);
    uint32_t *sram = (uint32_t *)(base + VIP_SRAM_OFFSET);
    uint32_t *dram = (uint32_t *)(base + VIP_STLB_OFFSET);
    memset(base, 0, VIP_ARENA_BYTES);

    // MODE1_K uses eight root index bits and twelve 4 KiB leaf index bits.
    // MTLB[0] instead uses 1 MiB pages and the internal VIP SRAM aperture.
    root[0] = ((uint32_t)bus + VIP_SRAM_OFFSET) | 9u;
    for (unsigned i = 0; i < 6u; ++i) sram[i] = 5u;
    root[1] = ((uint32_t)bus + VIP_STLB_OFFSET) | 1u;
    for (unsigned i = 0; i < 4096u; ++i) dram[i] = 2u;
    for (unsigned off = VIP_CMD_OFFSET; off < VIP_ARENA_BYTES; off += 4096u) {
        unsigned index = (off - VIP_CMD_OFFSET) / 4096u;
        dram[index] = ((uint32_t)bus + off) | (off == VIP_OUT_OFFSET ? 7u : 3u);
    }
    return true;
}

bool Vip83MapGraph(void *arena, uint64_t bus)
{
    if (!arena || !ValidArena(bus) || bus > 0x100000000ULL - VIP_NBG_GRAPH_BYTES) return false;
    uint32_t *stlb = (uint32_t *)((uint8_t *)arena + VIP_STLB_OFFSET);
    const unsigned start = (VIP_NBG_GRAPH_VA - VIP_CMD_VA) >> 12;
    for (unsigned off = 0; off < VIP_NBG_GRAPH_BYTES; off += 4096u) {
        // Keep command, descriptor, constant and input pages read-only.
        // The CPU writeback snapshot and remaining gap stay unmapped.
        const unsigned i = start + (off >> 12);
        if (off >= VIP_NBG_SNAPSHOT && off < VIP_NBG_POOL) stlb[i] = 2;
        else stlb[i] = ((uint32_t)bus + off) | (off < VIP_NBG_OUTPUT ? 3u : 7u);
    }
    return true;
}

static bool ValidLargeBlock(const VIP_LARGE_BLOCK *b, uint32_t bytes)
{
    return b->Cpu && b->Bus && !(b->Bus & 4095u) && b->Bus <= 0x100000000ULL-bytes;
}

bool Vip83MapLarge(void *arena, const VIP_LARGE_MAP *map)
{
    if (!arena || !VipLargeLayout(map) || !ValidLargeBlock(&map->Tables,VIP_LARGE_TABLE_BYTES))
        return false;
    // Validate all bus spans before publishing either root entry.
    for (unsigned i = 0; i < map->Count; ++i)
        if (!ValidLargeBlock(&map->Blocks[i],map->BlockBytes)) return false;
    uint32_t *root = (uint32_t *)((uint8_t *)arena+VIP_ROOT_OFFSET);
    uint32_t *tables = (uint32_t *)map->Tables.Cpu;
    const unsigned pages = map->BlockBytes >> 12;
    for (unsigned i = 0; i < VIP_LARGE_TABLE_BYTES/sizeof(uint32_t); ++i) {
        if (i >= VIP_LARGE_TABLES/4096u) {
            tables[i] = 2u;
            continue;
        }
        const uint32_t base = (uint32_t)map->Blocks[i/pages].Bus;
        tables[i] = (base+(i%pages)*4096u) | (i < VIP_LARGE_OUTPUT/4096u ? 3u : 7u);
    }
    root[VIP_LARGE_VA>>24] = (uint32_t)map->Tables.Bus | 1u;
    root[(VIP_LARGE_VA>>24)+1u] = ((uint32_t)map->Tables.Bus+0x4000u) | 1u;
    return true;
}

bool Vip83Idle(const SUNXI_NPU_HW_IO *io)
{
    // V83 can deliver an event while other units still write back. END
    // must retire the FE as well. An all-ones bus read is not an idle chip.
    return io && io->Read32 && io->Read32(io->Context, VIP_REG_HI_IDLE) == 0x7fffffffu;
}

bool Vip83Enable(const SUNXI_NPU_HW_IO *io, uint64_t bus)
{
    if (!io || !io->Write32 || !io->Read32 || !ValidArena(bus) || !Vip83Idle(io))
        return false;
    void *ctx = io->Context;
    uint32_t descriptor = ((uint32_t)bus >> 8) | 1u;
    if (io->Read32(ctx, VIP_REG_MMU_SEC_CTRL) & 1u) return false;
    io->Write32(ctx, VIP_L2_CONFIG, 0x00ffffffu);
    io->Write32(ctx, VIP_COMPRESSION, io->Read32(ctx, VIP_COMPRESSION) & ~0x40u);
    io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, 0x70900u);
    io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, 0x70100u);
    io->Write32(ctx, VIP_REG_MMU_AHB_CONTROL, 2u);
    io->Write32(ctx, VIP_REG_RESET_COUNTERS, 0xffffffffu);
    io->Write32(ctx, VIP_REG_RESET_COUNTERS, 0);
    io->Write32(ctx, VIP_REG_PM_POWER, 0x00140021u);
    io->Write32(ctx, VIP_PD_ENTRY, descriptor);
    io->Write32(ctx, VIP_REG_MMU_SEC_CTRL, 0x21u);
    io->Write32(ctx, VIP_REG_PM_MODULE, 0);
    io->Write32(ctx, VIP_REG_PM_PULSE, (io->Read32(ctx, VIP_REG_PM_PULSE) & ~0x10000u) | 0x20000u);
    io->Write32(ctx, VIP_COMPRESSION, io->Read32(ctx, VIP_COMPRESSION) | 0x40u);
    io->Write32(ctx, VIP_REG_MC_BUS, io->Read32(ctx, VIP_REG_MC_BUS) & ~1u);
    uint32_t sec = io->Read32(ctx, VIP_REG_MMU_SEC_CTRL);
    return io->Read32(ctx, VIP_PD_ENTRY) == descriptor &&
           sec != 0xffffffffu && (sec & 0x21u) == 0x21u;
}

uint32_t Vip83OutputBytes(const SUNXI_QCONV_WIDE *conv)
{
    if (!conv || conv->Width < 3 || conv->Width > SUNXI_QCONV_MAX_SIDE ||
        conv->Height < 3 || conv->Height > SUNXI_QCONV_MAX_SIDE ||
        conv->FilterZero != 128 || SUNXI_QCONV_CHANNELS(conv) > SUNXI_WIDE_CHANNELS ||
        conv->Width * conv->Height * SUNXI_QCONV_CHANNELS(conv) > SUNXI_QCONV_MAX_INPUT ||
        conv->ScaleBits < 0x00800000u || conv->ScaleBits >= 0x7f800000u) return 0;
    // Leave headroom for the maximum possible 3x3 signed accumulator.
    uint32_t margin = SUNXI_QCONV_CHANNELS(conv) * 9u * 255u * 128u;
    if (conv->BiasBits > 0x7fffffffu - margin && conv->BiasBits < 0x80000000u + margin) return 0;
    return (conv->Width - 2u) * (conv->Height - 2u);
}

uint32_t Vip83OutputBytesLarge(const SUNXI_QCONV_WIDE *conv)
{
    if (!conv || conv->Width < 3 || conv->Width > SUNXI_LARGE_BANK_MAX_SIDE ||
        conv->Height < 3 || conv->Height > SUNXI_LARGE_BANK_MAX_SIDE ||
        conv->FilterZero != 128 || SUNXI_QCONV_CHANNELS(conv) > SUNXI_WIDE_CHANNELS ||
        conv->Width * conv->Height * SUNXI_QCONV_CHANNELS(conv) > SUNXI_LARGE_BANK_MAX_INPUT ||
        conv->ScaleBits < 0x00800000u || conv->ScaleBits >= 0x7f800000u) return 0;
    uint32_t margin = SUNXI_QCONV_CHANNELS(conv) * 9u * 255u * 128u;
    if (conv->BiasBits > 0x7fffffffu - margin && conv->BiasBits < 0x80000000u + margin) return 0;
    return (conv->Width - 2u) * (conv->Height - 2u);
}

// The coefficient stream uses a fixed identity symbol map. The three fields
// of a code are interleaved across consecutive pairs (latencies 0, 1, 2).
typedef struct {
    uint8_t prefix, extension, tail, tailBits;
} VipCode;

static VipCode VipEncodeLut[256];
static bool VipEncodeLutReady;

static void VipInitEncodeLut(void)
{
    if (VipEncodeLutReady) return;
    static const uint8_t nibbleBits[16] = { 0,1,2,2,3,3,3,3,4,4,4,4,4,4,4,4 };
    static const uint8_t prefix[] = { 0, 1, 7, 3, 6, 2, 2, 2 };
    for (unsigned b = 0; b < 256u; ++b) {
        const unsigned sign = b >> 7;
        const unsigned value = sign ? 255u - b : b;
        const unsigned width = value < 16u ? nibbleBits[value] : 4u + nibbleBits[value >> 4];
        unsigned payload = sign;
        if (width) payload |= (value ^ (1u << (width - 1u))) << 1;
        VipCode code = { prefix[width], 0, 0, 0 };
        if (width <= 1u) {
            code.prefix |= (uint8_t)(sign << 2);
        } else if (width == 5u) {
            code.extension = (uint8_t)(1u | (sign << 1));
            code.tail = (uint8_t)(payload >> 1);
            code.tailBits = 4;
        } else {
            if (width == 6u) code.extension = 2;
            code.tail = (uint8_t)payload;
            code.tailBits = (uint8_t)width;
        }
        VipEncodeLut[b] = code;
    }
    VipEncodeLutReady = true;
}

static inline VipCode EncodeByte(uint8_t byte)
{
    return VipEncodeLut[byte];
}

#if (2u + ((SUNXI_WIDE_WEIGHTS + 7u) * 12u + 511u) / 512u) * 64u > (VIP_INPUT_OFFSET - VIP_COEF_OFFSET)
#error VIP coefficient stream exceeds the private DMA page
#endif

static uint32_t CenteredBias(const SUNXI_QCONV_WIDE *conv, int weightSum)
{
    // |weightSum| <= 1440*128. The signed product fits even at zero point 0.
    return conv->BiasBits + (uint32_t)(weightSum * (128 - (int)conv->InputZero));
}

static int BuildCoefficients(uint32_t *data, const SUNXI_QCONV_WIDE *conv)
{
    if (!VipEncodeLutReady) VipInitEncodeLut();
    // One output filter, with complete OIHW input depth in the same stream.
    // The hardware accumulates every channel before applying the scale.
    unsigned count = 9u * SUNXI_QCONV_CHANNELS(conv);
    // Pairs issue prefixes immediately, extensions one pair later and
    // tails two pairs later. At most 6+4+14 bits arrive per step, so
    // a 64-bit accumulator holds any pair plus a partial 32-bit word.
    uint32_t *stream = data + 16;
    uint64_t pending = 0;
    unsigned bits = 0;
    unsigned extension = 0, extensionBits = 0;
    unsigned tail = 0, tailBits = 0, nextTail = 0, nextTailBits = 0;
    int weightSum = 0;
    memset(data, 0, 64u);
    data[0] = 0x10;
    data[5] = 0x76543210u;
    const unsigned end = 2u + count + (count & 1u);
    for (unsigned n = 0; n < end + 4u; n += 2u) {
        VipCode a = {0}, b = {0};
        if (!n) {
            a.prefix = 1;
        } else if (n < end) {
            const int left = (int)conv->Filter[n-2u] - 128;
            const int right = n-1u < count ? (int)conv->Filter[n-1u] - 128 : 0;
            weightSum += left + right;
            a = EncodeByte((uint8_t)left);
            b = EncodeByte((uint8_t)right);
        } else if (count & 1u) {
            a.prefix = b.prefix = 4;
        }

        const uint32_t fields = a.prefix | ((uint32_t)b.prefix << 3) |
                                (extension << 6) | (tail << (6u + extensionBits));
        const unsigned advance = 6u + extensionBits + tailBits;
        const unsigned shift = bits & 31u;
        pending |= (uint64_t)fields << shift;
        bits += advance;
        if (shift + advance >= 32u) {
            *stream++ = (uint32_t)pending;
            pending >>= 32;
        }
        const unsigned firstExt = a.prefix == 2 ? 2u : 0u;
        extension = a.extension | ((unsigned)b.extension << firstExt);
        extensionBits = firstExt + (b.prefix == 2 ? 2u : 0u);
        tail = nextTail;
        tailBits = nextTailBits;
        nextTail = a.tail | ((unsigned)b.tail << a.tailBits);
        nextTailBits = (unsigned)a.tailBits + b.tailBits;
    }
    if (bits & 31u) *stream++ = (uint32_t)pending;
    const unsigned payloadWords = ((bits + 511u) / 512u) * 16u;
    uint32_t *biasPtr = data + 16u + payloadWords;
    if (stream < biasPtr) memset(stream, 0, (size_t)(biasPtr - stream) * sizeof(uint32_t));
    memset(biasPtr, 0, 64u);
    data[7] = bits;
    biasPtr[0] = CenteredBias(conv, weightSum);
    return weightSum;
}

static void StageCoefficients(uint32_t *dst, const SUNXI_QCONV_WIDE *conv, VIP_COEFF_CACHE *cache)
{
    if (!cache) {
        BuildCoefficients(dst, conv);
        return;
    }
    const unsigned count = 9u * SUNXI_QCONV_CHANNELS(conv);
    if (cache->Count == count && !memcmp(cache->Filter, conv->Filter, count)) {
        // Neither the input zero point nor the accumulator bias changes
        // the symbol stream. Patch only the aligned bias word while idle.
        const unsigned word = 16u * cache->BiasBlock;
        const uint32_t updated = CenteredBias(conv, cache->WeightSum);
        if (cache->Encoded[word] != updated) {
            cache->Encoded[word] = updated;
            dst[word] = updated;
        }
        return;
    }

    // Encode into cacheable storage and publish the initialized blocks.
    cache->WeightSum = BuildCoefficients(cache->Encoded, conv);
    const unsigned block = 1u + (cache->Encoded[7] + 511u) / 512u;
    cache->BiasBlock = (uint8_t)block;
    memcpy(dst, cache->Encoded, (block + 1u) * 64u);
    memcpy(cache->Filter, conv->Filter, count);
    cache->Count = count;
}

static void BuildDescriptor(uint32_t *desc, const SUNXI_QCONV_WIDE *conv)
{
    unsigned x = conv->Width, y = conv->Height;
    // V83 rev 9202 can stop draining after repeated single-plane jobs
    // with <=4 output rows. Append zero rows in the private DMA page.
    // Row pitch and all requested outputs stay unchanged. Never change
    // the pitch between channels for a multi-plane tensor.
    if (SUNXI_QCONV_CHANNELS(conv) == 1 && y <= 6) y = 8;
    unsigned w = x - 2u, h = y - 2u;
    unsigned tileW = w < 64u ? w : 64u;
    unsigned tileHeight = h < 4 ? h : 4;
    uint32_t scale = conv->ScaleBits;
    unsigned exponent = scale >> 23;
    memset(desc, 0, 192);
    desc[0] = 0xa010000eu | (SUNXI_QCONV_CHANNELS(conv) << 6); // kernel_z_size
    desc[1] = (x << 6) | (y << 19);
    desc[2] = ((scale & 1u) << 26) | ((exponent & 31u) << 27);
    desc[3] = 8u | (w << 6) | (h << 19);
    desc[4] = 0x4001u | (tileW << 18) | (tileHeight << 25);
    desc[5] = VIP_VA(VIP_COEF_OFFSET) >> 6;
    desc[6] = VIP_VA(VIP_INPUT_OFFSET);
    desc[7] = VIP_VA(VIP_OUT_OFFSET);
    desc[8] = (3u << 12) | ((w * h) << 16);
    desc[11] = 0x800u;
    desc[12] = 0xa00u;
    desc[14] = 0x800u;
    desc[15] = ((uint32_t)conv->InputZero << 2) | (((scale >> 1) & 63u) << 22) |
               ((exponent >> 5) << 28);
    desc[16] = x | ((x * y) << 16);
    desc[17] = w | (((scale >> 7) & 255u) << 24);
    desc[19] = desc[21] = 0x03ffffffu;
    desc[22] = conv->FilterZero | ((uint32_t)conv->OutputZero << 8) |
               (((scale >> 15) & 255u) << 18);
    desc[27] = 0x15000u;
    desc[29] = 0x7f800000u;
    desc[30] = 0xff800000u;
    desc[31] = 4u;
    desc[35] = 0x07ffffffu;
}

static void State(uint32_t **cursor, unsigned reg, uint32_t value)
{
    *(*cursor)++ = VIP_FE_OP_LOAD_STATE(reg, 1u);
    *(*cursor)++ = value;
}

static void Drain(uint32_t **cursor, uint32_t token)
{
    State(cursor, 0x3808u, token);
    *(*cursor)++ = 0x48000000u;
    *(*cursor)++ = token;
}

static uint32_t Finish(uint32_t *cmd, uint32_t *cursor, uint32_t eventId)
{
    Drain(&cursor, 0x30000701u);
    State(&cursor, VIP_STATE_EVENT, 0x40u | eventId);
    *cursor++ = VIP_FE_OP_END;
    *cursor++ = 0;
    return (uint32_t)(cursor - cmd) * (uint32_t)sizeof(*cmd);
}

#include "vip_bank.inl"

uint32_t Vip83FinishGraph(void *graph, uint32_t bytes, uint32_t eventId)
{
    if (!graph || !bytes || (bytes & 7u) || bytes > VIP_NBG_DESC - 128u || eventId >= 30) return 0;
    uint32_t *cmd = graph;
    return Finish(cmd, cmd + bytes / sizeof(*cmd), eventId);
}

// Submit once per hardware reset. The first barrier synchronizes the FE
// state changes. The final barrier drains the NN units after SRAM remap.
uint32_t Vip83PrepareInit(void *arena, uint32_t eventId)
{
    if (!arena || eventId >= 30) return 0;
    uint32_t *cmd = (uint32_t *)((uint8_t *)arena + VIP_CMD_OFFSET);
    uint32_t *cursor = cmd;
    State(&cursor, 0x0184u, 0xffffff7fu);
    Drain(&cursor, 0x30000701u);
    State(&cursor, 0x0a28u, 0x11u);
    State(&cursor, 0x384cu, 2u);
    State(&cursor, 0x3848u, 0x18010000u);
    for (unsigned i = 0; i < 8; ++i) State(&cursor, 0x3954u, 0x03010000u + i);
    State(&cursor, 0x3884u, 0x20000u);
    Drain(&cursor, 0x701u);
    State(&cursor, 0x08b0u, 0x1fu);
    State(&cursor, 0x3938u, 0x00400000u); // No external AXI SRAM on this configuration.
    return Finish(cmd, cursor, eventId);
}

// The existing 64 KiB arena has three spare pages after the output.
// Keep the original input and output VAs for single-tile callers.
#if VIP_EXTRA_OFFSET + (SUNXI_BATCH_MAX - 2u) * SUNXI_QCONV_MAX_INPUT > VIP_ARENA_BYTES || \
    SUNXI_BATCH_MAX * 192u > VIP_COEF_OFFSET - VIP_DESC_OFFSET || \
    SUNXI_BATCH_MAX * 512u > VIP_EXTRA_OFFSET - VIP_OUT_OFFSET
#error Invalid private batch layout
#endif

static bool ValidBatch(const SUNXI_NPU_ESCAPE_BATCH *batch, uint32_t bytes)
{
    if (!batch || bytes < sizeof(*batch) - sizeof(batch->Extra)) return false;
    const uint32_t required = SunxiBatchPacketBytes(batch->Count);
    return required && required == bytes && batch->Count <= SunxiBatchLimit(&batch->First.Conv) &&
           Vip83OutputBytes(&batch->First.Conv) != 0;
}

uint32_t Vip83PrepareBatch(void *arena, const SUNXI_NPU_ESCAPE_BATCH *batch, uint32_t bytes,
                           uint32_t eventId, uint8_t poison, VIP_COEFF_CACHE *cache)
{
    if (!arena || eventId >= 30 || !ValidBatch(batch, bytes)) return 0;
    const SUNXI_QCONV_WIDE *conv = &batch->First.Conv;
    uint8_t *base = (uint8_t *)arena;
    uint32_t *cmd = (uint32_t *)(base + VIP_CMD_OFFSET);
    uint32_t *cursor = cmd;
    const unsigned inBytes = conv->Width * conv->Height * SUNXI_QCONV_CHANNELS(conv);
    const unsigned stride = batch->Count <= 4u ? 1024u : 512u;
    StageCoefficients((uint32_t *)(base + VIP_COEF_OFFSET), conv, cache);
    memset(base + VIP_OUT_OFFSET, poison, VIP_EXTRA_OFFSET - VIP_OUT_OFFSET);
    for (unsigned i = 0; i < batch->Count; ++i) {
        const unsigned input = i < 2 ? VIP_INPUT_OFFSET + i * SUNXI_QCONV_MAX_INPUT :
            VIP_EXTRA_OFFSET + (i - 2u) * SUNXI_QCONV_MAX_INPUT;
        const unsigned descriptor = VIP_DESC_OFFSET + i * 192u;
        uint32_t *desc = (uint32_t *)(base + descriptor);
        const uint8_t *src = i ? batch->Extra[i - 1u].Input : conv->Input;
        memcpy(base + input, src, inBytes);
        memset(base + input + inBytes, conv->InputZero, SUNXI_QCONV_MAX_INPUT - inBytes);
        BuildDescriptor(desc, conv);
        desc[6] = VIP_VA(input);
        desc[7] = VIP_VA(VIP_OUT_OFFSET + i * stride);
        // Use the NN launch sequence of a V3 multi-operation graph.
        // Only the final operation terminates the group and signals an event.
        State(&cursor, 0x3930u, 0x0493e040u);
        State(&cursor, 0x3968u, 0x00451440u);
        State(&cursor, 0x10a0u, VIP_VA(descriptor) | (i + 1u < batch->Count ? 1u : 0u));
    }
    State(&cursor, 0x10a4u, 0);
    return Finish(cmd, cursor, eventId);
}

bool Vip83ReadBatch(const void *arena, SUNXI_NPU_ESCAPE_BATCH *batch, uint32_t bytes, bool verify)
{
    if (!arena || !ValidBatch(batch, bytes)) return false;
    const unsigned n = Vip83OutputBytes(&batch->First.Conv);
    const unsigned stride = batch->Count <= 4u ? 1024u : 512u;
    const volatile uint8_t *base = (const volatile uint8_t *)arena + VIP_OUT_OFFSET;
    for (unsigned i = 0; i < batch->Count; ++i) {
        uint8_t *dst = i ? batch->Extra[i - 1u].Output : batch->First.Output;
        const volatile uint8_t *src = base + i * stride;
        if (!Vip83ReadResult(src,dst,n,verify)) return false;
    }
    return true;
}

uint32_t Vip83Prepare(void *arena, const SUNXI_QCONV_WIDE *conv, uint32_t eventId, uint8_t poison)
{
    return Vip83PrepareCached(arena, conv, eventId, poison, NULL);
}

uint32_t Vip83PrepareCached(void *arena, const SUNXI_QCONV_WIDE *conv, uint32_t eventId,
                            uint8_t poison, VIP_COEFF_CACHE *cache)
{
    if (!arena || eventId >= 30 || !Vip83OutputBytes(conv)) return 0;
    uint8_t *base = (uint8_t *)arena;
    BuildDescriptor((uint32_t *)(base + VIP_DESC_OFFSET), conv);
    StageCoefficients((uint32_t *)(base + VIP_COEF_OFFSET), conv, cache);
    memset(base + VIP_INPUT_OFFSET, conv->InputZero, 4096);
    memcpy(base + VIP_INPUT_OFFSET, conv->Input, conv->Width * conv->Height * SUNXI_QCONV_CHANNELS(conv));
    memset(base + VIP_OUT_OFFSET, poison, 4096);

    uint32_t *cmd = (uint32_t *)(base + VIP_CMD_OFFSET);
    uint32_t *cursor = cmd;
    State(&cursor, 0x3930u, 0x0493e040u);
    State(&cursor, 0x3968u, 0x00451440u);
    State(&cursor, 0x10a0u, VIP_VA(VIP_DESC_OFFSET) | 1u);
    return Finish(cmd, cursor, eventId);
}

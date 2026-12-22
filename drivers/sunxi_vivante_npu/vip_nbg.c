/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Decode A733 VIPLite V3 NN programs. All byte offsets refer to the file,
 * not the address space of a client. Only driver-built FE loads can be
 * emitted, and only for graphs approved by the device owner. */
#include "vip_nbg.h"
#include "npu_hw.h"
#include <string.h>

bool VipNbgCaptureOutput(VIP_NBG_WRITEBACK *token, uint8_t *arena, uint32_t bytes)
{
    if (!token) return false;
    token->Arena = NULL;
    token->Bytes = 0;
    if (!arena || !bytes || bytes > VIP_NBG_IO_MAX) return false;
    const volatile uint8_t *src = arena + VIP_NBG_OUTPUT;
    volatile uint8_t *saved = arena + VIP_NBG_SNAPSHOT;
    for (uint32_t i = 0; i < bytes; ++i) saved[i] = src[i];
    token->Arena = arena;
    token->Bytes = bytes;
    return true;
}

bool VipNbgPublishOutput(VIP_NBG_WRITEBACK *token, const uint8_t *arena,
                         uint8_t *result, uint32_t bytes)
{
    if (!token) return false;
    const VIP_NBG_WRITEBACK first = *token;
    token->Arena = NULL;
    token->Bytes = 0;
    if (!arena || !result || !bytes || bytes > VIP_NBG_IO_MAX ||
        first.Arena != arena || first.Bytes != bytes) return false;
    const volatile uint8_t *src = arena + VIP_NBG_OUTPUT;
    const volatile uint8_t *saved = arena + VIP_NBG_SNAPSHOT;
    for (uint32_t i = 0; i < bytes; ++i)
        if (src[i] != saved[i]) return false;
    // Copy only the CPU snapshot, after even the last byte compares equal.
    for (uint32_t i = 0; i < bytes; ++i) result[i] = saved[i];
    return true;
}

static bool ValidSlots(const VIP_NBG_PORT *ports, uint32_t count, uint32_t total)
{
    if (!count || count > VIP_NBG_MAX_PORTS) return false;
    uint32_t end = 0, dense = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (ports[i].Offset != end || !ports[i].Bytes || ports[i].Bytes > VIP_NBG_IO_MAX - end)
            return false;
        end += VipNbgSlotBytes(ports[i].Bytes);
        dense += ports[i].Bytes;
    }
    return dense == total;
}

bool VipNbgStageInputs(const VIP_NBG_INFO *info, uint8_t *arena, const uint8_t *input, uint32_t bytes)
{
    if (!info || !arena || !input || info->InputBytes != bytes ||
        !ValidSlots(info->In, info->Inputs, bytes)) return false;
    for (uint32_t i = 0; i < info->Inputs; ++i) {
        const VIP_NBG_PORT *p = &info->In[i];
        uint8_t *dst = arena + VIP_NBG_INPUT + p->Offset;
        memcpy(dst, input, p->Bytes);
        memset(dst + p->Bytes, 0, VipNbgSlotBytes(p->Bytes) - p->Bytes);
        input += p->Bytes;
    }
    return true;
}

// Compare just the tensor bytes. Device padding is deliberately poisoned
// differently on each pass and must never become part of the host result.
static bool GatherOutputs(const VIP_NBG_INFO *info, const uint8_t *arena,
                          uint8_t *capture, const uint8_t *compare)
{
    if (!info || !arena || !ValidSlots(info->Out, info->Outputs, info->OutputBytes)) return false;
    uint32_t at = 0;
    for (uint32_t i = 0; i < info->Outputs; ++i) {
        const VIP_NBG_PORT *p = &info->Out[i];
        const volatile uint8_t *src = arena + VIP_NBG_OUTPUT + p->Offset;
        for (uint32_t j = 0; j < p->Bytes; ++j, ++at) {
            if (capture) ((volatile uint8_t *)capture)[at] = src[j];
            else if (((const volatile uint8_t *)compare)[at] != src[j]) return false;
        }
    }
    return true;
}

bool VipNbgCapturePorts(VIP_NBG_WRITEBACK *token, const VIP_NBG_INFO *info, uint8_t *arena)
{
    if (!token) return false;
    token->Bytes = 0;
    token->Arena = NULL;
    if (!info || !arena) return false;
    if (info->Outputs == 1u && ValidSlots(info->Out, 1, info->OutputBytes))
        return VipNbgCaptureOutput(token, arena, info->OutputBytes);
    if (!GatherOutputs(info, arena, arena + VIP_NBG_SNAPSHOT, NULL)) return false;
    token->Arena = arena;
    token->Bytes = info->OutputBytes;
    return true;
}

bool VipNbgPublishPorts(VIP_NBG_WRITEBACK *token, const VIP_NBG_INFO *info, const uint8_t *arena,
                        uint8_t *result, uint32_t bytes)
{
    if (info && info->Outputs == 1u && info->OutputBytes == bytes && ValidSlots(info->Out, 1, bytes))
        return VipNbgPublishOutput(token, arena, result, bytes);
    if (!token) return false;
    const VIP_NBG_WRITEBACK first = *token;
    token->Arena = NULL;
    token->Bytes = 0;
    if (!info || !arena || !result || first.Arena != arena || first.Bytes != bytes ||
        bytes != info->OutputBytes || !GatherOutputs(info, arena, NULL, arena + VIP_NBG_SNAPSHOT))
        return false;
    const volatile uint8_t *saved = arena + VIP_NBG_SNAPSHOT;
    for (uint32_t i = 0; i < bytes; ++i) result[i] = saved[i];
    return true;
}

typedef struct SECTION {
    const uint8_t *Data;
    uint32_t Bytes;
} SECTION;

static SECTION Section(const uint8_t *p, unsigned id)
{
    const uint8_t *dir = p + 376 + id * 8;
    SECTION table = {NULL, VipNbgU32(dir + 4)};
    if (table.Bytes) table.Data = p + VipNbgU32(dir);
    return table;
}

static bool Subrange(SECTION index, SECTION data, uint32_t i, SECTION *span)
{
    if (i >= index.Bytes / 8 || !data.Bytes) return false;
    const uint8_t *entry = index.Data + 8 * i;
    uint32_t start = VipNbgU32(entry), count = VipNbgU32(entry + 4);
    if (!count || start > data.Bytes || count > data.Bytes - start) return false;
    span->Data = data.Data + start;
    span->Bytes = count;
    return true;
}

static bool Relocate(const uint8_t *patch, const VIP_NBG_INFO *info,
                     SECTION constants, SECTION data, uint32_t *desc, unsigned *seen)
{
    const uint32_t offset = VipNbgU32(patch + 4), src = VipNbgU32(patch + 8);
    const uint32_t index = VipNbgU32(patch + 12), add = VipNbgU32(patch + 16);
    const bool aux = info->Large && (offset == 136 || offset == 140);
    const bool limit = offset == 76 || offset == 84 || (aux && offset == 140);
    if (aux && src != 3 && src != 8) return false;
    if (VipNbgU32(patch) != 1 || (offset != 20 && offset != 24 && offset != 28 && !limit && !aux) ||
        VipNbgU32(patch + 20) != (uint32_t)(limit || offset == 20)) return false;
    const unsigned word = offset / 4;
    const unsigned bit = aux ? word-34u : word;
    if (*seen & (1u << bit)) return false;
    *seen |= 1u << bit;
    const unsigned va = info->Large ? VIP_LARGE_VA : VIP_NBG_GRAPH_VA;
    uint32_t base, length;
    switch (src) {
    case 1:
        if (index >= info->Inputs || (offset != 24 && offset != 84) ||
            (!limit && add >= info->In[index].Bytes)) return false;
        base = va + (info->Large ? VIP_LARGE_INPUT : VIP_NBG_INPUT) + info->In[index].Offset;
        length = VipNbgSlotBytes(info->In[index].Bytes);
        break;
    case 2:
        if (index >= info->Outputs || (offset != 28 && offset != 76) ||
            (!limit && add >= info->Out[index].Bytes)) return false;
        base = va + (info->Large ? VIP_LARGE_OUTPUT : VIP_NBG_OUTPUT) + info->Out[index].Offset;
        length = VipNbgSlotBytes(info->Out[index].Bytes);
        break;
    case 3:
        if (index != 0xffffffffu || offset == 20) return false;
        base = va + (info->Large ? VIP_LARGE_POOL : VIP_NBG_POOL);
        length = info->PoolBytes;
        break;
    case 5: {
        SECTION span;
        if (offset != 20 || !Subrange(constants, data, index, &span)) return false;
        base = va + VIP_NBG_COEFF + (uint32_t)(span.Data - data.Data);
        length = span.Bytes;
        break;
    }
    case 8:
        if (index != 0xffffffffu || offset == 20) return false;
        // Tensor scratch and the on-chip NN caches must not contend for
        // the same SRAM. Rebase starts and circular bounds as a unit.
        base = va + (info->Large ? VIP_LARGE_TENSORS : VIP_NBG_TENSORS);
        length = info->SramBytes;
        break;
    default:
        return false;
    }
    if (!length || add > length || (!limit && add == length)) return false;
    const uint32_t address = base + add;
    if (offset == 20 || limit) {
        if (address & 63u) return false;
        desc[word] = (desc[word] & 0xfc000000u) | (address >> 6);
    } else desc[word] = address;
    return true;
}

// A V83 data-mover descriptor omits the DMA staging fields for an
// SRAM endpoint. Recreate both staging windows after mapping the tensors
// to DRAM. The first range is in 16-byte units, the second in bytes.
static bool PrepareTransfer(uint32_t *d)
{
    if (d[0] != 0x80000000u || (d[9] && d[10])) return true;
    const unsigned x = (d[1] >> 6) & 8191u, y = d[1] >> 19;
    if (!x || !y || !d[5] || d[5] > 0x34000u / x || d[5] > 0x34000u / y) return false;
    d[9] = x * d[5];
    d[10] = y * d[5];
    d[13] = 0x1800;
    d[14] = 0x4c00;
    d[24] = 0x4c000;
    d[25] = VIP_NBG_SRAM;
    return true;
}

static void Emit(uint8_t *arena, uint32_t *used, unsigned reg, uint32_t value)
{
    if (arena) {
        uint32_t *dst = (uint32_t *)(arena + *used);
        dst[0] = VIP_FE_OP_LOAD_STATE(reg, 1u);
        dst[1] = value;
    }
    *used += 8;
}

static bool EmitOperation(SECTION state, bool sp, bool last, bool large, uint32_t trigger,
                          uint32_t address, uint8_t *arena, uint32_t *used)
{
    const uint32_t tail = last ? 32 : 24;
    const uint32_t limit = (large ? VIP_LARGE_CODE : VIP_NBG_DESC) - 128u;
    if (state.Bytes < tail || state.Bytes > 1024 || (state.Bytes & 7) || *used > limit ||
        state.Bytes > limit - *used || trigger != state.Bytes - tail + 20)
        return false;
    const uint8_t *end = state.Data + state.Bytes - tail;
    if (!sp && state.Bytes != tail) return false;
    // Stream processor arithmetic tables use an index and pairs of words.
    // No control opcode, branch target or register number comes from the file.
    for (const uint8_t *p = state.Data; p < end; ) {
        if (VipNbgU32(p) != 0x08010e5bu || VipNbgU32(p + 4) >= 256) return false;
        uint32_t pc = VipNbgU32(p + 4);
        Emit(arena, used, 0x396cu, pc);
        p += 8;
        if (end - p < 16) return false;
        do {
            // Large graphs can cross the 8-bit instruction index boundary
            // inside one fixed pair stream (e.g. 252..255,0..2).
            if (pc == 256 && large) pc = 0;
            if (end - p < 16 || VipNbgU32(p) != 0x08010e5cu ||
                VipNbgU32(p + 8) != 0x08010e5du || pc++ >= 256) return false;
            Emit(arena, used, 0x3970u, VipNbgU32(p + 4));
            Emit(arena, used, 0x3974u, VipNbgU32(p + 12));
            p += 16;
        } while (p < end && VipNbgU32(p) != 0x08010e5bu);
    }
    const uint32_t control = VipNbgU32(end + 4);
    const bool normal = control == 0x0493e040u || control == 0x0491e040u;
    const bool extended = large && (control == 0x04b1e040u || control == 0x04b1f040u);
    if (VipNbgU32(end) != 0x08010e4cu || (!normal && !extended) ||
        VipNbgU32(end + 8) != 0x08010e5au || VipNbgU32(end + 12) != 0x00451440u ||
        VipNbgU32(end + 16) != 0x08010428u || VipNbgU32(end + 20) != (last ? 0u : 1u) ||
        (last && (VipNbgU32(end + 24) != 0x08010429u || VipNbgU32(end + 28)))) return false;
    Emit(arena, used, 0x3930u, control);
    Emit(arena, used, 0x3968u, 0x00451440u);
    Emit(arena, used, 0x10a0u, address | (last ? 0u : 1u));
    if (last) Emit(arena, used, 0x10a4u, 0);
    return true;
}

#include "vip_nbg_large.inl"

bool VipNbgPrepare(const uint8_t *p, size_t len, uint32_t cid,
                   uint8_t *arena, VIP_NBG_INFO *out)
{
    VIP_NBG_INFO info;
    if (!out || len > VIP_NBG_SMALL_BLOB || !VipNbgReadInfo(p, len, &info) || info.Target != cid || cid != 0x1000003bu ||
        info.Version < 0x1001eu || info.Operations < 2 || ((VipNbgU32(p + 92) >> 2) & 3u) != 1 ||
        p[100] != 1 || VipNbgU32(p + 352) != 64 || VipNbgU32(p + 356) ||
        VipNbgU32(p + 360) || VipNbgU32(p + 364) || VipNbgU32(p + 368)) return false;
    const SECTION ops = Section(p, 3), nn = Section(p, 6), rel = Section(p, 9);
    const SECTION states = Section(p, 20), index = Section(p, 26);
    const SECTION constants = Section(p, 22), data = Section(p, 23);
    if (nn.Bytes != (info.Operations - 1) * 192u || nn.Bytes > VIP_NBG_COEFF - VIP_NBG_DESC ||
        index.Bytes != info.Operations * 8 || rel.Bytes < 40 || rel.Bytes % 40 ||
        constants.Bytes % 8 || data.Bytes > VIP_NBG_INPUT - VIP_NBG_COEFF ||
        Section(p, 7).Bytes || Section(p, 8).Bytes || Section(p, 11).Bytes) return false;
    for (uint32_t i = 0; i < constants.Bytes / 8; ++i) {
        SECTION c;
        if (!Subrange(constants, data, i, &c) || ((c.Data - data.Data) & 63)) return false;
    }
    // Initial PDMODE and SRAM configuration is owned by Vip83PrepareInit.
    if (VipNbgU32(ops.Data) != 0xffff || VipNbgU32(ops.Data + 16) ||
        VipNbgU32(ops.Data + 20) != 1) return false;
    uint32_t used = 0, next = 1;
    uint32_t gotInput = 0, gotOutput = 0;
    for (uint32_t i = 1; i < info.Operations; ++i) {
        const uint8_t *op = ops.Data + 32 * i;
        const uint32_t type = VipNbgU32(op), id = VipNbgU32(op + 4), n = VipNbgU32(op + 20);
        SECTION state;
        if ((type != 2 && type != 6) || id != i - 1 || VipNbgU32(op + 12) != i ||
            VipNbgU32(op + 16) != next || !n || n > 6 || next + n > rel.Bytes / 40 ||
            !Subrange(index, states, i, &state)) return false;
        const uint8_t *entry = rel.Data + next * 40;
        if (VipNbgU32(entry) || VipNbgU32(entry + 8) || VipNbgU32(entry + 12) ||
            VipNbgU32(entry + 16) || VipNbgU32(entry + 20) != 1) return false;
        uint32_t desc[48];
        memcpy(desc, nn.Data + 192 * id, sizeof(desc));
        unsigned seen = 0;
        uint32_t inputs = 0, outputs = 0, inputLimit = 0, outputLimit = 0;
        for (unsigned j = 1; j < n; ++j) {
            const uint8_t *fix = entry + j * 40;
            if (!Relocate(fix, &info, constants, data, desc, &seen)) return false;
            const uint32_t src = VipNbgU32(fix + 8), offset = VipNbgU32(fix + 4);
            if (src == 1 || src == 2) {
                // Relocate has checked this index against the corresponding port table.
                const uint32_t bit = 1u << VipNbgU32(fix + 12);
                if (offset == 24) inputs = bit;
                if (offset == 28) outputs = bit;
                if (offset == 84) inputLimit = bit;
                if (offset == 76) outputLimit = bit;
            }
        }
        if ((inputLimit && (inputLimit != inputs || ((desc[21] & 0x03ffffffu) << 6) <= desc[6])) ||
            (outputLimit && (outputLimit != outputs || ((desc[19] & 0x03ffffffu) << 6) <= desc[7])) ||
            (inputs && (seen & (1u << 21)) && !inputLimit) ||
            (outputs && (seen & (1u << 19)) && !outputLimit)) return false;
        gotInput |= inputs;
        gotOutput |= outputs;
        if (type == 2 && ((seen & 0xc0u) != 0xc0u || !PrepareTransfer(desc))) return false;
        if (arena) memcpy(arena + VIP_NBG_DESC + 192 * id, desc, sizeof(desc));
        if (!EmitOperation(state, type == 6, i + 1 == info.Operations, false, VipNbgU32(entry + 4),
                           VIP_NBG_GRAPH_VA + VIP_NBG_DESC + id * 192, arena, &used)) return false;
        next += n;
    }
    if (next != rel.Bytes / 40 || gotInput != (1u << info.Inputs) - 1u ||
        gotOutput != (1u << info.Outputs) - 1u || !used) return false;
    if (arena && data.Bytes) memcpy(arena + VIP_NBG_COEFF, data.Data, data.Bytes);
    info.CommandBytes = used;
    info.ImmutableBytes = VIP_NBG_COEFF + data.Bytes;
    *out = info;
    return true;
}

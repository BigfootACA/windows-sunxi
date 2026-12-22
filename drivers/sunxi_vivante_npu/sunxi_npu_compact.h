/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "sunxi_npu_mcdm_uapi.h"
#include <string.h>

// The fixed-size transports use the same private staging area as opcode
// 12. The only caller-visible change before a successful completion is
// clearing the result metadata. Inputs and output slots are left intact.
static inline int SunxiFixedSize(const SUNXI_NPU_ESCAPE_HEADER *p, uint32_t bytes)
{
    if (!p || bytes < sizeof(*p) || p->Magic != SUNXI_NPU_ESCAPE_MAGIC ||
        p->Version != SUNXI_NPU_UAPI_VERSION || p->Reserved ||
        p->PayloadBytes != bytes - sizeof(*p)) return 0;
    if (p->Op == SunxiNpuEscWide) return bytes == sizeof(SUNXI_NPU_ESCAPE_WIDE);
    if (p->Op != SunxiNpuEscTileBatch || bytes < SunxiBatchPacketBytes(2) ||
        bytes > sizeof(SUNXI_NPU_ESCAPE_BATCH)) return 0;
    return bytes == SunxiBatchPacketBytes(((const SUNXI_NPU_ESCAPE_BATCH *)p)->Count);
}

static inline int SunxiFixedCapture(SUNXI_NPU_ESCAPE_HEADER *p, uint32_t bytes,
                                    SUNXI_NPU_ESCAPE_BATCH *work)
{
    if (!work || !SunxiFixedSize(p, bytes)) return 0;
    SUNXI_NPU_ESCAPE_WIDE *first = (SUNXI_NPU_ESCAPE_WIDE *)p;
    first->Sequence = first->BytesWritten = first->EventId = first->IrqStatus = 0;
    memcpy(work, p, bytes);
    if (!SunxiFixedSize(&work->First.Header, bytes)) return 0;
    if (work->First.Header.Op == SunxiNpuEscWide) work->Count = 1;
    return work->Count <= SunxiBatchLimit(&work->First.Conv);
}

static inline int SunxiFixedPublish(SUNXI_NPU_ESCAPE_HEADER *p, uint32_t bytes,
                                    const SUNXI_NPU_ESCAPE_BATCH *work)
{
    if (!work || !SunxiFixedSize(p, bytes) ||
        !SunxiFixedSize(&work->First.Header, bytes) ||
        p->Op != work->First.Header.Op || !work->First.Sequence ||
        work->First.EventId >= 30u || work->First.IrqStatus != (1u << work->First.EventId))
        return 0;
    const SUNXI_QCONV_WIDE *op = &work->First.Conv;
    if (!work->Count || work->Count > SunxiBatchLimit(op) ||
        (p->Op == SunxiNpuEscWide && work->Count != 1)) return 0;
    const uint32_t n = (op->Width - 2u) * (op->Height - 2u);
    if (work->First.BytesWritten != n * work->Count) return 0;
    SUNXI_NPU_ESCAPE_WIDE *first = (SUNXI_NPU_ESCAPE_WIDE *)p;
    memcpy(first->Output, work->First.Output, n);
    if (work->Count > 1) {
        SUNXI_NPU_ESCAPE_BATCH *batch = (SUNXI_NPU_ESCAPE_BATCH *)p;
        for (uint32_t i = 1; i < work->Count; ++i)
            memcpy(batch->Extra[i-1].Output, work->Extra[i-1].Output, n);
    }
    first->EventId = work->First.EventId;
    first->IrqStatus = work->First.IrqStatus;
    first->BytesWritten = work->First.BytesWritten;
    first->Sequence = work->First.Sequence;
    return 1;
}

// These helpers are used by the KMD, the EP and the offline tests. The
// capture length and the number of results are derived from bounded geometry.
typedef struct _SUNXI_COMPACT_LAYOUT {
    uint32_t Filter, Input, Output, Bytes;
} SUNXI_COMPACT_LAYOUT;

static inline int SunxiCompactLayout(const SUNXI_NPU_COMPACT *p, SUNXI_COMPACT_LAYOUT *l)
{
    const uint32_t depth = SUNXI_QCONV_CHANNELS(p);
    if (!p->Count || p->Count > SunxiTileLimit(p->Width, p->Height, depth) ||
        p->FilterZero != 128u || p->ScaleBits < 0x00800000u || p->ScaleBits >= 0x7f800000u)
        return 0;
    const uint32_t margin = 9u * depth * 255u * 128u;
    if (p->BiasBits > 0x7fffffffu - margin && p->BiasBits < 0x80000000u + margin) return 0;
    l->Filter = 9u * depth;
    l->Input = p->Width * p->Height * depth;
    l->Output = (p->Width - 2u) * (p->Height - 2u);
    l->Bytes = (uint32_t)sizeof(*p) + ((l->Filter + l->Input * p->Count + 3u) & ~3u);
    return 1;
}

static inline int SunxiCompactValid(const SUNXI_NPU_COMPACT *p, uint32_t bytes,
                                    SUNXI_COMPACT_LAYOUT *l)
{
    return p && bytes >= sizeof(*p) && p->RequestId && p->Header.Magic == SUNXI_NPU_ESCAPE_MAGIC &&
        p->Header.Version == SUNXI_NPU_UAPI_VERSION && p->Header.Op == SunxiNpuEscCompactTiles &&
        !p->Header.Reserved && p->Header.PayloadBytes == bytes - sizeof(p->Header) &&
        SunxiCompactLayout(p, l) && bytes == l->Bytes;
}

static inline void SunxiCompactSetShape(SUNXI_NPU_COMPACT *p, const SUNXI_QCONV_WIDE *op,
                                         uint32_t count)
{
    p->Count = count;
    p->Width = op->Width;
    p->Height = op->Height;
    p->ScaleBits = op->ScaleBits;
    p->BiasBits = op->BiasBits;
    p->InputZero = op->InputZero;
    p->FilterZero = op->FilterZero;
    p->OutputZero = op->OutputZero;
    p->ExtraChannels = op->ExtraChannels;
}

static inline int SunxiCompactSameShape(const SUNXI_NPU_COMPACT *p,
                                         const SUNXI_QCONV_WIDE *op, uint32_t count)
{
    return p->Count == count && p->Width == op->Width && p->Height == op->Height &&
           p->ScaleBits == op->ScaleBits && p->BiasBits == op->BiasBits &&
           p->InputZero == op->InputZero && p->FilterZero == op->FilterZero &&
           p->OutputZero == op->OutputZero && p->ExtraChannels == op->ExtraChannels;
}

// The EP allocates this object in user space. The KMD only sees the
// declared prefix and the captured payload, never an implicit maximum.
typedef struct _SUNXI_COMPACT_PACKET {
    SUNXI_NPU_COMPACT Prefix;
    uint8_t Data[SUNXI_COMPACT_PAYLOAD_MAX];
} SUNXI_COMPACT_PACKET;

// The producer owns the complete packet buffer. Only the initialized prefix
// and rounded payload returned by this function are sent to the kernel.
static inline uint32_t SunxiCompactEncode(SUNXI_NPU_COMPACT *p, uint32_t capacity,
    const SUNXI_QCONV_WIDE *op, const SUNXI_NPU_ESCAPE_BATCH *batch, uint64_t requestId)
{
    if (!requestId || !p || capacity < sizeof(*p) || !op || (batch && batch->Count < 2u)) return 0;
    SUNXI_COMPACT_LAYOUT l;
    memset(p, 0, sizeof(*p));
    SunxiCompactSetShape(p, op, batch ? batch->Count : 1u);
    if (!SunxiCompactLayout(p, &l) || l.Bytes > capacity) return 0;
    p->RequestId = requestId;
    p->Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    p->Header.Version = SUNXI_NPU_UAPI_VERSION;
    p->Header.Op = SunxiNpuEscCompactTiles;
    p->Header.PayloadBytes = l.Bytes - (uint32_t)sizeof(p->Header);
    uint8_t *dst = (uint8_t *)(p + 1);
    memcpy(dst, op->Filter, l.Filter);
    dst += l.Filter;
    memcpy(dst, op->Input, l.Input);
    dst += l.Input;
    if (batch) {
        for (uint32_t i = 1; i < p->Count; ++i) {
            memcpy(dst, batch->Extra[i - 1].Input, l.Input);
            dst += l.Input;
        }
    }
    memset(dst, 0, l.Bytes - sizeof(*p) - l.Filter - p->Count * l.Input);
    return l.Bytes;
}

// Decode into driver-owned storage. Leave the original capture untouched
// until both DMA passes have completed and every requested byte agrees.
static inline int SunxiCompactDecode(const SUNXI_NPU_COMPACT *p, uint32_t bytes,
                                     SUNXI_NPU_ESCAPE_BATCH *job)
{
    if (!p || !job || bytes < sizeof(*p)) return 0;
    const SUNXI_NPU_COMPACT h = *p;
    SUNXI_COMPACT_LAYOUT l;
    if (!SunxiCompactValid(&h, bytes, &l) || h.BytesWritten || h.Sequence || h.IrqStatus || h.EventId)
        return 0;
    const uint8_t *src = (const uint8_t *)(p + 1);
    for (uint32_t i = l.Filter + h.Count * l.Input; i < bytes - sizeof(h); ++i)
        if (src[i]) return 0;

    job->Count = h.Count;
    job->First.BytesWritten = job->First.Sequence = 0;
    job->First.IrqStatus = job->First.EventId = 0;
    SUNXI_QCONV_WIDE *op = &job->First.Conv;
    op->Width = h.Width;
    op->Height = h.Height;
    op->ScaleBits = h.ScaleBits;
    op->BiasBits = h.BiasBits;
    op->InputZero = h.InputZero;
    op->FilterZero = h.FilterZero;
    op->OutputZero = h.OutputZero;
    op->ExtraChannels = h.ExtraChannels;
    memcpy(op->Filter, src, l.Filter);
    src += l.Filter;
    memcpy(op->Input, src, l.Input);
    for (uint32_t i = 1; i < h.Count; ++i)
        memcpy(job->Extra[i - 1].Input, src + i * l.Input, l.Input);
    return 1;
}

static inline int SunxiCompactComplete(SUNXI_NPU_COMPACT *p, uint32_t bytes,
                                       const SUNXI_NPU_ESCAPE_BATCH *job)
{
    SUNXI_COMPACT_LAYOUT l;
    if (!job || !SunxiCompactValid(p, bytes, &l) ||
        !SunxiCompactSameShape(p, &job->First.Conv, job->Count) ||
        !job->First.Sequence || job->First.EventId >= 30u ||
        job->First.IrqStatus != (1u << job->First.EventId) ||
        job->First.BytesWritten != l.Output * job->Count) return 0;

    uint8_t *dst = (uint8_t *)(p + 1);
    memcpy(dst, job->First.Output, l.Output);
    for (uint32_t i = 1; i < job->Count; ++i)
        memcpy(dst + i * l.Output, job->Extra[i - 1].Output, l.Output);
    p->EventId = job->First.EventId;
    p->IrqStatus = job->First.IrqStatus;
    p->BytesWritten = job->First.BytesWritten;
    p->Sequence = job->First.Sequence;
    return 1;
}

static inline int SunxiCompactReceive(const SUNXI_NPU_COMPACT *p, uint32_t bytes,
    const SUNXI_QCONV_WIDE *op, SUNXI_NPU_ESCAPE_BATCH *batch, uint8_t *single, size_t capacity,
    uint64_t requestId)
{
    SUNXI_COMPACT_LAYOUT l;
    if (!op || !SunxiCompactValid(p, bytes, &l) || p->Header.Status || p->RequestId != requestId ||
        !SunxiCompactSameShape(p, op, batch ? batch->Count : 1u) ||
        !p->Sequence || p->EventId >= 30u || p->IrqStatus != (1u << p->EventId) ||
        p->BytesWritten != l.Output * p->Count) return 0;
    const uint8_t *src = (const uint8_t *)(p + 1);
    if (batch) {
        if (batch->Count < 2u) return 0;
        memcpy(batch->First.Output, src, l.Output);
        for (uint32_t i = 1; i < batch->Count; ++i)
            memcpy(batch->Extra[i - 1].Output, src + i * l.Output, l.Output);
        batch->First.EventId = p->EventId;
        batch->First.IrqStatus = p->IrqStatus;
        batch->First.BytesWritten = p->BytesWritten;
        batch->First.Sequence = p->Sequence;
    } else {
        if (!single || capacity < l.Output) return 0;
        memcpy(single, src, l.Output);
    }
    return 1;
}

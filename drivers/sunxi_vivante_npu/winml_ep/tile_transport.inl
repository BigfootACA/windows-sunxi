/* SPDX-License-Identifier: GPL-2.0-or-later */
// Shared by the Windows EP and the CPU-only ORT regression test.
// Include once after the platform handle, InvokeEscape and NextTileRequestId.
// The platform returns zero only for a successful transport and device reply.
#include "../sunxi_npu_compact.h"

namespace sunxi {
// Compact is a negotiated transport for both wide and grouped jobs.
// Do not retry using an older opcode after submitting to the KMD.
static int SubmitCompact(SUNXI_NPU_EP_HANDLE h, const SUNXI_QCONV_WIDE *op,
                         SUNXI_NPU_ESCAPE_BATCH *batch, uint8_t *out, size_t capacity, uint32_t *sequence)
{
    SUNXI_COMPACT_PACKET packet;
    auto *p = &packet.Prefix;
    uint64_t requestId = NextTileRequestId(h);
    if (!requestId) requestId = NextTileRequestId(h);
    const uint32_t size = SunxiCompactEncode(p, static_cast<uint32_t>(sizeof(packet)), op, batch, requestId);
    if (!size || (!batch && (!out || capacity < (p->Width - 2u) * (p->Height - 2u)))) return -1;
    if (InvokeEscape(h, p, size) != 0) return -2;
    if (!SunxiCompactReceive(p, size, op, batch, out, capacity, requestId)) return -3;
    if (sequence) *sequence = p->Sequence;
    return 0;
}

bool SupportsBank(SUNXI_NPU_EP_HANDLE h, bool independent)
{
    const uint32_t flags = SUNXI_NPU_CAP_FILTER_BANK |
        (independent ? SUNXI_NPU_CAP_BANK_INPUTS : 0u);
    return h && (h->Priv.Capabilities & flags) == flags;
}

int SubmitBank(SUNXI_NPU_EP_HANDLE h, SUNXI_NPU_BANK *p)
{
    const uint32_t bytes = SunxiBankBytes(p);
    if (!bytes || !SupportsBank(h,p->Independent != 0)) return -1;
    p->Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    p->Header.Version = SUNXI_NPU_UAPI_VERSION;
    p->Header.Op = SunxiNpuEscFilterBank;
    p->Header.PayloadBytes = bytes - static_cast<uint32_t>(sizeof(p->Header));
    p->RequestId = static_cast<uint32_t>(NextTileRequestId(h));
    if (!p->RequestId) p->RequestId = static_cast<uint32_t>(NextTileRequestId(h));
    const SUNXI_NPU_BANK sent = *p;
    if (InvokeEscape(h,p,bytes) != 0) return -2;
    if (sent.RequestId != p->RequestId ||
        std::memcmp(&sent.Width,&p->Width,offsetof(SUNXI_NPU_BANK,EventId)-offsetof(SUNXI_NPU_BANK,Width)))
        return -3;
    if (p->Result == SUNXI_BANK_NO_ARENA && !p->BytesWritten && !p->EventId && !p->IrqStatus && !p->Sequence)
        return 1;
    const unsigned expected = (sent.Width-2u)*(sent.Height-2u)*sent.Tiles*sent.Filters;
    if (p->Result || p->EventId >= 30u || p->IrqStatus != (1u << p->EventId) ||
        p->BytesWritten != expected || !p->Sequence) return -3;
    return 0;
}

bool SupportsLargeBank(SUNXI_NPU_EP_HANDLE h, bool independent)
{
    const uint32_t flags = SUNXI_NPU_CAP_FILTER_BANK_LARGE |
        (independent ? SUNXI_NPU_CAP_BANK_INPUTS : 0u);
    return h && (h->Priv.Capabilities & flags) == flags;
}

bool SupportsLargeBankDyn(SUNXI_NPU_EP_HANDLE h, bool independent)
{
    const uint32_t flags = SUNXI_NPU_CAP_FILTER_BANK_LARGE | SUNXI_NPU_CAP_FILTER_BANK_DYN |
        (independent ? SUNXI_NPU_CAP_BANK_INPUTS : 0u);
    return h && (h->Priv.Capabilities & flags) == flags;
}

int SubmitLargeBank(SUNXI_NPU_EP_HANDLE h, SUNXI_NPU_BANK_LARGE *p)
{
    const uint32_t bytes = SunxiLargeBankBytes(p);
    if (!bytes || !SupportsLargeBank(h, p->Independent != 0)) return -1;
    p->Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    p->Header.Version = SUNXI_NPU_UAPI_VERSION;
    p->Header.Op = SunxiNpuEscFilterBankLarge;
    p->Header.PayloadBytes = bytes - static_cast<uint32_t>(sizeof(p->Header));
    p->RequestId = static_cast<uint32_t>(NextTileRequestId(h));
    if (!p->RequestId) p->RequestId = static_cast<uint32_t>(NextTileRequestId(h));
    const SUNXI_NPU_BANK_LARGE sent = *p;
    if (InvokeEscape(h, p, bytes) != 0) return -2;
    if (sent.RequestId != p->RequestId ||
        std::memcmp(&sent.Width, &p->Width, offsetof(SUNXI_NPU_BANK_LARGE, EventId) - offsetof(SUNXI_NPU_BANK_LARGE, Width)))
        return -3;
    if (p->Result == SUNXI_BANK_NO_ARENA && !p->BytesWritten && !p->EventId && !p->IrqStatus && !p->Sequence)
        return 1;
    const unsigned expected = (sent.Width - 2u) * (sent.Height - 2u) * sent.Tiles * sent.Filters;
    if (p->Result || p->EventId >= 30u || p->IrqStatus != (1u << p->EventId) ||
        p->BytesWritten != expected || !p->Sequence) return -3;
    return 0;
}

bool SupportsPwBank(SUNXI_NPU_EP_HANDLE h)
{
    return h && (h->Priv.Capabilities & SUNXI_NPU_CAP_POINTWISE_BANK) != 0u;
}

bool SupportsPwInt16Multi(SUNXI_NPU_EP_HANDLE h)
{
    const uint32_t flags = SUNXI_NPU_CAP_POINTWISE_BANK | SUNXI_NPU_CAP_PW_INT16_MULTI;
    return h && (h->Priv.Capabilities & flags) == flags;
}

bool SupportsConv3x3Multi(SUNXI_NPU_EP_HANDLE h)
{
    const uint32_t flags = SUNXI_NPU_CAP_POINTWISE_BANK | SUNXI_NPU_CAP_PW_INT16_MULTI |
                           SUNXI_NPU_CAP_CONV3X3_MULTI;
    return h && (h->Priv.Capabilities & flags) == flags;
}

bool SupportsLarge3x3(SUNXI_NPU_EP_HANDLE h)
{
    const uint32_t flags = SUNXI_NPU_CAP_FILTER_BANK_LARGE | SUNXI_NPU_CAP_FILTER_BANK_DYN |
                           SUNXI_NPU_CAP_LARGE_3X3;
    return h && (h->Priv.Capabilities & flags) == flags;
}

int SubmitPwBank(SUNXI_NPU_EP_HANDLE h, SUNXI_NPU_PW_BANK *p)
{
    const uint32_t bytes = SunxiPwBankBytes(p);
    if (!bytes || !SupportsPwBank(h)) return -1;
    if ((p->Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) && !SupportsPwInt16Multi(h)) return -1;
    if ((p->Flags & SUNXI_PW_BANK_FLAG_K3X3) && !SupportsConv3x3Multi(h)) return -1;
    p->Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    p->Header.Version = SUNXI_NPU_UAPI_VERSION;
    p->Header.Op = SunxiNpuEscPointwiseBank;
    p->Header.PayloadBytes = bytes - static_cast<uint32_t>(sizeof(p->Header));
    p->RequestId = static_cast<uint32_t>(NextTileRequestId(h));
    if (!p->RequestId) p->RequestId = static_cast<uint32_t>(NextTileRequestId(h));
    const SUNXI_NPU_PW_BANK sent = *p;
    if (InvokeEscape(h, p, bytes) != 0) return -2;
    if (sent.RequestId != p->RequestId ||
        std::memcmp(&sent.Width, &p->Width, offsetof(SUNXI_NPU_PW_BANK, EventId) - offsetof(SUNXI_NPU_PW_BANK, Width)))
        return -3;
    if (p->Result == SUNXI_BANK_NO_ARENA && !p->BytesWritten && !p->EventId && !p->IrqStatus && !p->Sequence)
        return 1;
    const unsigned expected = (sent.Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI)
        ? (SunxiPwBankOutW(&sent) * SunxiPwBankOutH(&sent) * static_cast<unsigned>(sent.Filters) * 2u)
        : (static_cast<unsigned>(sent.Width) * sent.Height * sent.Filters * SunxiPwBankTiles(&sent));
    if (p->Result || p->EventId >= 30u || p->IrqStatus != (1u << p->EventId) ||
        p->BytesWritten != expected || !p->Sequence) return -3;
    return 0;
}

bool SupportsTileBatch(SUNXI_NPU_EP_HANDLE h)
{
    return h && (h->Priv.Capabilities & SUNXI_NPU_CAP_TILE_BATCH) != 0;
}

int SubmitTiles(SUNXI_NPU_EP_HANDLE h, SUNXI_NPU_ESCAPE_BATCH &packet)
{
    if (!SupportsTileBatch(h)) return SUNXI_EP_UNSUPPORTED;
    auto &job = packet.First;
    const uint32_t count = packet.Count;
    const uint32_t size = SunxiBatchPacketBytes(count);
    if (!size || count > SunxiBatchLimit(&job.Conv)) return -1;
    if (h->Priv.Capabilities & SUNXI_NPU_CAP_COMPACT_TILES) {
        job.Sequence = job.BytesWritten = job.EventId = job.IrqStatus = 0;
        return SubmitCompact(h, &job.Conv, &packet, nullptr, 0, nullptr);
    }
    const uint32_t expected = count * (job.Conv.Width - 2u) * (job.Conv.Height - 2u);
    job.Header = {};
    job.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    job.Header.Version = SUNXI_NPU_UAPI_VERSION;
    job.Header.Op = SunxiNpuEscTileBatch;
    job.Header.PayloadBytes = static_cast<uint32_t>(size - sizeof(job.Header));
    job.BytesWritten = job.Sequence = job.IrqStatus = job.EventId = 0;
    if (InvokeEscape(h, &packet, size) != 0) return -2;
    if (packet.Count != count || !job.Sequence || job.EventId >= 30 ||
        job.IrqStatus != (1u << job.EventId) || job.BytesWritten != expected) return -3;
    return 0;
}
} // namespace sunxi

template<class Packet, class Tile>
static int SubmitTile(SUNXI_NPU_EP_HANDLE h, const Tile *conv, uint8_t *output,
                      size_t capacity, uint32_t *sequence, unsigned limit, unsigned code)
{
    if (sequence) *sequence = 0;
    if (!h || !conv || !output || conv->Width < 3 || conv->Width > SUNXI_QCONV_MAX_SIDE ||
        conv->Height < 3 || conv->Height > SUNXI_QCONV_MAX_SIDE ||
        SUNXI_QCONV_CHANNELS(conv) > limit ||
        conv->Width * conv->Height * SUNXI_QCONV_CHANNELS(conv) > SUNXI_QCONV_MAX_INPUT) return -1;
    const uint32_t bytes = (conv->Width - 2) * (conv->Height - 2);
    if (capacity < bytes) return -1;
    if (!(h->Priv.Capabilities & SUNXI_NPU_CAP_QCONV3)) return SUNXI_EP_UNSUPPORTED;
    Packet job = {};
    job.Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
    job.Header.Version = SUNXI_NPU_UAPI_VERSION;
    job.Header.Op = code;
    job.Header.PayloadBytes = sizeof(job) - sizeof(job.Header);
    job.Conv = *conv;
    if (InvokeEscape(h, &job, sizeof(job)) != 0) return -2;
    if (!job.Sequence || job.EventId >= 30 || job.IrqStatus != (1u << job.EventId) ||
        job.BytesWritten != bytes) return -3;
    memcpy(output, job.Output, bytes);
    if (sequence) *sequence = job.Sequence;
    return 0;
}

extern "C" {

SUNXI_EP_API int SunxiNpuEpRunQConv3(SUNXI_NPU_EP_HANDLE h, const SUNXI_QCONV3 *conv,
    uint8_t *output, size_t capacity, uint32_t *sequence)
{
    return SubmitTile<SUNXI_NPU_ESCAPE_QCONV3>(h, conv, output, capacity, sequence,
        SUNXI_QCONV_MAX_CHANNELS, SunxiNpuEscQConv3);
}

SUNXI_EP_API int SunxiNpuEpRunWide(SUNXI_NPU_EP_HANDLE h, const SUNXI_QCONV_WIDE *conv,
    uint8_t *output, size_t capacity, uint32_t *sequence)
{
    if (sequence) *sequence = 0;
    if (!h || !conv) return -1;
    if (h->Priv.Capabilities & SUNXI_NPU_CAP_COMPACT_TILES)
        return sunxi::SubmitCompact(h, conv, nullptr, output, capacity, sequence);
    if (!(h->Priv.Capabilities & SUNXI_NPU_CAP_WIDE)) {
        if (SUNXI_QCONV_CHANNELS(conv) > SUNXI_QCONV_MAX_CHANNELS) return SUNXI_EP_UNSUPPORTED;
        SUNXI_QCONV3 legacy = {};
        memcpy(&legacy, conv, offsetof(SUNXI_QCONV3, Input));
        memcpy(legacy.Input, conv->Input, sizeof(legacy.Input));
        return SunxiNpuEpRunQConv3(h, &legacy, output, capacity, sequence);
    }
    return SubmitTile<SUNXI_NPU_ESCAPE_WIDE>(h, conv, output, capacity, sequence,
        SUNXI_WIDE_CHANNELS, SunxiNpuEscWide);
}

} // extern "C"

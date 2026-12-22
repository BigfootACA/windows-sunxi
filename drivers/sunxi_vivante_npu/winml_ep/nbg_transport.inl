/* SPDX-License-Identifier: GPL-2.0-or-later */
// Include inside extern "C", after the EP handle and InvokeEscape.
// No user pointers or binding descriptors are sent to the kernel.
SUNXI_EP_API int SunxiNpuEpQueryGraphStats(SUNXI_NPU_EP_HANDLE h, SUNXI_NPU_NBG_STATS *out)
{
    if (!h || !out) return -1;
    const std::lock_guard<std::mutex> hold(h->Graph.lock);
    *out = h->Graph.stats;
    return 0;
}

SUNXI_EP_API int SunxiNpuEpRunNbgTensors(SUNXI_NPU_EP_HANDLE h,
    const uint8_t *model, size_t modelBytes, const SUNXI_NBG_INPUT *inputs, uint32_t inputCount,
    const SUNXI_NBG_OUTPUT *outputs, uint32_t outputCount, uint32_t *sequence)
{
    if (sequence) *sequence = 0;
    if (!h || !model || !modelBytes || modelBytes > VIP_NBG_MAX_BLOB || !inputs || !outputs ||
        !inputCount || inputCount > VIP_NBG_MAX_PORTS || !outputCount || outputCount > VIP_NBG_MAX_PORTS)
        return -1;
    if (!(h->Priv.Capabilities & SUNXI_NPU_CAP_NBG_GRAPH)) return SUNXI_EP_UNSUPPORTED;
    SUNXI_NBG_INPUT src[VIP_NBG_MAX_PORTS];
    SUNXI_NBG_OUTPUT dst[VIP_NBG_MAX_PORTS];
    size_t in = 0, out = 0;
    for (uint32_t i = 0; i < inputCount; ++i) {
        src[i] = inputs[i];
        if (!src[i].Data || !src[i].Bytes || src[i].Bytes > VIP_LARGE_IN_MAX - in ||
            reinterpret_cast<uintptr_t>(src[i].Data) > UINTPTR_MAX - src[i].Bytes) return -1;
        in += src[i].Bytes;
    }
    for (uint32_t i = 0; i < outputCount; ++i) {
        dst[i] = outputs[i];
        const uintptr_t begin = reinterpret_cast<uintptr_t>(dst[i].Data);
        if (!begin || !dst[i].Bytes || dst[i].Bytes > VIP_LARGE_OUT_MAX - out ||
            begin > UINTPTR_MAX - dst[i].Bytes) return -1;
        for (uint32_t j = 0; j < i; ++j) {
            const uintptr_t other = reinterpret_cast<uintptr_t>(dst[j].Data);
            if (begin < other + dst[j].Bytes && other < begin + dst[i].Bytes) return -1;
        }
        out += dst[i].Bytes;
    }
    const bool reuse = (h->Priv.Capabilities & SUNXI_NPU_CAP_NBG_REUSE) != 0;
    auto &cache = h->Graph;
    const std::lock_guard<std::mutex> hold(cache.lock);
    const bool hit = reuse && cache.generation && cache.bytes == modelBytes &&
                     cache.model && !std::memcmp(cache.model.get(), model, modelBytes);
    const size_t prefix = reuse ? sizeof(SUNXI_NPU_ESCAPE_REUSE) : sizeof(SUNXI_NPU_ESCAPE_GRAPH);
    std::unique_ptr<uint8_t[]> snapshot;
    if (!hit) {
        // Legacy drivers consume the snapshot in place in their wire packet.
        const size_t storage = reuse ? modelBytes : prefix + modelBytes + in + out;
        snapshot.reset(new (std::nothrow) uint8_t[storage]());
        if (!snapshot) return -2;
        std::memcpy(snapshot.get() + (reuse ? 0u : prefix), model, modelBytes);
    }
    const uint8_t *verified = hit ? cache.model.get() : snapshot.get() + (reuse ? 0u : prefix);
    VIP_NBG_INFO info = {};
    if (!VipNbgReadInfo(verified, modelBytes, &info) || info.Target != h->Priv.CustomerId ||
        info.Version < 0x1001e || info.Inputs != inputCount || info.Outputs != outputCount ||
        info.InputBytes != in || info.OutputBytes != out) return -1;
    if (info.Large && !(h->Priv.Capabilities & SUNXI_NPU_CAP_NBG_LARGE))
        return SUNXI_EP_UNSUPPORTED;
    const bool extended = VipNbgNeedsPorts(&info);
    if (extended && !(h->Priv.Capabilities & SUNXI_NPU_CAP_NBG_TENSORS))
        return SUNXI_EP_UNSUPPORTED;
    for (uint32_t i = 0; i < outputCount; ++i)
        if (dst[i].Bytes != info.Out[i].Bytes) return -1;
    for (uint32_t i = 0; i < inputCount; ++i)
        if (src[i].Bytes != info.In[i].Bytes) return -1;

    const uint32_t code = reuse ? SunxiNpuEscNbgReuse :
        extended ? SunxiNpuEscNbgTensors : SunxiNpuEscRunNbg;
    // The only two-packet case is an explicit pre-dispatch cache miss.
    // A transport error, denial or ambiguous response must never be retried.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const uint64_t generation = hit && !attempt ? cache.generation : 0;
        const size_t upload = generation ? 0 : modelBytes;
        const size_t total = prefix + upload + in + out;
        std::unique_ptr<uint8_t[]> packet;
        if (reuse) packet.reset(new (std::nothrow) uint8_t[total]());
        else packet = std::move(snapshot);
        if (!packet) return -2;
        auto *job = reinterpret_cast<SUNXI_NPU_ESCAPE_GRAPH *>(packet.get());
        auto *ref = reuse ? reinterpret_cast<SUNXI_NPU_ESCAPE_REUSE *>(packet.get()) : nullptr;
        uint64_t requestId = 0;
        if (ref) {
            if (!++cache.request) ++cache.request;
            requestId = ref->RequestId = cache.request;
            ref->Generation = generation;
        }
        job->Header.Magic = SUNXI_NPU_ESCAPE_MAGIC;
        job->Header.Version = SUNXI_NPU_UAPI_VERSION;
        job->Header.Op = code;
        job->Header.PayloadBytes = static_cast<uint32_t>(total - sizeof(job->Header));
        job->ModelBytes = static_cast<uint32_t>(upload);
        job->InputBytes = info.InputBytes;
        job->OutputBytes = info.OutputBytes;
        uint8_t *next = packet.get() + prefix;
        if (upload) {
            if (reuse) std::memcpy(next,verified,upload);
            next += upload;
        }
        for (uint32_t i = 0; i < inputCount; ++i) {
            std::memcpy(next,src[i].Data,src[i].Bytes);
            next += src[i].Bytes;
        }
        if (upload) ++cache.stats.Uploads;
        else ++cache.stats.References;
        cache.stats.PacketBytes += total;
        const auto st = InvokeEscape(h, job, static_cast<uint32_t>(total));
        if (st != 0) {
            if (reuse) cache.clear();
            return static_cast<int>(st);
        }
        const bool envelope = job->Header.Op == code && !job->Header.Reserved && !job->Reserved &&
            job->ModelBytes == upload && job->InputBytes == in && job->OutputBytes == out &&
            (!ref || (ref->RequestId == requestId && !ref->Reserved));
        if (envelope && ref && ref->Reply == SUNXI_NBG_REUSE_NEED_MODEL &&
            generation && !attempt && ref->Generation == generation && !job->EventId &&
            !job->IrqStatus && !job->BytesWritten && !job->Sequence) {
            ++cache.stats.Misses;
            cache.generation = 0;
            continue;
        }
        if (!envelope || !job->Sequence || job->EventId >= 30 ||
            job->IrqStatus != (1u << job->EventId) || job->BytesWritten != out ||
            (ref && (ref->Reply != SUNXI_NBG_REUSE_DONE ||
                     (generation && generation != ref->Generation)))) {
            if (reuse) cache.clear();
            return -3;
        }
        if (ref) {
            if (generation) ++cache.stats.Hits;
            if (ref->Generation) {
                if (snapshot) cache.model = std::move(snapshot);
                cache.bytes = modelBytes;
                cache.generation = ref->Generation;
            } else cache.clear();
        }
        for (uint32_t i = 0; i < outputCount; ++i) {
            std::memcpy(dst[i].Data, next, dst[i].Bytes);
            next += dst[i].Bytes;
        }
        if (sequence) *sequence = job->Sequence;
        return 0;
    }
    return -3;
}

SUNXI_EP_API int SunxiNpuEpRunNbg(SUNXI_NPU_EP_HANDLE h, const uint8_t *model,
    size_t modelBytes, const void *input, size_t inputBytes, void *output, size_t outputBytes,
    uint32_t *sequence)
{
    const SUNXI_NBG_INPUT src = {input, inputBytes};
    const SUNXI_NBG_OUTPUT dst = {output, outputBytes};
    return SunxiNpuEpRunNbgTensors(h, model, modelBytes, &src, 1, &dst, 1, sequence);
}

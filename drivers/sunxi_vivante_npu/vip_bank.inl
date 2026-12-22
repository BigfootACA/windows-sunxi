/* SPDX-License-Identifier: GPL-2.0-or-later */
// Under HwLock. The CPU writes only into the graph's transient input
// window. All three ranges are read-only through the device MMU.
#define BANK_DESC VIP_NBG_INPUT
#define BANK_COEFF (BANK_DESC + 0x4000u)
#define BANK_INPUT (BANK_COEFF + 0x8000u)
#define BANK_JOBS (SUNXI_BANK_FILTERS * SUNXI_BATCH_MAX)
#if BANK_DESC + BANK_JOBS * 192u > BANK_COEFF || BANK_COEFF + SUNXI_BANK_FILTERS * 4096u > BANK_INPUT || \
    BANK_INPUT + BANK_JOBS * SUNXI_QCONV_MAX_INPUT > VIP_NBG_OUTPUT || \
    BANK_JOBS * 1024u > VIP_NBG_IO_MAX || BANK_JOBS * 24u + 128u > VIP_DESC_OFFSET - VIP_CMD_OFFSET
#error Invalid VIP filter bank layout
#endif

bool Vip83StageBank(void *graph, const SUNXI_NPU_BANK *p, const uint8_t *payload,
                    SUNXI_QCONV_WIDE *tmp, uint32_t *encoded)
{
    if (!graph || !payload || !tmp || !encoded || !SunxiBankBytes(p)) return false;
    uint8_t *base = (uint8_t *)graph;
    const unsigned pixels = p->Width * p->Height * p->Depth;
    const unsigned weights = 9u * p->Depth;
    tmp->Width = p->Width;
    tmp->Height = p->Height;
    tmp->InputZero = p->InputZero;
    tmp->OutputZero = p->OutputZero;
    tmp->ExtraChannels = (uint8_t)(p->Depth - 1u);
    tmp->FilterZero = 128;
    for (unsigned f = 0; f < p->Filters; ++f) {
        tmp->ScaleBits = p->Scale[f];
        tmp->BiasBits = p->Bias[f];
        if (!Vip83OutputBytesLarge(tmp)) return false;
        memcpy(tmp->Filter,payload + f*weights,weights);
        const unsigned coeff = BANK_COEFF + f*4096u;
        // Build in cacheable memory, then stream contiguous cache lines.
        BuildCoefficients(encoded,tmp);
        memcpy(base+coeff,encoded,(2u+(encoded[7]+511u)/512u)*64u);
        uint32_t desc[48];
        BuildDescriptor(desc,tmp);
        desc[5] = (VIP_NBG_GRAPH_VA + coeff) >> 6;
        for (unsigned t = 0; t < p->Tiles; ++t) {
            const unsigned slot = f*p->Tiles+t;
            desc[6] = VIP_NBG_GRAPH_VA + BANK_INPUT + (p->Independent ? slot : t)*SUNXI_QCONV_MAX_INPUT;
            desc[7] = VIP_NBG_GRAPH_VA + VIP_NBG_OUTPUT + slot*1024u;
            memcpy(base + BANK_DESC + slot*192u,desc,sizeof(desc));
        }
    }
    const uint8_t *src = payload + p->Filters*weights;
    for (unsigned t = 0; t < SunxiBankInputs(p); ++t) {
        uint8_t *dst = base + BANK_INPUT + t*SUNXI_QCONV_MAX_INPUT;
        memcpy(dst,src + t*pixels,pixels);
        if (p->Depth == 1 && p->Height <= 6)
            memset(dst + pixels,p->InputZero,p->Width * (8u-p->Height));
    }
    return true;
}

uint32_t Vip83LaunchBank(void *arena, void *graph, const SUNXI_NPU_BANK *p, uint32_t eventId, uint8_t poison)
{
    if (!arena || !graph || eventId >= 30u || !SunxiBankBytes(p)) return 0;
    uint32_t *cmd = (uint32_t *)((uint8_t *)arena + VIP_CMD_OFFSET);
    uint32_t *cursor = cmd;
    const unsigned jobs = p->Tiles * p->Filters;
    const unsigned n = (p->Width-2u)*(p->Height-2u);
    for (unsigned i = 0; i < jobs; ++i) {
        if (poison) memset((uint8_t *)graph + VIP_NBG_OUTPUT + i*1024u,poison,n);
        State(&cursor,0x3930u,0x0493e040u);
        State(&cursor,0x3968u,0x00451440u);
        const unsigned addr = VIP_NBG_GRAPH_VA + BANK_DESC + i*192u;
        State(&cursor,0x10a0u,addr | (i+1u < jobs ? 1u : 0u));
    }
    State(&cursor,0x10a4u,0u);
    return Finish(cmd,cursor,eventId);
}

// Only full aligned words are sampled as words in verify mode. For normal
// single-pass readbacks after cache invalidation + barrier, use memcpy so the
// compiler can emit vectorized loads/stores on cached graph memory.
bool Vip83ReadResult(const volatile uint8_t *src, uint8_t *dst, unsigned n, bool verify)
{
    if (!verify) {
        if (n) memcpy(dst, (const void *)src, n);
        return true;
    }
    unsigned j = 0;
    if (((size_t)src & 7u) == 0) {
        const volatile uint64_t *words = (const volatile uint64_t *)src;
        for (; n-j >= 8u; j += 8u) {
            const uint64_t value = words[j/8u];
            uint64_t expected;
            memcpy(&expected,dst+j,sizeof(expected));
            if (value != expected) return false;
        }
    }
    for (; j < n; ++j) {
        const uint8_t value = src[j];
        if (dst[j] != value) return false;
    }
    return true;
}

bool Vip83ReadBank(const void *graph, const SUNXI_NPU_BANK *p, uint8_t *saved, bool verify)
{
    if (!graph || !saved || !SunxiBankBytes(p)) return false;
    const unsigned n = (p->Width-2u)*(p->Height-2u);
    for (unsigned i = 0; i < (unsigned)p->Tiles * p->Filters; ++i) {
        const volatile uint8_t *src = (const volatile uint8_t *)graph + VIP_NBG_OUTPUT + i*1024u;
        if (!Vip83ReadResult(src,saved+i*n,n,verify)) return false;
    }
    return true;
}

// Extended filter bank inside VIP_NBG_INPUT (256 KiB RO) + VIP_NBG_OUTPUT (256 KiB RW)
// using dynamic layout sized to actual job count (up to 768 jobs, 256B-aligned output slots):
//   [VIP_NBG_INPUT .. descOff)          command stream (jobs * 24 + 128, 64B aligned)
//   [descOff .. dataOff)                descriptors (jobs * 192, 64B aligned)
//   [dataOff .. VIP_NBG_OUTPUT)         tightly packed 64B-aligned coeffs + inputs
//   [VIP_NBG_OUTPUT .. +256 KiB)        256B-aligned output slots (jobs * outStride)
#define LARGE_BANK_CMD VIP_NBG_INPUT
#if VIP_NBG_OUTPUT - VIP_NBG_INPUT != SUNXI_LARGE_BANK_INPUT_BYTES || \
    VIP_NBG_IO_MAX != SUNXI_LARGE_BANK_OUTPUT_BYTES
#error Invalid VIP large filter bank window
#endif

static uint64_t VipHashWeights(const uint8_t *w, unsigned n, uint8_t is1x1)
{
    uint64_t h = 14695981039346656037ULL ^ ((uint64_t)n << 1) ^ is1x1;
    unsigned i = 0;
    for (; i + 8u <= n; i += 8u) {
        uint64_t v;
        memcpy(&v, w + i, sizeof(v));
        h ^= v;
        h *= 1099511628211ULL;
    }
    for (; i < n; ++i) {
        h ^= w[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int BuildCoefficients1x1(uint32_t *data, const uint8_t *weights, unsigned depth,
                                uint8_t inputZero, uint32_t biasBits);
static unsigned BuildCoefficientsMulti(uint32_t *data, unsigned maxWords,
                                       const uint8_t *weights, unsigned nf, unsigned taps,
                                       bool depthwise, unsigned groupSize,
                                       uint8_t inputZero, const uint32_t *biases);

// Lookup or encode a V83 coefficient stream, writing cbytes into dst + cursor.
// Exact raw-byte memcmp guarantees zero hash-collision risk.
static bool VipStageCoeffCached(VIP_BANK_COEFF_CACHE *cache, uint8_t *dst, unsigned limit,
                                unsigned *cursor, const uint8_t *weights, unsigned rawBytes,
                                bool is1x1, uint8_t inputZero, uint32_t biasBits,
                                SUNXI_QCONV_WIDE *tmp, uint32_t *encoded)
{
    if (cache && rawBytes <= SUNXI_WIDE_WEIGHTS) {
        const uint64_t hash = VipHashWeights(weights, rawBytes, is1x1 ? 1u : 0u);
        const unsigned mask = VIP_COEFF_BANK_SLOTS - 1u;
        unsigned slot = (unsigned)(hash & mask);
        for (unsigned probe = 0; probe < 8u; ++probe) {
            const VIP_BANK_COEFF_ENTRY *e = &cache->Table[(slot + probe) & mask];
            if (!e->Valid) break;
            if (e->Hash == hash && e->RawBytes == rawBytes && e->Is1x1 == (is1x1 ? 1u : 0u) &&
                memcmp(cache->RawPool + e->RawOff, weights, rawBytes) == 0) {
                const unsigned cbytes = e->EncBytes;
                if (*cursor + cbytes > limit) return false;
                uint8_t *out = dst + *cursor;
                memcpy(out, cache->EncPool + e->EncOff, cbytes);
                const uint32_t cb = biasBits + (uint32_t)(e->WeightSum * (128 - (int)inputZero));
                memcpy(out + (unsigned)e->BiasBlock * 64u, &cb, sizeof(cb));
                *cursor += cbytes;
                return true;
            }
        }
        int wsum;
        if (is1x1) {
            wsum = BuildCoefficients1x1(encoded, weights, rawBytes, inputZero, biasBits);
        } else {
            tmp->InputZero = inputZero;
            tmp->BiasBits = biasBits;
            memcpy(tmp->Filter, weights, rawBytes);
            wsum = BuildCoefficients(encoded, tmp);
        }
        const unsigned biasBlock = 1u + (encoded[7] + 511u) / 512u;
        const unsigned cbytes = (biasBlock + 1u) * 64u;
        if (*cursor + cbytes > limit) return false;
        memcpy(dst + *cursor, encoded, cbytes);
        *cursor += cbytes;

        if (cache->Entries >= (VIP_COEFF_BANK_SLOTS * 3u) / 4u ||
            cache->RawUsed + rawBytes > VIP_COEFF_BANK_RAW_BYTES ||
            cache->EncUsed + cbytes > VIP_COEFF_BANK_ENC_BYTES) {
            memset(cache->Table, 0, sizeof(cache->Table));
            memset(cache->MultiTable, 0, sizeof(cache->MultiTable));
            cache->RawUsed = 0;
            cache->EncUsed = 0;
            cache->Entries = 0;
            cache->MultiEntries = 0;
        }
        for (unsigned probe = 0; probe < 8u; ++probe) {
            VIP_BANK_COEFF_ENTRY *e = &cache->Table[(slot + probe) & mask];
            if (!e->Valid) {
                e->Hash = hash;
                e->RawOff = cache->RawUsed;
                e->EncOff = cache->EncUsed;
                e->WeightSum = wsum;
                e->RawBytes = (uint16_t)rawBytes;
                e->EncBytes = (uint16_t)cbytes;
                e->BiasBlock = (uint8_t)biasBlock;
                e->Is1x1 = is1x1 ? 1u : 0u;
                e->Valid = 1u;
                memcpy(cache->RawPool + e->RawOff, weights, rawBytes);
                memcpy(cache->EncPool + e->EncOff, encoded, cbytes);
                cache->RawUsed += rawBytes;
                cache->EncUsed += cbytes;
                ++cache->Entries;
                break;
            }
        }
        return true;
    }

    if (is1x1) {
        (void)BuildCoefficients1x1(encoded, weights, rawBytes, inputZero, biasBits);
    } else {
        tmp->InputZero = inputZero;
        tmp->BiasBits = biasBits;
        memcpy(tmp->Filter, weights, rawBytes);
        (void)BuildCoefficients(encoded, tmp);
    }
    const unsigned cbytes = (2u + (encoded[7] + 511u) / 512u) * 64u;
    if (*cursor + cbytes > limit) return false;
    memcpy(dst + *cursor, encoded, cbytes);
    *cursor += cbytes;
    return true;
}

static bool VipStageCoeffMultiCached(VIP_BANK_COEFF_CACHE *cache, uint8_t *dst, unsigned limit,
                                     unsigned *cursor, const uint8_t *weights, unsigned nf,
                                     unsigned taps, bool depthwise, unsigned groupSize,
                                     uint8_t inputZero, const uint32_t *biases)
{
    const unsigned wBytes = nf * taps;
    const unsigned bBytes = nf * 4u;
    const unsigned rawBytes = wBytes + bBytes;
    const uint8_t dwFlag = depthwise ? 1u : 0u;
    if (cache) {
        uint64_t hash = VipHashWeights(weights, wBytes, 2u);
        hash ^= VipHashWeights((const uint8_t *)biases, bBytes, 3u) * 1099511628211ULL;
        hash ^= ((uint64_t)nf << 40) ^ ((uint64_t)taps << 24) ^
                ((uint64_t)groupSize << 16) ^ ((uint64_t)inputZero << 8) ^ dwFlag;
        hash *= 1099511628211ULL;
        const unsigned mask = VIP_COEFF_MULTI_SLOTS - 1u;
        const unsigned slot = (unsigned)(hash & mask);
        for (unsigned probe = 0; probe < 8u; ++probe) {
            const VIP_BANK_MULTI_ENTRY *e = &cache->MultiTable[(slot + probe) & mask];
            if (!e->Valid) break;
            if (e->Hash == hash && e->RawBytes == rawBytes && e->Taps == taps &&
                e->Filters == nf && e->GroupSize == groupSize && e->InputZero == inputZero &&
                e->Depthwise == dwFlag &&
                memcmp(cache->RawPool + e->RawOff, weights, wBytes) == 0 &&
                memcmp(cache->RawPool + e->RawOff + wBytes, biases, bBytes) == 0) {
                if (*cursor + e->EncBytes > limit) return false;
                memcpy(dst + *cursor, cache->EncPool + e->EncOff, e->EncBytes);
                *cursor += e->EncBytes;
                return true;
            }
        }
        const unsigned blocks = (taps + 8u) / 9u;
        const unsigned maxCoreKernels = (nf + 7u) / 8u;
        const unsigned maxCoreBits = (2u + maxCoreKernels * 9u * blocks + 5u) * 12u;
        const unsigned nCores = nf < 8u ? nf : 8u;
        const unsigned encWorst = 64u + nCores * ((maxCoreBits + 511u) / 512u) * 64u +
                                  ((bBytes + 63u) / 64u) * 64u + 256u;
        const unsigned encAligned = (cache->EncUsed + 3u) & ~3u;
        if (cache->MultiEntries >= (VIP_COEFF_MULTI_SLOTS * 3u) / 4u ||
            cache->RawUsed + rawBytes > VIP_COEFF_BANK_RAW_BYTES ||
            encAligned + encWorst > VIP_COEFF_BANK_ENC_BYTES) {
            memset(cache->Table, 0, sizeof(cache->Table));
            memset(cache->MultiTable, 0, sizeof(cache->MultiTable));
            cache->RawUsed = 0;
            cache->EncUsed = 0;
            cache->Entries = 0;
            cache->MultiEntries = 0;
        }
        const unsigned encOff = (cache->EncUsed + 3u) & ~3u;
        if (rawBytes <= VIP_COEFF_BANK_RAW_BYTES && encOff + encWorst <= VIP_COEFF_BANK_ENC_BYTES) {
            const unsigned coeffBytes = BuildCoefficientsMulti(
                (uint32_t *)(cache->EncPool + encOff),
                (VIP_COEFF_BANK_ENC_BYTES - encOff) / 4u,
                weights, nf, taps, depthwise, groupSize, inputZero, biases);
            if (!coeffBytes) return false;
            const unsigned cbytes = coeffBytes + 256u;
            if (encOff + cbytes > VIP_COEFF_BANK_ENC_BYTES || *cursor + cbytes > limit) return false;
            memcpy(dst + *cursor, cache->EncPool + encOff, cbytes);
            *cursor += cbytes;
            for (unsigned probe = 0; probe < 8u; ++probe) {
                VIP_BANK_MULTI_ENTRY *e = &cache->MultiTable[(slot + probe) & mask];
                if (!e->Valid) {
                    e->Hash = hash;
                    e->RawOff = cache->RawUsed;
                    e->EncOff = encOff;
                    e->RawBytes = rawBytes;
                    e->EncBytes = cbytes;
                    e->Taps = (uint16_t)taps;
                    e->Filters = (uint8_t)nf;
                    e->GroupSize = (uint8_t)groupSize;
                    e->InputZero = inputZero;
                    e->Depthwise = dwFlag;
                    e->Valid = 1u;
                    memcpy(cache->RawPool + e->RawOff, weights, wBytes);
                    memcpy(cache->RawPool + e->RawOff + wBytes, biases, bBytes);
                    cache->RawUsed += rawBytes;
                    cache->EncUsed = encOff + cbytes;
                    ++cache->MultiEntries;
                    break;
                }
            }
            return true;
        }
    }
    if (*cursor >= limit) return false;
    const unsigned coeffBytes = BuildCoefficientsMulti(
        (uint32_t *)(dst + *cursor), (limit - *cursor) / 4u,
        weights, nf, taps, depthwise, groupSize, inputZero, biases);
    if (!coeffBytes) return false;
    const unsigned cbytes = coeffBytes + 256u;
    if (*cursor + cbytes > limit) return false;
    *cursor += cbytes;
    return true;
}

uint32_t Vip83StageBankLarge(void *graph, const SUNXI_NPU_BANK_LARGE *p, const uint8_t *payload,
                             SUNXI_QCONV_WIDE *tmp, uint32_t *encoded, VIP_BANK_COEFF_CACHE *cache)
{
    if (!graph || !payload || !tmp || !encoded || !SunxiLargeBankBytes(p)) return 0;
    uint8_t *base = (uint8_t *)graph;
    const unsigned jobs = (unsigned)p->Filters * p->Tiles;
    const unsigned descOff = LARGE_BANK_CMD + SunxiLargeBankCmdBytes(jobs);
    const unsigned dataOff = descOff + SunxiLargeBankDescBytes(jobs);
    const unsigned outStride = SunxiLargeBankOutStride(p);
    const unsigned pixels = p->Width * p->Height * p->Depth;
    const unsigned pad = (p->Depth == 1u && p->Height <= 6u) ? p->Width * (8u - p->Height) : 0u;
    const unsigned tileStride = (pixels + pad + 63u) & ~63u;
    const unsigned weights = 9u * p->Depth;
    const unsigned inputCount = SunxiLargeBankInputs(p);
    tmp->Width = p->Width;
    tmp->Height = p->Height;
    tmp->InputZero = p->InputZero;
    tmp->OutputZero = p->OutputZero;
    tmp->ExtraChannels = (uint8_t)(p->Depth - 1u);
    tmp->FilterZero = 128;

    unsigned coeffOff[SUNXI_LARGE_BANK_FILTERS];
    unsigned cursor = dataOff;
    for (unsigned f = 0; f < p->Filters; ++f) {
        tmp->ScaleBits = p->Scale[f];
        tmp->BiasBits = p->Bias[f];
        if (!Vip83OutputBytesLarge(tmp)) return 0;
        coeffOff[f] = cursor;
        if (!VipStageCoeffCached(cache, base, VIP_NBG_OUTPUT, &cursor,
                                 payload + f * weights, weights, false,
                                 p->InputZero, p->Bias[f], tmp, encoded))
            return 0;
    }
    const unsigned inputBase = cursor;
    const unsigned endOff = inputBase + inputCount * tileStride;
    if ((uint64_t)inputBase + (uint64_t)inputCount * tileStride > VIP_NBG_OUTPUT) return 0;

    const uint8_t *src = payload + p->Filters * weights;
    for (unsigned t = 0; t < inputCount; ++t) {
        uint8_t *dst = base + inputBase + t * tileStride;
        memcpy(dst, src + t * pixels, pixels);
        if (pad) memset(dst + pixels, p->InputZero, pad);
    }

    for (unsigned f = 0; f < p->Filters; ++f) {
        tmp->ScaleBits = p->Scale[f];
        tmp->BiasBits = p->Bias[f];
        uint32_t desc[48];
        BuildDescriptor(desc, tmp);
        desc[5] = (VIP_NBG_GRAPH_VA + coeffOff[f]) >> 6;
        for (unsigned t = 0; t < p->Tiles; ++t) {
            const unsigned slot = f * p->Tiles + t;
            desc[6] = VIP_NBG_GRAPH_VA + inputBase + (p->Independent ? slot : t) * tileStride;
            desc[7] = VIP_NBG_GRAPH_VA + VIP_NBG_OUTPUT + slot * outStride;
            memcpy(base + descOff + slot * 192u, desc, sizeof(desc));
        }
    }
    return endOff - LARGE_BANK_CMD;
}

uint32_t Vip83LaunchBankLarge(void *graph, uint32_t *cmdScratch, const SUNXI_NPU_BANK_LARGE *p, uint32_t eventId, uint8_t poison)
{
    if (!graph || eventId >= 30u || !SunxiLargeBankBytes(p)) return 0;
    uint32_t *cmd = cmdScratch ? cmdScratch : (uint32_t *)((uint8_t *)graph + LARGE_BANK_CMD);
    uint32_t *cursor = cmd;
    const unsigned jobs = (unsigned)p->Tiles * p->Filters;
    const unsigned descOff = LARGE_BANK_CMD + SunxiLargeBankCmdBytes(jobs);
    const unsigned outStride = SunxiLargeBankOutStride(p);
    const unsigned n = (p->Width - 2u) * (p->Height - 2u);
    for (unsigned i = 0; i < jobs; ++i) {
        if (poison) memset((uint8_t *)graph + VIP_NBG_OUTPUT + i * outStride, poison, n);
        State(&cursor, 0x3930u, 0x0493e040u);
        State(&cursor, 0x3968u, 0x00451440u);
        const unsigned addr = VIP_NBG_GRAPH_VA + descOff + i * 192u;
        State(&cursor, 0x10a0u, addr | (i + 1u < jobs ? 1u : 0u));
    }
    State(&cursor, 0x10a4u, 0u);
    const uint32_t bytes = Finish(cmd, cursor, eventId);
    if (cmdScratch) memcpy((uint8_t *)graph + LARGE_BANK_CMD, cmdScratch, bytes);
    return bytes;
}

bool Vip83ReadBankLarge(const void *graph, const SUNXI_NPU_BANK_LARGE *p, uint8_t *saved, bool verify)
{
    if (!graph || !saved || !SunxiLargeBankBytes(p)) return false;
    const unsigned jobs = (unsigned)p->Tiles * p->Filters;
    const unsigned outStride = SunxiLargeBankOutStride(p);
    const unsigned n = (p->Width - 2u) * (p->Height - 2u);
    if (!verify && outStride == n) {
        memcpy(saved, (const uint8_t *)graph + VIP_NBG_OUTPUT, (size_t)jobs * n);
        return true;
    }
    for (unsigned i = 0; i < jobs; ++i) {
        const volatile uint8_t *src = (const volatile uint8_t *)graph + VIP_NBG_OUTPUT + i * outStride;
        if (!Vip83ReadResult(src, saved + i * n, n, verify)) return false;
    }
    return true;
}

static bool ValidPwScaleBias(uint32_t depth, uint32_t scaleBits, uint32_t biasBits)
{
    if (scaleBits < 0x00800000u || scaleBits >= 0x7f800000u) return false;
    const uint32_t margin = depth * 255u * 128u;
    if (biasBits > 0x7fffffffu - margin && biasBits < 0x80000000u + margin) return false;
    return true;
}

static int BuildCoefficients1x1(uint32_t *data, const uint8_t *weights, unsigned depth,
                                uint8_t inputZero, uint32_t biasBits)
{
    if (!VipEncodeLutReady) VipInitEncodeLut();
    const unsigned blocks = (depth + 8u) / 9u;
    const unsigned count = 9u * blocks;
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
            const unsigned idxL = n - 2u;
            const unsigned idxR = n - 1u;
            const int left = idxL < depth ? (int)weights[idxL] - 128 : 0;
            const int right = idxR < depth ? (int)weights[idxR] - 128 : 0;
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
    biasPtr[0] = biasBits + (uint32_t)(weightSum * (128 - (int)inputZero));
    return weightSum;
}

static void BuildDescriptor1x1(uint32_t *desc, unsigned x, unsigned y, unsigned depth,
                               uint8_t inputZero, uint8_t outputZero, uint32_t scale)
{
    const unsigned tileW = x < 64u ? x : 64u;
    const unsigned tileH = y < 4u ? y : 4u;
    const unsigned exponent = scale >> 23;
    const unsigned plane = x * y;
    memset(desc, 0, 192);
    desc[0] = 0xa0100006u | (depth << 6); // kernel_xy_size=1, kernel_z_size=depth
    desc[1] = (x << 6) | (y << 19);
    desc[2] = ((scale & 1u) << 26) | ((exponent & 31u) << 27);
    desc[3] = 8u | (x << 6) | (y << 19);
    desc[4] = 0x4001u | (tileW << 18) | (tileH << 25);
    desc[8] = (1u << 12) | (plane << 16); // kernel_y_size=1, out_y_stride=x*y
    desc[11] = 0x800u;
    desc[12] = 0xa00u;
    desc[14] = 0x800u;
    desc[15] = ((uint32_t)inputZero << 2) | (((scale >> 1) & 63u) << 22) |
               ((exponent >> 5) << 28);
    desc[16] = x | (plane << 16);
    desc[17] = x | (((scale >> 7) & 255u) << 24);
    desc[19] = desc[21] = 0x03ffffffu;
    desc[22] = 128u | ((uint32_t)outputZero << 8) | (((scale >> 15) & 255u) << 18);
    desc[27] = 0x15000u;
    desc[29] = 0x7f800000u;
    desc[30] = 0xff800000u;
    desc[31] = 4u;
    desc[35] = 0x07ffffffu;
}

uint32_t Vip83StagePwBank(void *graph, const SUNXI_NPU_PW_BANK *p, const uint8_t *payload,
                          uint32_t *encoded, VIP_BANK_COEFF_CACHE *cache)
{
    if (!graph || !payload || !encoded || !SunxiPwBankBytes(p)) return 0;
    uint8_t *base = (uint8_t *)graph;
    if (p->Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) {
        const bool k3x3 = (p->Flags & SUNXI_PW_BANK_FLAG_K3X3) != 0u;
        const bool dw = (p->Flags & SUNXI_PW_BANK_FLAG_DEPTHWISE) != 0u;
        const bool s2 = (p->Flags & SUNXI_PW_BANK_FLAG_STRIDE2) != 0u;
        const unsigned descOff = LARGE_BANK_CMD + SunxiLargeBankCmdBytes(1u);
        const unsigned dataOff = descOff + SunxiLargeBankDescBytes(1u);
        const unsigned inW = p->Width;
        const unsigned inH = p->Height;
        const unsigned preW = k3x3 ? (inW - 2u) : inW;
        const unsigned preH = k3x3 ? (inH - 2u) : inH;
        const unsigned outW = s2 ? (preW >> 1) : preW;
        const unsigned outH = s2 ? (preH >> 1) : preH;
        const unsigned taps = k3x3 ? (9u * (unsigned)p->Depth) : (unsigned)p->Depth;
        const unsigned inChannels = dw ? (unsigned)p->Filters : (unsigned)p->Depth;
        const unsigned inPlane = inW * inH;
        const unsigned tileBytes = inChannels * inPlane;
        const unsigned tileStride = (tileBytes + 63u) & ~63u;
        for (unsigned f = 0; f < p->Filters; ++f) {
            if (!ValidPwScaleBias(taps, 0x3f800000u, p->Bias[f])) return 0;
        }
        unsigned groupSize = 1u;
        if ((p->Filters & 7u) == 0u) {
            const unsigned nk = (unsigned)p->Filters / 8u;
            const unsigned maxGrp = (preW <= 32u) ? 4u : 2u;
            groupSize = nk < maxGrp ? nk : maxGrp;
            if (groupSize < 1u) groupSize = 1u;
        }
        unsigned cursor = dataOff;
        const unsigned coeffOff = cursor;
        if (!VipStageCoeffMultiCached(cache, base, VIP_NBG_OUTPUT, &cursor,
                                      payload, p->Filters, taps, dw, groupSize,
                                      p->InputZero, p->Bias))
            return 0;
        const unsigned inputBase = (cursor + 63u) & ~63u;
        const unsigned endOff = inputBase + tileStride;
        if (endOff > VIP_NBG_OUTPUT) return 0;
        const uint8_t *src = payload + (size_t)p->Filters * taps;
        memcpy(base + inputBase, src, tileBytes);

        uint32_t desc[48];
        if (!k3x3) {
            BuildDescriptor1x1(desc, inW, inH, p->Depth, p->InputZero, 0u, 0x3f800000u);
            desc[0] = (desc[0] & ~(0x7fu << 20)) | ((groupSize & 0x7fu) << 20);
            desc[1] = (desc[1] & ~(3u << 4)) | (3u << 4);
            desc[4] = (desc[4] & ~0x3fffu) | ((unsigned)p->Filters & 0x3fffu);
            desc[5] = (VIP_NBG_GRAPH_VA + coeffOff) >> 6;
            desc[6] = VIP_NBG_GRAPH_VA + inputBase;
            desc[7] = VIP_NBG_GRAPH_VA + VIP_NBG_OUTPUT;
            desc[8] = (desc[8] & 0xffffu) | ((inPlane * 2u) << 16);
            desc[15] &= ~(1u << 21);
            desc[17] = (desc[17] & 0xffff0000u) | ((inW * 2u) & 0xffffu);
        } else {
            const unsigned tileW = preW < 64u ? preW : 64u;
            const unsigned tileH = preH < 4u ? preH : 4u;
            const uint32_t scale = 0x3f800000u;
            const unsigned exponent = scale >> 23;
            const unsigned outPlane = outW * outH;
            memset(desc, 0, sizeof(desc));
            desc[0] = 0xa000000eu | ((dw ? 1u : (unsigned)p->Depth) << 6) | ((groupSize & 0x7fu) << 20);
            desc[1] = (3u << 4) | (inW << 6) | (inH << 19);
            desc[2] = ((scale & 1u) << 26) | ((exponent & 31u) << 27);
            desc[3] = 8u | (preW << 6) | (preH << 19);
            desc[4] = 0x4000u | ((unsigned)p->Filters & 0x3fffu) | (tileW << 18) | (tileH << 25);
            desc[5] = (VIP_NBG_GRAPH_VA + coeffOff) >> 6;
            desc[6] = VIP_NBG_GRAPH_VA + inputBase;
            desc[7] = VIP_NBG_GRAPH_VA + VIP_NBG_OUTPUT;
            desc[8] = (3u << 12) | ((outPlane * 2u) << 16);
            desc[11] = 0x800u;
            desc[12] = 0xa00u;
            desc[14] = 0x800u;
            desc[15] = ((uint32_t)p->InputZero << 2) | (((scale >> 1) & 63u) << 22) | ((exponent >> 5) << 28);
            desc[16] = inW | (inPlane << 16);
            desc[17] = (outW * 2u) | (((scale >> 7) & 255u) << 24);
            desc[19] = desc[21] = 0x03ffffffu;
            desc[20] = s2 ? (1u << 30) : 0u;
            desc[22] = 128u | (dw ? (1u << 17) : 0u) | (((scale >> 15) & 255u) << 18);
            desc[27] = 0x15000u;
            desc[29] = 0x7f800000u;
            desc[30] = 0xff800000u;
            desc[31] = 4u;
            desc[35] = 0x07ffffffu;
        }
        memcpy(base + descOff, desc, sizeof(desc));
        return endOff - LARGE_BANK_CMD;
    }
    const unsigned tiles = SunxiPwBankTiles(p);
    const unsigned jobs = (unsigned)p->Filters * tiles;
    const unsigned descOff = LARGE_BANK_CMD + SunxiLargeBankCmdBytes(jobs);
    const unsigned dataOff = descOff + SunxiLargeBankDescBytes(jobs);
    const unsigned outStride = SunxiPwBankOutStride(p);
    const unsigned pixels = (unsigned)p->Width * p->Height;
    const unsigned tileBytes = pixels * p->Depth;
    const unsigned tileStride = (tileBytes + 63u) & ~63u;

    unsigned coeffOff[SUNXI_PW_BANK_FILTERS];
    unsigned cursor = dataOff;
    for (unsigned f = 0; f < p->Filters; ++f) {
        if (!ValidPwScaleBias(p->Depth, p->Scale[f], p->Bias[f])) return 0;
        coeffOff[f] = cursor;
        if (!VipStageCoeffCached(cache, base, VIP_NBG_OUTPUT, &cursor,
                                 payload + (size_t)f * p->Depth, p->Depth, true,
                                 p->InputZero, p->Bias[f], NULL, encoded))
            return 0;
    }
    const unsigned inputBase = cursor;
    const unsigned endOff = inputBase + tiles * tileStride;
    if ((uint64_t)inputBase + (uint64_t)tiles * tileStride > VIP_NBG_OUTPUT) return 0;

    const uint8_t *src = payload + (size_t)p->Filters * p->Depth;
    for (unsigned t = 0; t < tiles; ++t) {
        memcpy(base + inputBase + t * tileStride, src + (size_t)t * tileBytes, tileBytes);
    }

    for (unsigned f = 0; f < p->Filters; ++f) {
        uint32_t desc[48];
        BuildDescriptor1x1(desc, p->Width, p->Height, p->Depth, p->InputZero, p->OutputZero, p->Scale[f]);
        desc[5] = (VIP_NBG_GRAPH_VA + coeffOff[f]) >> 6;
        for (unsigned t = 0; t < tiles; ++t) {
            const unsigned slot = f * tiles + t;
            desc[6] = VIP_NBG_GRAPH_VA + inputBase + t * tileStride;
            desc[7] = VIP_NBG_GRAPH_VA + VIP_NBG_OUTPUT + slot * outStride;
            memcpy(base + descOff + slot * 192u, desc, sizeof(desc));
        }
    }
    return endOff - LARGE_BANK_CMD;
}

uint32_t Vip83LaunchPwBank(void *graph, uint32_t *cmdScratch, const SUNXI_NPU_PW_BANK *p, uint32_t eventId, uint8_t poison)
{
    if (!graph || eventId >= 30u || !SunxiPwBankBytes(p)) return 0;
    uint32_t *cmd = cmdScratch ? cmdScratch : (uint32_t *)((uint8_t *)graph + LARGE_BANK_CMD);
    uint32_t *cursor = cmd;
    if (p->Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) {
        const unsigned descOff = LARGE_BANK_CMD + SunxiLargeBankCmdBytes(1u);
        const unsigned outBytes = (unsigned)p->Filters * SunxiPwBankOutW(p) * SunxiPwBankOutH(p) * 2u;
        if (poison) memset((uint8_t *)graph + VIP_NBG_OUTPUT, poison, outBytes);
        State(&cursor, 0x3930u, 0x0493e040u);
        State(&cursor, 0x3968u, 0x00451440u);
        State(&cursor, 0x10a0u, VIP_NBG_GRAPH_VA + descOff);
        State(&cursor, 0x10a4u, 0u);
        const uint32_t bytes = Finish(cmd, cursor, eventId);
        if (cmdScratch) memcpy((uint8_t *)graph + LARGE_BANK_CMD, cmdScratch, bytes);
        return bytes;
    }
    const unsigned jobs = (unsigned)p->Filters * SunxiPwBankTiles(p);
    const unsigned descOff = LARGE_BANK_CMD + SunxiLargeBankCmdBytes(jobs);
    const unsigned outStride = SunxiPwBankOutStride(p);
    const unsigned n = (unsigned)p->Width * p->Height;
    for (unsigned i = 0; i < jobs; ++i) {
        if (poison) memset((uint8_t *)graph + VIP_NBG_OUTPUT + i * outStride, poison, n);
        State(&cursor, 0x3930u, 0x0493e040u);
        State(&cursor, 0x3968u, 0x00451440u);
        const unsigned addr = VIP_NBG_GRAPH_VA + descOff + i * 192u;
        State(&cursor, 0x10a0u, addr | (i + 1u < jobs ? 1u : 0u));
    }
    State(&cursor, 0x10a4u, 0u);
    const uint32_t bytes = Finish(cmd, cursor, eventId);
    if (cmdScratch) memcpy((uint8_t *)graph + LARGE_BANK_CMD, cmdScratch, bytes);
    return bytes;
}

bool Vip83ReadPwBank(const void *graph, const SUNXI_NPU_PW_BANK *p, uint8_t *saved, bool verify)
{
    if (!graph || !saved || !SunxiPwBankBytes(p)) return false;
    if (p->Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) {
        const unsigned outBytes = (unsigned)p->Filters * SunxiPwBankOutW(p) * SunxiPwBankOutH(p) * 2u;
        const volatile uint8_t *src = (const volatile uint8_t *)graph + VIP_NBG_OUTPUT;
        return Vip83ReadResult(src, saved, outBytes, verify);
    }
    const unsigned jobs = (unsigned)p->Filters * SunxiPwBankTiles(p);
    const unsigned outStride = SunxiPwBankOutStride(p);
    const unsigned n = (unsigned)p->Width * p->Height;
    if (!verify && outStride == n) {
        memcpy(saved, (const uint8_t *)graph + VIP_NBG_OUTPUT, (size_t)jobs * n);
        return true;
    }
    for (unsigned i = 0; i < jobs; ++i) {
        const volatile uint8_t *src = (const volatile uint8_t *)graph + VIP_NBG_OUTPUT + i * outStride;
        if (!Vip83ReadResult(src, saved + i * n, n, verify)) return false;
    }
    return true;
}

// Multi-core (up to 8 NN cores) 1x1 / 3x3 / depthwise 3x3 coefficient encoder.
// Supports group_size superblocks and reverse-core depthwise striping.
static unsigned BuildCoefficientsMulti(uint32_t *data, unsigned maxWords,
                                       const uint8_t *weights, unsigned nf, unsigned taps,
                                       bool depthwise, unsigned groupSize,
                                       uint8_t inputZero, const uint32_t *biases)
{
    if (!VipEncodeLutReady) VipInitEncodeLut();
    if (!nf || nf > SUNXI_PW_BANK_FILTERS || !taps || !groupSize || maxWords < 32u) return 0;
    const unsigned blocks = (taps + 8u) / 9u;
    const unsigned padded = 9u * blocks;
    const unsigned nCores = nf < 8u ? nf : 8u;
    memset(data, 0, 64u);
    data[0] = 0x10u;
    data[5] = 0x76543210u;

    int wsum[SUNXI_PW_BANK_FILTERS];
    memset(wsum, 0, sizeof(int) * nf);

    uint32_t *coreBase = data + 16u;
    for (unsigned c = 0; c < nCores; ++c) {
        const unsigned nk = (nf + 7u - c) / 8u;
        const unsigned totalSyms = 2u + nk * padded;
        const unsigned odd = totalSyms & 1u;
        const unsigned end = totalSyms + odd;
        uint32_t *stream = coreBase;
        uint64_t pending = 0;
        unsigned bits = 0;
        unsigned extension = 0, extensionBits = 0;
        unsigned tail = 0, tailBits = 0, nextTail = 0, nextTailBits = 0;

        for (unsigned n = 0; n < end + 4u; n += 2u) {
            VipCode a = {0}, b = {0};
            if (n < end) {
                for (unsigned lane = 0; lane < 2u; ++lane) {
                    const unsigned idx = n + lane;
                    uint8_t sym = 0;
                    if (idx == 0u) {
                        sym = (uint8_t)(nk & 0xffu);
                    } else if (idx == 1u) {
                        sym = (uint8_t)((nk >> 8) & 0xffu);
                    } else if (idx < totalSyms) {
                        const unsigned wpos = idx - 2u;
                        const unsigned grpIdx = wpos / (groupSize * padded);
                        const unsigned grpStart = grpIdx * groupSize;
                        const unsigned sz = (nk - grpStart < groupSize) ? (nk - grpStart) : groupSize;
                        const unsigned inGrp = wpos - grpStart * padded;
                        const unsigned blk = inGrp / (sz * 9u);
                        const unsigned rem = inGrp % (sz * 9u);
                        const unsigned kInGrp = rem / 9u;
                        const unsigned tap = rem % 9u;
                        const unsigned j = blk * 9u + tap;
                        unsigned f = 0;
                        if (depthwise) {
                            if ((nf & 7u) == 0u) {
                                f = grpIdx * groupSize * 8u + kInGrp * 8u + (7u - c);
                            } else {
                                // groupSize is always 1 when nf is not a multiple of 8.
                                const unsigned baseF = grpIdx * nCores;
                                const unsigned active = (nf - baseF < nCores) ? (nf - baseF) : nCores;
                                f = baseF + (active - 1u - c);
                            }
                        } else {
                            for (unsigned g = 0; g < grpIdx; ++g) {
                                for (unsigned cc = 0; cc < nCores; ++cc) {
                                    const unsigned nkcc = (nf + 7u - cc) / 8u;
                                    const unsigned stcc = g * groupSize;
                                    if (stcc < nkcc) {
                                        f += (nkcc - stcc < groupSize) ? (nkcc - stcc) : groupSize;
                                    }
                                }
                            }
                            for (unsigned cc = 0; cc < c; ++cc) {
                                const unsigned nkcc = (nf + 7u - cc) / 8u;
                                if (grpStart < nkcc) {
                                    f += (nkcc - grpStart < groupSize) ? (nkcc - grpStart) : groupSize;
                                }
                            }
                            f += kInGrp;
                        }
                        if (j < taps && f < nf) {
                            const int wv = (int)weights[(size_t)f * taps + j] - 128;
                            wsum[f] += wv;
                            sym = (uint8_t)wv;
                        }
                    }
                    if (lane == 0u) a = EncodeByte(sym);
                    else b = EncodeByte(sym);
                }
            } else if (odd) {
                a.prefix = b.prefix = 4;
            }
            const uint32_t fields = a.prefix | ((uint32_t)b.prefix << 3) |
                                    (extension << 6) | (tail << (6u + extensionBits));
            const unsigned advance = 6u + extensionBits + tailBits;
            const unsigned shift = bits & 31u;
            pending |= (uint64_t)fields << shift;
            bits += advance;
            if (shift + advance >= 32u) {
                if ((unsigned)(stream - data) >= maxWords) return 0;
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
        if (bits & 31u) {
            if ((unsigned)(stream - data) >= maxWords) return 0;
            *stream++ = (uint32_t)pending;
        }
        const unsigned payloadWords = ((bits + 511u) / 512u) * 16u;
        if ((unsigned)((coreBase - data) + payloadWords) > maxWords) return 0;
        if (stream < coreBase + payloadWords)
            memset(stream, 0, (size_t)((coreBase + payloadWords) - stream) * sizeof(uint32_t));
        data[7u + c] = bits;
        coreBase += payloadWords;
    }

    const unsigned biasWords = ((nf * 4u + 63u) / 64u) * 16u;
    if ((unsigned)((coreBase - data) + biasWords + 64u) > maxWords) return 0;
    memset(coreBase, 0, (size_t)(biasWords + 64u) * sizeof(uint32_t));
    for (unsigned f = 0; f < nf; ++f) {
        coreBase[f] = biases[f] + (uint32_t)(wsum[f] * (128 - (int)inputZero));
    }
    return (unsigned)((coreBase - data) + biasWords) * (unsigned)sizeof(uint32_t);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
// Each bank stays within an image. For one filter per group, each
// filter consumes its own group in the packed input buffer.
// Return 1 only when the KMD declined the first packet before dispatch.
static int RunFilterBank(SUNXI_NPU_EP_HANDLE device, const Plan &plan,
                         const sunxi::TileGrid &grid, const uint8_t *group,
                         uint8_t *dst, unsigned start, unsigned filters, bool independent, uint8_t *storage)
{
    const unsigned weights = 9u * grid.channels;
    const unsigned bytes = grid.inputBytes();
    const unsigned values = grid.values();
    const size_t filterStride = independent ? size_t(grid.tiles)*bytes : 0;
    SUNXI_QCONV_WIDE op = {};
    op.InputZero = plan.xZero;
    op.OutputZero = plan.yZero;
    op.FilterZero = 128;
    op.Width = grid.width();
    op.Height = grid.height();
    op.ExtraChannels = static_cast<uint8_t>(grid.channels - 1u);
    auto *packet = reinterpret_cast<SUNXI_NPU_BANK *>(storage);
    auto *payload = storage + sizeof(*packet);
    for (unsigned first = 0; first < grid.tiles; ) {
        const unsigned left = grid.tiles-first;
        unsigned count = left < SUNXI_BATCH_MAX ? left : SUNXI_BATCH_MAX;
        *packet = {};
        packet->Filters = static_cast<uint8_t>(filters);
        packet->Independent = independent ? 1u : 0u;
        packet->Depth = static_cast<uint8_t>(grid.channels);
        packet->Width = op.Width;
        packet->Height = op.Height;
        packet->InputZero = op.InputZero;
        packet->OutputZero = op.OutputZero;
        // With separate planes the 64 KiB transport bound may be
        // reached before the command limit. Split before submitting.
        unsigned wire = 0;
        while (count) {
            packet->Tiles = static_cast<uint8_t>(count);
            wire = SunxiBankBytes(packet);
            if (wire) break;
            --count;
        }
        if (!wire) return -1;
        for (unsigned f = 0; f < filters; ++f) {
            const auto &coeff = plan.filter[start+f];
            packet->Scale[f] = coeff.scale;
            packet->Bias[f] = coeff.bias;
            std::memcpy(payload + f*weights,coeff.weights,weights);
        }
        const auto *source = group + size_t(first)*bytes;
        const unsigned inputs = independent ? filters : 1u;
        for (unsigned f = 0; f < inputs; ++f)
            std::memcpy(payload + filters*weights + f*count*bytes,source + f*filterStride,count*bytes);
        const size_t used = sizeof(*packet) + filters*weights + inputs*count*bytes;
        if (used < wire) std::memset(storage+used,0,wire-used);
        const int rc = sunxi::SubmitBank(device,packet);
        if (rc) return rc == 1 && !first ? 1 : -1;
        for (unsigned f = 0; f < filters; ++f) {
            const auto &coeff = plan.filter[start+f];
            if (coeff.rounding.active) {
                op.ScaleBits = coeff.scale;
                op.BiasBits = coeff.bias;
                std::memcpy(op.Filter,coeff.weights,weights);
            }
            for (unsigned t = 0; t < count; ++t) {
                auto *tile = payload + (f*count+t)*values;
                if (coeff.rounding.active) {
                    unsigned need = 0;
                    grid.visit(first+t,[&](unsigned, unsigned offset) {
                        need |= coeff.rounding.choose[tile[offset]];
                    });
                    if (need && coeff.rounding.apply(device,op,tile,values,nullptr,source+f*filterStride+t*bytes,need))
                        return -1;
                }
                grid.scatter(first+t,tile,dst + size_t(f)*grid.oh*grid.ow,plan.ySign);
            }
        }
        first += count;
    }
    return 0;
}

static int RunFilterBankLarge(SUNXI_NPU_EP_HANDLE device, const Plan &plan,
                              const sunxi::TileGrid &grid, const uint8_t *group,
                              uint8_t *dst, unsigned start, unsigned filters, bool independent, uint8_t *storage)
{
    const unsigned weights = 9u * grid.channels;
    const unsigned bytes = grid.inputBytes();
    const unsigned values = grid.values();
    const size_t filterStride = independent ? size_t(grid.tiles) * bytes : 0;
    SUNXI_QCONV_WIDE op = {};
    op.InputZero = plan.xZero;
    op.OutputZero = plan.yZero;
    op.FilterZero = 128;
    op.Width = grid.width();
    op.Height = grid.height();
    op.ExtraChannels = static_cast<uint8_t>(grid.channels - 1u);
    auto *packet = reinterpret_cast<SUNXI_NPU_BANK_LARGE *>(storage);
    auto *payload = storage + sizeof(*packet);
    const bool dyn = sunxi::SupportsLargeBankDyn(device, independent);
    const unsigned maxJobs = dyn ? SUNXI_LARGE_BANK_JOBS : 256u;
    const unsigned maxTiles = dyn ? SUNXI_LARGE_BANK_TILES : 32u;
    const unsigned maxTilesByJobs = maxJobs / filters;
    const unsigned tileCap = maxTilesByJobs < maxTiles ? maxTilesByJobs : maxTiles;
    thread_local std::unique_ptr<uint8_t[]> tlsRequantOrig, tlsRequantBank;
    thread_local size_t tlsRequantOrigCap = 0;
    for (unsigned first = 0; first < grid.tiles; ) {
        const unsigned left = grid.tiles - first;
        unsigned count = left < tileCap ? left : tileCap;
        *packet = {};
        packet->Filters = static_cast<uint8_t>(filters);
        packet->Independent = independent ? 1u : 0u;
        packet->Depth = static_cast<uint8_t>(grid.channels);
        packet->Width = op.Width;
        packet->Height = op.Height;
        packet->InputZero = op.InputZero;
        packet->OutputZero = op.OutputZero;
        unsigned wire = 0;
        while (count) {
            packet->Tiles = static_cast<uint8_t>(count);
            wire = SunxiLargeBankBytes(packet);
            if (wire && (dyn || wire <= 262144u)) break;
            --count;
        }
        if (!wire) return -1;
        for (unsigned f = 0; f < filters; ++f) {
            const auto &coeff = plan.filter[start + f];
            packet->Scale[f] = coeff.scale;
            packet->Bias[f] = coeff.bias;
            std::memcpy(payload + f * weights, coeff.weights, weights);
        }
        const auto *source = group + size_t(first) * bytes;
        const unsigned inputs = independent ? filters : 1u;
        for (unsigned f = 0; f < inputs; ++f)
            std::memcpy(payload + filters * weights + f * count * bytes, source + f * filterStride, count * bytes);
        const size_t used = sizeof(*packet) + filters * weights + inputs * count * bytes;
        if (used < wire) std::memset(storage + used, 0, wire - used);
        const int rc = sunxi::SubmitLargeBank(device, packet);
        if (rc) return rc == 1 && !first ? 1 : -1;
        for (unsigned f = 0; f < filters; ++f) {
            const auto &coeff = plan.filter[start + f];
            if (coeff.rounding.active) {
                unsigned tileNeed[SUNXI_LARGE_BANK_TILES] = {};
                unsigned needMask = 0;
                for (unsigned t = 0; t < count; ++t) {
                    const auto *tile = payload + (f * count + t) * values;
                    unsigned need = 0;
                    grid.visit(first + t, [&](unsigned, unsigned offset) {
                        need |= coeff.rounding.choose[tile[offset]];
                    });
                    tileNeed[t] = need;
                    needMask |= need;
                }
                if (needMask) {
                    const size_t needOrig = size_t(count) * values;
                    if (tlsRequantOrigCap < needOrig) {
                        std::unique_ptr<uint8_t[]> nextOrig(new (std::nothrow) uint8_t[needOrig]);
                        if (!nextOrig) return -1;
                        tlsRequantOrig = std::move(nextOrig);
                        tlsRequantOrigCap = needOrig;
                    }
                    uint8_t *origBuf = tlsRequantOrig.get();
                    op.BiasBits = coeff.bias;
                    std::memcpy(op.Filter, coeff.weights, weights);
                    const unsigned limit = sunxi::SupportsTileBatch(device) ? SunxiBatchLimit(&op) : 1u;
                    for (unsigned t = 0; t < count; ++t) {
                        if (tileNeed[t])
                            std::memcpy(origBuf + size_t(t) * values, payload + size_t(f * count + t) * values, values);
                    }
                    for (unsigned d = 0; d < 2u; ++d) {
                        const unsigned dBits = 3u << (d * 2u);
                        if (!(needMask & dBits)) continue;
                        unsigned list[SUNXI_LARGE_BANK_TILES];
                        unsigned nList = 0;
                        for (unsigned t = 0; t < count; ++t)
                            if (tileNeed[t] & dBits) list[nList++] = t;
                        op.ScaleBits = coeff.rounding.alternate[d];
                        // Prefer 1-filter LargeBank when dyn is available (handles both nList==1 and >32x32 tiles!).
                        if (dyn && nList >= 1u) {
                            if (!tlsRequantBank)
                                tlsRequantBank.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_MAX_BYTES]);
                            if (tlsRequantBank) {
                                auto *rpkt = reinterpret_cast<SUNXI_NPU_BANK_LARGE *>(tlsRequantBank.get());
                                auto *rpay = tlsRequantBank.get() + sizeof(*rpkt);
                                for (unsigned pos = 0; pos < nList; ) {
                                    unsigned n = nList - pos;
                                    *rpkt = {};
                                    rpkt->Width = op.Width;
                                    rpkt->Height = op.Height;
                                    rpkt->Depth = static_cast<uint8_t>(grid.channels);
                                    rpkt->Filters = 1;
                                    rpkt->InputZero = op.InputZero;
                                    rpkt->OutputZero = op.OutputZero;
                                    rpkt->Scale[0] = op.ScaleBits;
                                    rpkt->Bias[0] = op.BiasBits;
                                    unsigned rwire = 0;
                                    while (n) {
                                        rpkt->Tiles = static_cast<uint8_t>(n);
                                        rwire = SunxiLargeBankBytes(rpkt);
                                        if (rwire) break;
                                        --n;
                                    }
                                    if (!rwire) return -1;
                                    std::memcpy(rpay, op.Filter, weights);
                                    for (unsigned k = 0; k < n; ++k) {
                                        const unsigned t = list[pos + k];
                                        std::memcpy(rpay + weights + size_t(k) * bytes,
                                                    source + f * filterStride + t * bytes, bytes);
                                    }
                                    const size_t rused = sizeof(*rpkt) + weights + size_t(n) * bytes;
                                    if (rused < rwire) std::memset(tlsRequantBank.get() + rused, 0, rwire - rused);
                                    if (sunxi::SubmitLargeBank(device, rpkt)) return -1;
                                    for (unsigned k = 0; k < n; ++k) {
                                        const unsigned t = list[pos + k];
                                        const auto *next = rpay + size_t(k) * values;
                                        auto *tile = payload + (f * count + t) * values;
                                        const auto *orig = origBuf + t * values;
                                        for (unsigned i = 0; i < values; ++i) {
                                            const unsigned mask = coeff.rounding.choose[orig[i]] >> (d * 2u);
                                            const int change = next[i] - orig[i];
                                            if ((change == -1 && (mask & 1u)) || (change == 1 && (mask & 2u)))
                                                tile[i] = next[i];
                                        }
                                    }
                                    pos += n;
                                }
                                continue;
                            }
                        }
                        for (unsigned pos = 0; pos < nList; ) {
                            const unsigned n = (nList - pos < limit) ? (nList - pos) : limit;
                            if (n == 1u) {
                                const unsigned t = list[pos];
                                uint8_t next[SUNXI_QCONV_MAX_OUTPUT];
                                std::memcpy(op.Input, source + f * filterStride + t * bytes, bytes);
                                if (SunxiNpuEpRunWide(device, &op, next, values, nullptr)) return -1;
                                auto *tile = payload + (f * count + t) * values;
                                const auto *orig = origBuf + t * values;
                                for (unsigned i = 0; i < values; ++i) {
                                    const unsigned mask = coeff.rounding.choose[orig[i]] >> (d * 2u);
                                    const int change = next[i] - orig[i];
                                    if ((change == -1 && (mask & 1u)) || (change == 1 && (mask & 2u)))
                                        tile[i] = next[i];
                                }
                            } else {
                                SUNXI_NPU_ESCAPE_BATCH batch = {};
                                batch.Count = n;
                                std::memcpy(&batch.First.Conv, &op, offsetof(SUNXI_QCONV_WIDE, Input));
                                for (unsigned k = 0; k < n; ++k) {
                                    const unsigned t = list[pos + k];
                                    auto *inSlot = k ? batch.Extra[k - 1].Input : batch.First.Conv.Input;
                                    std::memcpy(inSlot, source + f * filterStride + t * bytes, bytes);
                                }
                                if (sunxi::SubmitTiles(device, batch)) return -1;
                                for (unsigned k = 0; k < n; ++k) {
                                    const unsigned t = list[pos + k];
                                    const auto *next = k ? batch.Extra[k - 1].Output : batch.First.Output;
                                    auto *tile = payload + (f * count + t) * values;
                                    const auto *orig = origBuf + t * values;
                                    for (unsigned i = 0; i < values; ++i) {
                                        const unsigned mask = coeff.rounding.choose[orig[i]] >> (d * 2u);
                                        const int change = next[i] - orig[i];
                                        if ((change == -1 && (mask & 1u)) || (change == 1 && (mask & 2u)))
                                            tile[i] = next[i];
                                    }
                                }
                            }
                            pos += n;
                        }
                    }
                }
            }
            for (unsigned t = 0; t < count; ++t) {
                auto *tile = payload + (f * count + t) * values;
                grid.scatter(first + t, tile, dst + size_t(f) * grid.oh * grid.ow, plan.ySign);
            }
        }
        first += count;
    }
    return 0;
}

static inline void CopyXorBytes(uint8_t *dst, const uint8_t *src, size_t n, uint8_t sign)
{
    if (!sign) {
        if (n) std::memcpy(dst, src, n);
        return;
    }
    size_t i = 0;
#if defined(_M_ARM64) || defined(__aarch64__)
    const uint8x16_t vSign = vdupq_n_u8(sign);
    for (; i + 16u <= n; i += 16u) {
        vst1q_u8(dst + i, veorq_u8(vld1q_u8(src + i), vSign));
    }
#endif
    for (; i < n; ++i) dst[i] = src[i] ^ sign;
}

static void RequantInt16Channel(const int16_t *src, uint8_t *dst, unsigned len,
                                int32_t biasCenter, float scale, uint8_t yZero, uint8_t ySign,
                                bool &satPos, bool &satNeg)
{
    satPos = false;
    satNeg = false;
    unsigned i = 0;
#if defined(_M_ARM64) || defined(__aarch64__)
    const int16x8_t vMax16 = vdupq_n_s16(32767);
    const int16x8_t vMin16 = vdupq_n_s16(-32768);
    const int32x4_t vCenter32 = vdupq_n_s32(biasCenter);
    const int32x4_t vZero32 = vdupq_n_s32(static_cast<int32_t>(yZero));
    const uint8x16_t vSign16 = vdupq_n_u8(ySign);
    const uint8x8_t vSign8 = vdup_n_u8(ySign);
    uint16x8_t accPos = vdupq_n_u16(0);
    uint16x8_t accNeg = vdupq_n_u16(0);
    for (; i + 16u <= len; i += 16u) {
        const int16x8_t v0 = vld1q_s16(src + i);
        const int16x8_t v1 = vld1q_s16(src + i + 8u);
        accPos = vorrq_u16(accPos, vorrq_u16(vceqq_s16(v0, vMax16), vceqq_s16(v1, vMax16)));
        accNeg = vorrq_u16(accNeg, vorrq_u16(vceqq_s16(v0, vMin16), vceqq_s16(v1, vMin16)));
        const int32x4_t q0 = vaddq_s32(vcvtnq_s32_f32(vmulq_n_f32(vcvtq_f32_s32(vaddq_s32(vmovl_s16(vget_low_s16(v0)), vCenter32)), scale)), vZero32);
        const int32x4_t q1 = vaddq_s32(vcvtnq_s32_f32(vmulq_n_f32(vcvtq_f32_s32(vaddq_s32(vmovl_high_s16(v0), vCenter32)), scale)), vZero32);
        const int32x4_t q2 = vaddq_s32(vcvtnq_s32_f32(vmulq_n_f32(vcvtq_f32_s32(vaddq_s32(vmovl_s16(vget_low_s16(v1)), vCenter32)), scale)), vZero32);
        const int32x4_t q3 = vaddq_s32(vcvtnq_s32_f32(vmulq_n_f32(vcvtq_f32_s32(vaddq_s32(vmovl_high_s16(v1), vCenter32)), scale)), vZero32);
        const uint8x8_t u0 = vqmovun_s16(vcombine_s16(vqmovn_s32(q0), vqmovn_s32(q1)));
        const uint8x8_t u1 = vqmovun_s16(vcombine_s16(vqmovn_s32(q2), vqmovn_s32(q3)));
        vst1q_u8(dst + i, veorq_u8(vcombine_u8(u0, u1), vSign16));
    }
    for (; i + 8u <= len; i += 8u) {
        const int16x8_t v = vld1q_s16(src + i);
        accPos = vorrq_u16(accPos, vceqq_s16(v, vMax16));
        accNeg = vorrq_u16(accNeg, vceqq_s16(v, vMin16));
        const int32x4_t ilo = vaddq_s32(vmovl_s16(vget_low_s16(v)), vCenter32);
        const int32x4_t ihi = vaddq_s32(vmovl_high_s16(v), vCenter32);
        const float32x4_t flo = vmulq_n_f32(vcvtq_f32_s32(ilo), scale);
        const float32x4_t fhi = vmulq_n_f32(vcvtq_f32_s32(ihi), scale);
        const int32x4_t qlo = vaddq_s32(vcvtnq_s32_f32(flo), vZero32);
        const int32x4_t qhi = vaddq_s32(vcvtnq_s32_f32(fhi), vZero32);
        const uint8x8_t u8 = veor_u8(vqmovun_s16(vcombine_s16(vqmovn_s32(qlo), vqmovn_s32(qhi))), vSign8);
        vst1_u8(dst + i, u8);
    }
    if (vmaxvq_u16(accPos) != 0u) satPos = true;
    if (vmaxvq_u16(accNeg) != 0u) satNeg = true;
#endif
    for (; i < len; ++i) {
        const int16_t a = src[i];
        if (a == 32767) satPos = true;
        else if (a == -32768) satNeg = true;
        const int32_t acc = static_cast<int32_t>(a) + biasCenter;
        const int q = static_cast<int>(std::nearbyintf(static_cast<float>(acc) * scale)) + static_cast<int>(yZero);
        dst[i] = static_cast<uint8_t>(q < 0 ? 0 : (q > 255 ? 255 : q)) ^ ySign;
    }
}

// Native V83 8-core INT16 3x3 and depthwise 3x3 convolution bank (Opcode 20).
// Direct NCHW horizontal strips with 1-pixel caller padding and hardware stride 1/2,
// eliminating 3x3 tile pack/scatter and running up to 128 channels across all 8 cores.
// Return 1 only before publishing any output so caller can fall back to RunFilterBankLarge.
static int RunConv3x3MultiBank(SUNXI_NPU_EP_HANDLE device, const Plan &plan,
                               const sunxi::Plane &p, const uint8_t *src, uint8_t *dst)
{
    const unsigned stride = p.stride[0];
    if (p.kernel != 3u || p.dilation[0] != 1u || p.dilation[1] != 1u ||
        (stride != 1u && stride != 2u) || p.stride[1] != stride ||
        plan.outputs < 2u || !sunxi::SupportsConv3x3Multi(device))
        return 1;
    const bool dw = (plan.groups == plan.outputs && plan.depth == 1u);
    if (!dw && (plan.groups != 1u || !plan.depth || plan.depth > SUNXI_WIDE_CHANNELS))
        return 1;

    const unsigned outW = p.cols();
    const unsigned outH = p.rows();
    const unsigned inW = outW * stride + 2u;
    if (!outW || !outH || inW < 3u || inW > SUNXI_PW_BANK_3X3_MAX_W)
        return 1;

    const uint8_t flags = static_cast<uint8_t>(
        SUNXI_PW_BANK_FLAG_INT16_MULTI | SUNXI_PW_BANK_FLAG_K3X3 |
        (dw ? SUNXI_PW_BANK_FLAG_DEPTHWISE : 0u) |
        (stride == 2u ? SUNXI_PW_BANK_FLAG_STRIDE2 : 0u));
    const unsigned taps = 9u * plan.depth;
    // Keep depthwise input height >= 8 to avoid V83 rev 9202 single-plane <=6 row erratum.
    const unsigned minHwOH = dw ? ((stride == 2u) ? 3u : 6u) : 1u;

    auto probe3x3 = [&](unsigned nf, unsigned hwOH) -> unsigned {
        const unsigned hwInH = hwOH * stride + 2u;
        if (hwInH > SUNXI_PW_BANK_3X3_MAX_H) return 0;
        SUNXI_NPU_PW_BANK probe = {};
        probe.Width = static_cast<uint16_t>(inW);
        probe.Height = static_cast<uint16_t>(hwInH);
        probe.Depth = static_cast<uint16_t>(plan.depth);
        probe.Filters = static_cast<uint8_t>(nf);
        probe.Flags = flags;
        return SunxiPwBankBytes(&probe);
    };

    unsigned filtersPerBatch = plan.outputs < SUNXI_PW_BANK_FILTERS ? plan.outputs : SUNXI_PW_BANK_FILTERS;
    unsigned stripOH = 0;
    const unsigned fullHwOH = outH > minHwOH ? outH : minHwOH;
    {
        unsigned fTry = filtersPerBatch;
        while (fTry >= 16u && !probe3x3(fTry, fullHwOH)) --fTry;
        if (fTry > 8u && (fTry & 7u)) fTry &= ~7u;
        if (fTry >= (plan.outputs < 16u ? plan.outputs : 16u) && probe3x3(fTry, fullHwOH)) {
            filtersPerBatch = fTry;
            stripOH = outH;
        }
    }
    if (!stripOH) {
        // Multi-strip in Y: prefer large filter batches (multiples of 8) and max rows per strip.
        unsigned fTry = plan.outputs < 64u ? plan.outputs : 64u;
        if (inW > 128u && fTry > 32u) fTry = 32u;
        while (fTry > 1u && !probe3x3(fTry, minHwOH)) --fTry;
        if (fTry > 8u && (fTry & 7u)) fTry &= ~7u;
        if (!probe3x3(fTry, minHwOH)) return 1;
        filtersPerBatch = fTry;
        unsigned maxOH = (SUNXI_PW_BANK_3X3_MAX_H - 2u) / stride;
        if (maxOH > outH) maxOH = outH;
        if (maxOH < minHwOH) maxOH = minHwOH;
        unsigned ohTry = maxOH;
        while (ohTry > minHwOH && !probe3x3(filtersPerBatch, ohTry)) --ohTry;
        if (!probe3x3(filtersPerBatch, ohTry)) return 1;
        stripOH = ohTry < outH ? ohTry : outH;
    }

    thread_local std::unique_ptr<uint8_t[]> tls3x3Pkt, tls3x3In;
    if (!tls3x3Pkt) tls3x3Pkt.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
    if (!tls3x3In)  tls3x3In.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_INPUT_BYTES]);
    if (!tls3x3Pkt || !tls3x3In) return 1;

    auto *packet = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tls3x3Pkt.get());
    auto *payload = tls3x3Pkt.get() + sizeof(*packet);
    auto packStrip = [&](unsigned chStart, unsigned chCount, unsigned oy0, unsigned hwInH, uint8_t *dstIn) {
        const unsigned leftPad = p.pad[1] < inW ? p.pad[1] : inW;
        const unsigned copyLen = (inW > leftPad) ? ((p.w < inW - leftPad) ? p.w : (inW - leftPad)) : 0u;
        const unsigned rightPad = inW - leftPad - copyLen;
        for (unsigned c = 0; c < chCount; ++c) {
            const uint8_t *chSrc = src + size_t(chStart + c) * p.h * p.w;
            uint8_t *chDst = dstIn + size_t(c) * hwInH * inW;
            for (unsigned sy = 0; sy < hwInH; ++sy) {
                const int iy = static_cast<int>(oy0 * stride + sy) - static_cast<int>(p.pad[0]);
                uint8_t *rowDst = chDst + size_t(sy) * inW;
                if (iy < 0 || iy >= static_cast<int>(p.h)) {
                    std::memset(rowDst, plan.xZero, inW);
                } else {
                    if (leftPad == 1u) rowDst[0] = plan.xZero;
                    else if (leftPad) std::memset(rowDst, plan.xZero, leftPad);
                    const uint8_t *rowSrc = chSrc + size_t(iy) * p.w;
                    CopyXorBytes(rowDst + leftPad, rowSrc, copyLen, plan.xSign);
                    if (rightPad == 1u) rowDst[leftPad + copyLen] = plan.xZero;
                    else if (rightPad) std::memset(rowDst + leftPad + copyLen, plan.xZero, rightPad);
                }
            }
        }
    };

    bool needFallback[sunxi::MaxChannels] = {};
    unsigned fallbackCount = 0;
    bool submitted = false;
    const size_t outPlane = size_t(outH) * outW;

    for (unsigned oy0 = 0; oy0 < outH; oy0 += stripOH) {
        const unsigned remOH = outH - oy0;
        const unsigned curOH = remOH < stripOH ? remOH : stripOH;
        const unsigned hwOH = curOH > minHwOH ? curOH : minHwOH;
        const unsigned hwInH = hwOH * stride + 2u;
        const unsigned validPx = curOH * outW;
        const unsigned hwOutPx = hwOH * outW;

        if (!dw) {
            packStrip(0u, plan.depth, oy0, hwInH, tls3x3In.get());
        }

        for (unsigned f0 = 0; f0 < plan.outputs; ) {
            const unsigned remF = plan.outputs - f0;
            unsigned nf = remF < filtersPerBatch ? remF : filtersPerBatch;
            *packet = {};
            packet->Width = static_cast<uint16_t>(inW);
            packet->Height = static_cast<uint16_t>(hwInH);
            packet->Depth = static_cast<uint16_t>(plan.depth);
            packet->InputZero = plan.xZero;
            packet->OutputZero = 0u;
            packet->Flags = flags;
            unsigned wire = 0;
            while (nf) {
                packet->Filters = static_cast<uint8_t>(nf);
                wire = SunxiPwBankBytes(packet);
                if (wire) break;
                --nf;
            }
            if (nf > 8u && (nf & 7u) && remF > nf) {
                nf &= ~7u;
                packet->Filters = static_cast<uint8_t>(nf);
                wire = SunxiPwBankBytes(packet);
            }
            if (!wire) return submitted ? -1 : 1;

            for (unsigned f = 0; f < nf; ++f) {
                const auto &coeff = plan.filter[f0 + f];
                packet->Scale[f] = 0x3f800000u;
                packet->Bias[f] = coeff.int16Bias;
                std::memcpy(payload + size_t(f) * taps, coeff.weights, taps);
            }
            const unsigned inCh = dw ? nf : plan.depth;
            const size_t inBytes = size_t(inCh) * hwInH * inW;
            if (dw) {
                packStrip(f0, nf, oy0, hwInH, payload + size_t(nf) * taps);
            } else {
                std::memcpy(payload + size_t(nf) * taps, tls3x3In.get(), inBytes);
            }
            const size_t used = sizeof(*packet) + size_t(nf) * taps + inBytes;
            const size_t padEnd = (used + 3u) & ~size_t(3u);
            if (padEnd > used && padEnd <= wire) std::memset(tls3x3Pkt.get() + used, 0, padEnd - used);

            const auto tsub0 = tlsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const int rc = sunxi::SubmitPwBank(device, packet);
            if (rc) return (rc == 1 && !submitted) ? 1 : -1;
            submitted = true;
            if (tlsProf.enabled && dw) {
                tlsProf.dwSubMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tsub0).count();
            }

            const auto *out16 = reinterpret_cast<const int16_t *>(payload);
            for (unsigned f = 0; f < nf; ++f) {
                const unsigned fi = f0 + f;
                const auto &coeff = plan.filter[fi];
                bool satPos = false, satNeg = false;
                RequantInt16Channel(
                    out16 + size_t(f) * hwOutPx,
                    dst + size_t(fi) * outPlane + size_t(oy0) * outW,
                    validPx, coeff.int16Center, coeff.scaleF, plan.yZero, plan.ySign, satPos, satNeg);
                if ((satPos && coeff.int16PosAmbig) || (satNeg && coeff.int16NegAmbig)) {
                    if (!needFallback[fi]) {
                        needFallback[fi] = true;
                        ++fallbackCount;
                    }
                }
            }
            f0 += nf;
        }
    }

    if (fallbackCount) {
        const auto ts0 = tlsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (tlsProf.enabled) {
            if (dw) tlsProf.dwSatFilters += fallbackCount;
            else tlsProf.c3SatFilters += fallbackCount;
        }
        bool doneViaLarge = false;
        if (!dw && sunxi::SupportsLargeBank(device, false)) {
            const bool useLarge3x3 = sunxi::SupportsLarge3x3(device);
            const sunxi::TileGrid grid(p, plan.depth, true, true, useLarge3x3);
            const size_t packedBytes = size_t(grid.tiles) * grid.inputBytes();
            thread_local std::unique_ptr<uint8_t[]> tlsFbPacked, tlsFbBank, tlsFbOut;
            thread_local size_t tlsFbPackedCap = 0, tlsFbOutCap = 0;
            if (tlsFbPackedCap < packedBytes) {
                std::unique_ptr<uint8_t[]> np(new (std::nothrow) uint8_t[packedBytes]);
                if (np) { tlsFbPacked = std::move(np); tlsFbPackedCap = packedBytes; }
            }
            if (!tlsFbBank) tlsFbBank.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_MAX_BYTES]);
            const size_t needOut = size_t(fallbackCount) * outPlane;
            if (tlsFbOutCap < needOut) {
                std::unique_ptr<uint8_t[]> no(new (std::nothrow) uint8_t[needOut]);
                if (no) { tlsFbOut = std::move(no); tlsFbOutCap = needOut; }
            }
            Plan subPlan = {};
            subPlan.plane = p;
            subPlan.depth = plan.depth;
            subPlan.groups = 1u;
            subPlan.inputs = plan.depth;
            subPlan.outputs = fallbackCount;
            subPlan.xZero = plan.xZero;
            subPlan.yZero = plan.yZero;
            subPlan.xSign = plan.xSign;
            subPlan.ySign = plan.ySign;
            subPlan.filter.reset(new (std::nothrow) Plan::Filter[fallbackCount]);
            unsigned mapIdx[sunxi::MaxChannels];
            if (tlsFbPacked && tlsFbBank && tlsFbOut && subPlan.filter) {
                unsigned k = 0;
                for (unsigned fi = 0; fi < plan.outputs; ++fi) {
                    if (!needFallback[fi]) continue;
                    subPlan.filter[k] = plan.filter[fi];
                    mapIdx[k++] = fi;
                }
                for (unsigned t = 0; t < grid.tiles; ++t) {
                    grid.pack(t, src, tlsFbPacked.get() + size_t(t) * grid.inputBytes(), plan.xZero, plan.xSign);
                }
                doneViaLarge = true;
                for (unsigned s = 0; s < fallbackCount; s += SUNXI_LARGE_BANK_FILTERS) {
                    const unsigned cnt = (fallbackCount - s < SUNXI_LARGE_BANK_FILTERS)
                                         ? (fallbackCount - s) : SUNXI_LARGE_BANK_FILTERS;
                    const int lrc = RunFilterBankLarge(
                        device, subPlan, grid, tlsFbPacked.get(), tlsFbOut.get() + size_t(s) * outPlane,
                        s, cnt, false, tlsFbBank.get());
                    if (lrc < 0) return -1;
                    if (lrc > 0) { doneViaLarge = false; break; }
                }
                if (doneViaLarge) {
                    for (unsigned j = 0; j < fallbackCount; ++j) {
                        std::memcpy(dst + size_t(mapIdx[j]) * outPlane, tlsFbOut.get() + size_t(j) * outPlane, outPlane);
                    }
                }
            }
        }
        if (!doneViaLarge) {
            std::unique_ptr<SUNXI_NPU_ESCAPE_BATCH> tiles;
            if (sunxi::SupportsTileBatch(device))
                tiles.reset(new (std::nothrow) SUNXI_NPU_ESCAPE_BATCH{});
            SUNXI_QCONV_WIDE op = {};
            op.InputZero = plan.xZero;
            op.OutputZero = plan.yZero;
            op.FilterZero = 128;
            for (unsigned fi = 0; fi < plan.outputs; ++fi) {
                if (!needFallback[fi]) continue;
                const auto &coeff = plan.filter[fi];
                std::memcpy(op.Filter, coeff.weights, taps);
                op.ScaleBits = coeff.scale;
                op.BiasBits = coeff.bias;
                const uint8_t *chSrc = dw ? (src + size_t(fi) * p.h * p.w) : src;
                uint8_t *chDst = dst + size_t(fi) * outPlane;
                if (sunxi::RunPlane(device, op, p, plan.depth, chSrc, chDst, nullptr,
                                    plan.xSign, plan.ySign, &coeff.rounding, tiles.get(), nullptr))
                    return -1;
            }
        }
        if (tlsProf.enabled) {
            const double sms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
            if (dw) tlsProf.dwSatMs += sms;
            else tlsProf.c3SatMs += sms;
        }
    }
    return 0;
}

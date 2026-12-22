/* SPDX-License-Identifier: GPL-2.0-or-later */
// Native V83 1x1 pointwise convolution bank (Opcode 20). Direct NCHW input
// and output without 3x3 packing or scatter. Uses 8-core INT16 multi-filter
// superblocks + exact per-channel requant when supported, with automatic exact
// UINT8 fallback for any channel with ambiguous INT16 saturation.
// Return 1 only before any output has been published so the caller can fall
// back to RunFilterBankLarge.
static int RunPointwiseBank(SUNXI_NPU_EP_HANDLE device, const Plan &plan,
                            const sunxi::Plane &p, const uint8_t *src, uint8_t *dst)
{
    if (p.kernel != 1u || plan.groups != 1u || p.stride[0] != 1u || p.stride[1] != 1u ||
        p.pad[0] || p.pad[1] || p.pad[2] || p.pad[3] ||
        plan.depth < 2u || plan.depth > SUNXI_PW_BANK_MAX_DEPTH ||
        !sunxi::SupportsPwBank(device))
        return 1;

    const unsigned depth = plan.depth;
    const unsigned N = p.h * p.w;
    const bool weightsPacked = p.packed(depth);
    const bool useInt16 = sunxi::SupportsPwInt16Multi(device) && plan.outputs >= 2u;
    const uint8_t pwFlags = useInt16 ? SUNXI_PW_BANK_FLAG_INT16_MULTI : 0u;
    thread_local std::unique_ptr<uint8_t[]> tlsPwPkt, tlsPwIn, tlsPwReq;
    if (!tlsPwPkt) tlsPwPkt.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
    if (!tlsPwIn)  tlsPwIn.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_INPUT_BYTES]);
    if (!tlsPwPkt || !tlsPwIn) return 1;

    auto *packet = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsPwPkt.get());
    auto *payload = tlsPwPkt.get() + sizeof(*packet);

    auto copyFilter = [&](uint8_t *wDst, unsigned filterIdx) {
        const auto &coeff = plan.filter[filterIdx];
        if (weightsPacked) {
            std::memcpy(wDst, coeff.weights, depth);
        } else {
            for (unsigned c = 0; c < depth; ++c)
                wDst[c] = coeff.weights[9u * c + 4u];
        }
    };

    // Choose filter chunk size and spatial strip geometry (sw x sh).
    // First try fitting all N pixels in a single strip when N <= 4096.
    unsigned filtersPerBatch = plan.outputs < SUNXI_PW_BANK_FILTERS ? plan.outputs : SUNXI_PW_BANK_FILTERS;
    unsigned stripW = 0, stripH = 0, stripLen = 0;
    auto probeGeometry = [&](unsigned nf, unsigned w, unsigned h, uint8_t flags) -> unsigned {
        SUNXI_NPU_PW_BANK probe = {};
        probe.Width = static_cast<uint16_t>(w);
        probe.Height = static_cast<uint16_t>(h);
        probe.Depth = static_cast<uint16_t>(depth);
        probe.Filters = static_cast<uint8_t>(nf);
        probe.Flags = flags;
        return SunxiPwBankBytes(&probe);
    };

    if (N <= SUNXI_PW_BANK_MAX_PIXELS) {
        const unsigned fullW = (p.w <= SUNXI_PW_BANK_MAX_SIDE && p.h <= SUNXI_PW_BANK_MAX_SIDE)
            ? p.w : (N <= SUNXI_PW_BANK_MAX_SIDE ? N : SUNXI_PW_BANK_MAX_SIDE);
        const unsigned fullH = (p.w <= SUNXI_PW_BANK_MAX_SIDE && p.h <= SUNXI_PW_BANK_MAX_SIDE)
            ? p.h : ((N + fullW - 1u) / fullW);
        if (fullH <= SUNXI_PW_BANK_MAX_SIDE && fullW * fullH <= SUNXI_PW_BANK_MAX_PIXELS) {
            unsigned fTry = filtersPerBatch;
            while (fTry >= 16u && !probeGeometry(fTry, fullW, fullH, pwFlags)) --fTry;
            if (useInt16 && fTry > 8u && (fTry & 7u)) fTry &= ~7u;
            if (fTry >= 16u && probeGeometry(fTry, fullW, fullH, pwFlags)) {
                filtersPerBatch = fTry;
                stripW = fullW;
                stripH = fullH;
                stripLen = N;
            }
        }
    }
    if (!stripLen) {
        // Multi-strip: pick a good filter count and maximize strip rows of width 64 (or N).
        unsigned fTry = filtersPerBatch;
        while (fTry > 1u && !probeGeometry(fTry, 1u, 1u, pwFlags)) --fTry;
        if (useInt16 && fTry > 8u && (fTry & 7u)) fTry &= ~7u;
        if (!probeGeometry(fTry, 1u, 1u, pwFlags)) return 1;
        filtersPerBatch = fTry;
        // Prefer keeping strip width up to 64 and rows up to 64.
        const unsigned sw = N < SUNXI_PW_BANK_MAX_SIDE ? N : SUNXI_PW_BANK_MAX_SIDE;
        unsigned sh = SUNXI_PW_BANK_MAX_PIXELS / sw;
        if (sh > SUNXI_PW_BANK_MAX_SIDE) sh = SUNXI_PW_BANK_MAX_SIDE;
        while (sh > 1u && !probeGeometry(filtersPerBatch, sw, sh, pwFlags)) --sh;
        if (!probeGeometry(filtersPerBatch, sw, sh, pwFlags)) {
            // Even 1 row of width sw didn't fit; shrink sw.
            unsigned w = sw;
            while (w > 1u && !probeGeometry(filtersPerBatch, w, 1u, pwFlags)) --w;
            if (!probeGeometry(filtersPerBatch, w, 1u, pwFlags)) return 1;
            stripW = w;
            stripH = 1u;
        } else {
            stripW = sw;
            stripH = sh;
        }
        stripLen = stripW * stripH;
    }

    // Helper: exact UINT8 execution + tie-break rounding for a subset of filters on the current strip.
    auto runExactUint8Subset = [&](const unsigned *fList, unsigned fCount,
                                   unsigned sw, unsigned sh, unsigned len, unsigned offset,
                                   const uint8_t *inBuf, size_t inBytes) -> int {
        if (!fCount) return 0;
        if (!tlsPwReq) tlsPwReq.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
        if (!tlsPwReq) return -1;
        auto *upkt = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsPwReq.get());
        auto *upay = tlsPwReq.get() + sizeof(*upkt);
        const unsigned padded = sw * sh;
        for (unsigned pos = 0; pos < fCount; ) {
            unsigned bn = fCount - pos;
            if (bn > SUNXI_PW_BANK_FILTERS) bn = SUNXI_PW_BANK_FILTERS;
            *upkt = {};
            upkt->Width = static_cast<uint16_t>(sw);
            upkt->Height = static_cast<uint16_t>(sh);
            upkt->Depth = static_cast<uint16_t>(depth);
            upkt->InputZero = plan.xZero;
            upkt->OutputZero = plan.yZero;
            unsigned uwire = 0;
            while (bn) {
                upkt->Filters = static_cast<uint8_t>(bn);
                uwire = SunxiPwBankBytes(upkt);
                if (uwire) break;
                --bn;
            }
            if (!uwire) return -1;
            for (unsigned k = 0; k < bn; ++k) {
                const unsigned fi = fList[pos + k];
                const auto &coeff = plan.filter[fi];
                upkt->Scale[k] = coeff.scale;
                upkt->Bias[k] = coeff.bias;
                copyFilter(upay + size_t(k) * depth, fi);
            }
            std::memcpy(upay + size_t(bn) * depth, inBuf, inBytes);
            const size_t uused = sizeof(*upkt) + size_t(bn) * depth + inBytes;
            const size_t upadEnd = (uused + 3u) & ~size_t(3u);
            if (upadEnd > uused && upadEnd <= uwire) std::memset(tlsPwReq.get() + uused, 0, upadEnd - uused);
            if (sunxi::SubmitPwBank(device, upkt)) return -1;
            // Batch all rounding tie-breaks across this subset using thread_local scratch.
            struct SubReqJob { unsigned k; unsigned fi; unsigned d; };
            SubReqJob subReq[2u * SUNXI_PW_BANK_FILTERS];
            unsigned nSubReq = 0;
            for (unsigned k = 0; k < bn; ++k) {
                const unsigned fi = fList[pos + k];
                const auto &coeff = plan.filter[fi];
                if (!coeff.rounding.active) continue;
                const uint8_t *tile = upay + size_t(k) * padded;
                unsigned need = 0;
                for (unsigned i = 0; i < len; ++i)
                    need |= coeff.rounding.choose[tile[i]];
                if (need & 0x3u) subReq[nSubReq++] = {k, fi, 0u};
                if (need & 0xcu) subReq[nSubReq++] = {k, fi, 1u};
            }
            if (nSubReq) {
                thread_local std::unique_ptr<uint8_t[]> tlsSubReq, tlsSubOrig;
                if (!tlsSubReq) tlsSubReq.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
                if (!tlsSubOrig) tlsSubOrig.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_FILTERS * SUNXI_PW_BANK_MAX_PIXELS]);
                if (!tlsSubReq || !tlsSubOrig) return -1;
                bool copied[SUNXI_PW_BANK_FILTERS] = {};
                for (unsigned r = 0; r < nSubReq; ++r) {
                    const unsigned k = subReq[r].k;
                    if (!copied[k]) {
                        std::memcpy(tlsSubOrig.get() + size_t(k) * padded, upay + size_t(k) * padded, len);
                        copied[k] = true;
                    }
                }
                auto *rpkt = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsSubReq.get());
                auto *rpay = tlsSubReq.get() + sizeof(*rpkt);
                for (unsigned rp = 0; rp < nSubReq; ) {
                    unsigned rn = nSubReq - rp;
                    if (rn > SUNXI_PW_BANK_FILTERS) rn = SUNXI_PW_BANK_FILTERS;
                    *rpkt = {};
                    rpkt->Width = static_cast<uint16_t>(sw);
                    rpkt->Height = static_cast<uint16_t>(sh);
                    rpkt->Depth = static_cast<uint16_t>(depth);
                    rpkt->InputZero = plan.xZero;
                    rpkt->OutputZero = plan.yZero;
                    unsigned rwire = 0;
                    while (rn) {
                        rpkt->Filters = static_cast<uint8_t>(rn);
                        rwire = SunxiPwBankBytes(rpkt);
                        if (rwire) break;
                        --rn;
                    }
                    if (!rwire) return -1;
                    for (unsigned r = 0; r < rn; ++r) {
                        const unsigned fi = subReq[rp + r].fi;
                        const unsigned d = subReq[rp + r].d;
                        const auto &coeff = plan.filter[fi];
                        rpkt->Scale[r] = coeff.rounding.alternate[d];
                        rpkt->Bias[r] = coeff.bias;
                        copyFilter(rpay + size_t(r) * depth, fi);
                    }
                    std::memcpy(rpay + size_t(rn) * depth, inBuf, inBytes);
                    const size_t rused = sizeof(*rpkt) + size_t(rn) * depth + inBytes;
                    const size_t rpadEnd = (rused + 3u) & ~size_t(3u);
                    if (rpadEnd > rused && rpadEnd <= rwire) std::memset(tlsSubReq.get() + rused, 0, rpadEnd - rused);
                    if (sunxi::SubmitPwBank(device, rpkt)) return -1;
                    for (unsigned r = 0; r < rn; ++r) {
                        const unsigned k = subReq[rp + r].k;
                        const unsigned fi = subReq[rp + r].fi;
                        const unsigned d = subReq[rp + r].d;
                        const auto &coeff = plan.filter[fi];
                        const uint8_t *next = rpay + size_t(r) * padded;
                        const uint8_t *orig = tlsSubOrig.get() + size_t(k) * padded;
                        uint8_t *tile = upay + size_t(k) * padded;
                        for (unsigned i = 0; i < len; ++i) {
                            const unsigned mask = coeff.rounding.choose[orig[i]] >> (d * 2u);
                            const int change = int(next[i]) - int(orig[i]);
                            if ((change == -1 && (mask & 1u)) || (change == 1 && (mask & 2u)))
                                tile[i] = next[i];
                        }
                    }
                    rp += rn;
                }
            }
            for (unsigned k = 0; k < bn; ++k) {
                const unsigned fi = fList[pos + k];
                const uint8_t *tile = upay + size_t(k) * padded;
                uint8_t *dOut = dst + size_t(fi) * N + offset;
                CopyXorBytes(dOut, tile, len, plan.ySign);
            }
            pos += bn;
        }
        return 0;
    };

    bool submitted = false;
    for (unsigned offset = 0; offset < N; offset += stripLen) {
        const unsigned len = (N - offset < stripLen) ? (N - offset) : stripLen;
        unsigned sw = stripW, sh = stripH;
        if (len < stripLen) {
            sw = len < SUNXI_PW_BANK_MAX_SIDE ? len : SUNXI_PW_BANK_MAX_SIDE;
            sh = (len + sw - 1u) / sw;
        }
        const unsigned padded = sw * sh;
        const size_t inBytes = size_t(depth) * padded;
        // Stage this spatial strip ONCE into cacheable tlsPwIn, then reuse across ALL filter batches!
        uint8_t *inBuf = tlsPwIn.get();
        if (offset == 0 && len == N && padded == N) {
            CopyXorBytes(inBuf, src, inBytes, plan.xSign);
        } else {
            for (unsigned c = 0; c < depth; ++c) {
                const uint8_t *sRow = src + size_t(c) * N + offset;
                uint8_t *dRow = inBuf + size_t(c) * padded;
                CopyXorBytes(dRow, sRow, len, plan.xSign);
                if (padded > len) std::memset(dRow + len, plan.xZero, padded - len);
            }
        }

        unsigned stripSatList[sunxi::MaxChannels];
        unsigned stripNSat = 0;

        for (unsigned f0 = 0; f0 < plan.outputs; ) {
            const unsigned remF = plan.outputs - f0;
            unsigned nf = remF < filtersPerBatch ? remF : filtersPerBatch;
            *packet = {};
            packet->Width = static_cast<uint16_t>(sw);
            packet->Height = static_cast<uint16_t>(sh);
            packet->Depth = static_cast<uint16_t>(depth);
            packet->InputZero = plan.xZero;
            packet->OutputZero = useInt16 ? 0u : plan.yZero;
            packet->Flags = pwFlags;
            unsigned wire = 0;
            while (nf) {
                packet->Filters = static_cast<uint8_t>(nf);
                wire = SunxiPwBankBytes(packet);
                if (wire) break;
                --nf;
            }
            if (useInt16 && nf > 8u && (nf & 7u) && remF > nf) {
                nf &= ~7u;
                packet->Filters = static_cast<uint8_t>(nf);
                wire = SunxiPwBankBytes(packet);
            }
            if (!wire) return submitted ? -1 : 1;

            for (unsigned f = 0; f < nf; ++f) {
                const auto &coeff = plan.filter[f0 + f];
                if (useInt16) {
                    packet->Scale[f] = 0x3f800000u;
                    packet->Bias[f] = coeff.int16Bias;
                } else {
                    packet->Scale[f] = coeff.scale;
                    packet->Bias[f] = coeff.bias;
                }
                copyFilter(payload + size_t(f) * depth, f0 + f);
            }
            std::memcpy(payload + size_t(nf) * depth, inBuf, inBytes);
            const size_t used = sizeof(*packet) + size_t(nf) * depth + inBytes;
            const size_t padEnd = (used + 3u) & ~size_t(3u);
            if (padEnd > used && padEnd <= wire) std::memset(tlsPwPkt.get() + used, 0, padEnd - used);

            const auto tsub0 = tlsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const int rc = sunxi::SubmitPwBank(device, packet);
            if (rc) return (rc == 1 && !submitted) ? 1 : -1;
            submitted = true;
            if (tlsProf.enabled) {
                ++tlsProf.pwBatches;
                tlsProf.pwSubMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tsub0).count();
            }

            if (useInt16) {
                const auto *out16 = reinterpret_cast<const int16_t *>(payload);
                for (unsigned f = 0; f < nf; ++f) {
                    const unsigned fi = f0 + f;
                    const auto &coeff = plan.filter[fi];
                    bool satPos = false, satNeg = false;
                    RequantInt16Channel(
                        out16 + size_t(f) * padded,
                        dst + size_t(fi) * N + offset,
                        len, coeff.int16Center, coeff.scaleF, plan.yZero, plan.ySign, satPos, satNeg);
                    if ((satPos && coeff.int16PosAmbig) || (satNeg && coeff.int16NegAmbig))
                        stripSatList[stripNSat++] = fi;
                }
                f0 += nf;
                continue;
            }

            // Collect any rounding tie-breaks across all filters in this batch!
            struct ReqJob { unsigned f; unsigned d; };
            ReqJob reqJobs[2u * SUNXI_PW_BANK_FILTERS];
            unsigned nReq = 0;
            for (unsigned f = 0; f < nf; ++f) {
                const auto &coeff = plan.filter[f0 + f];
                if (!coeff.rounding.active) continue;
                const uint8_t *tile = payload + size_t(f) * padded;
                unsigned need = 0;
                for (unsigned i = 0; i < len; ++i)
                    need |= coeff.rounding.choose[tile[i]];
                if (need & 0x3u) reqJobs[nReq++] = {f, 0u};
                if (need & 0xcu) reqJobs[nReq++] = {f, 1u};
            }
            if (nReq) {
                if (!tlsPwReq) tlsPwReq.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
                if (!tlsPwReq) return -1;
                auto *rpkt = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsPwReq.get());
                auto *rpay = tlsPwReq.get() + sizeof(*rpkt);
                // Snapshot original bytes only for filters that need rounding.
                thread_local std::unique_ptr<uint8_t[]> tlsPwOrig;
                if (!tlsPwOrig) tlsPwOrig.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_FILTERS * SUNXI_PW_BANK_MAX_PIXELS]);
                if (!tlsPwOrig) return -1;
                bool copiedOrig[SUNXI_PW_BANK_FILTERS] = {};
                for (unsigned k = 0; k < nReq; ++k) {
                    const unsigned f = reqJobs[k].f;
                    if (!copiedOrig[f]) {
                        std::memcpy(tlsPwOrig.get() + size_t(f) * padded, payload + size_t(f) * padded, len);
                        copiedOrig[f] = true;
                    }
                }
                for (unsigned pos = 0; pos < nReq; ) {
                    unsigned batchN = nReq - pos;
                    if (batchN > nf) batchN = nf;
                    *rpkt = {};
                    rpkt->Width = static_cast<uint16_t>(sw);
                    rpkt->Height = static_cast<uint16_t>(sh);
                    rpkt->Depth = static_cast<uint16_t>(depth);
                    rpkt->InputZero = plan.xZero;
                    rpkt->OutputZero = plan.yZero;
                    unsigned rwire = 0;
                    while (batchN) {
                        rpkt->Filters = static_cast<uint8_t>(batchN);
                        rwire = SunxiPwBankBytes(rpkt);
                        if (rwire) break;
                        --batchN;
                    }
                    if (!rwire) return -1;
                    for (unsigned k = 0; k < batchN; ++k) {
                        const unsigned f = reqJobs[pos + k].f;
                        const unsigned d = reqJobs[pos + k].d;
                        const auto &coeff = plan.filter[f0 + f];
                        rpkt->Scale[k] = coeff.rounding.alternate[d];
                        rpkt->Bias[k] = coeff.bias;
                        copyFilter(rpay + size_t(k) * depth, f0 + f);
                    }
                    std::memcpy(rpay + size_t(batchN) * depth, inBuf, inBytes);
                    const size_t rused = sizeof(*rpkt) + size_t(batchN) * depth + inBytes;
                    if (rused < rwire) std::memset(tlsPwReq.get() + rused, 0, rwire - rused);
                    if (sunxi::SubmitPwBank(device, rpkt)) return -1;
                    for (unsigned k = 0; k < batchN; ++k) {
                        const unsigned f = reqJobs[pos + k].f;
                        const unsigned d = reqJobs[pos + k].d;
                        const auto &coeff = plan.filter[f0 + f];
                        const uint8_t *next = rpay + size_t(k) * padded;
                        const uint8_t *orig = tlsPwOrig.get() + size_t(f) * padded;
                        uint8_t *tile = payload + size_t(f) * padded;
                        for (unsigned i = 0; i < len; ++i) {
                            const unsigned mask = coeff.rounding.choose[orig[i]] >> (d * 2u);
                            const int change = int(next[i]) - int(orig[i]);
                            if ((change == -1 && (mask & 1u)) || (change == 1 && (mask & 2u)))
                                tile[i] = next[i];
                        }
                    }
                    pos += batchN;
                }
            }

            // Publish directly to NCHW output!
            if (offset == 0 && len == N && padded == N && !plan.ySign) {
                std::memcpy(dst + size_t(f0) * N, payload, size_t(nf) * N);
            } else {
                for (unsigned f = 0; f < nf; ++f) {
                    const uint8_t *sOut = payload + size_t(f) * padded;
                    uint8_t *dOut = dst + size_t(f0 + f) * N + offset;
                    if (!plan.ySign) {
                        std::memcpy(dOut, sOut, len);
                    } else {
                        for (unsigned i = 0; i < len; ++i) dOut[i] = sOut[i] ^ plan.ySign;
                    }
                }
            }
            f0 += nf;
        }
        if (stripNSat) {
            const auto ts0 = tlsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (tlsProf.enabled) { tlsProf.pwSatFilters += stripNSat; ++tlsProf.pwSatCalls; }
            if (runExactUint8Subset(stripSatList, stripNSat, sw, sh, len, offset, inBuf, inBytes) != 0)
                return -1;
            if (tlsProf.enabled) {
                tlsProf.pwSatMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
            }
        }
    }
    return 0;
}

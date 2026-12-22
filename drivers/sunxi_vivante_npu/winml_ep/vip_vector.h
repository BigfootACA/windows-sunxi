/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "qconv_tiles.h"
#include <cmath>
#include <memory>
#include <new>

namespace sunxi {
// Apply one linear form to independent vectors. A short vector uses the
// centre taps of the VIP planes. Longer vectors use disjoint 3x3 windows.
// The host gathers bytes and strips the halo. All dot products, bias,
// rescaling and saturation take place on the VIP.
template<class Read, class Write>
inline bool Linear(SUNXI_NPU_EP_HANDLE device, size_t n, unsigned taps, const uint8_t *weights,
                   uint8_t zero, int32_t bias, float scale, uint8_t outZero, Read read, Write write,
                   uint32_t *sequence = nullptr)
{
    if (!device || !taps || taps > SUNXI_WIDE_WEIGHTS || !(scale > 0) ||
        !std::isnormal(scale)) return false;
    uint32_t scaleBits = 0;
    std::memcpy(&scaleBits, &scale, sizeof(scale));
    // Fast path: native V83 1x1 pointwise bank (direct NCHW, up to 4096 elements/tile,
    // multi-tile batched in one Escape, zero 3x3 packing overhead).
    if (taps >= 2u && taps <= SUNXI_PW_BANK_MAX_DEPTH && SupportsPwBank(device)) {
        SUNXI_NPU_PW_BANK probe = {};
        probe.Depth = static_cast<uint16_t>(taps);
        probe.Filters = 1;
        probe.Tiles = 1;
        unsigned sw = n < SUNXI_PW_BANK_MAX_SIDE ? static_cast<unsigned>(n) : SUNXI_PW_BANK_MAX_SIDE;
        unsigned sh = static_cast<unsigned>((n + sw - 1) / sw);
        if (sh > SUNXI_PW_BANK_MAX_SIDE) sh = SUNXI_PW_BANK_MAX_SIDE;
        if (sw * sh > SUNXI_PW_BANK_MAX_PIXELS) sh = SUNXI_PW_BANK_MAX_PIXELS / sw;
        while (sh > 1u) {
            probe.Width = static_cast<uint16_t>(sw);
            probe.Height = static_cast<uint16_t>(sh);
            if (SunxiPwBankBytes(&probe)) break;
            --sh;
        }
        probe.Width = static_cast<uint16_t>(sw);
        probe.Height = static_cast<uint16_t>(sh);
        if (!SunxiPwBankBytes(&probe)) {
            while (sw > 1u) {
                --sw;
                probe.Width = static_cast<uint16_t>(sw);
                probe.Height = 1;
                if (SunxiPwBankBytes(&probe)) break;
            }
        }
        if (SunxiPwBankBytes(&probe)) {
            const unsigned perTile = sw * sh;
            unsigned maxT = SUNXI_PW_BANK_TILES;
            while (maxT > 1u) {
                probe.Tiles = static_cast<uint8_t>(maxT);
                if (SunxiPwBankBytes(&probe)) break;
                --maxT;
            }
            thread_local std::unique_ptr<uint8_t[]> tlsPwLin;
            if (!tlsPwLin) tlsPwLin.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
            if (tlsPwLin) {
                auto *pkt = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsPwLin.get());
                auto *pay = tlsPwLin.get() + sizeof(*pkt);
                bool ok = true;
                for (size_t start = 0; start < n; ) {
                    const size_t rem = n - start;
                    const size_t needT = (rem + perTile - 1) / perTile;
                    unsigned tw = sw, th = sh, count = 1;
                    if (needT == 1u && rem < perTile) {
                        tw = rem < SUNXI_PW_BANK_MAX_SIDE ? static_cast<unsigned>(rem) : SUNXI_PW_BANK_MAX_SIDE;
                        th = static_cast<unsigned>((rem + tw - 1) / tw);
                    } else {
                        count = needT < maxT ? static_cast<unsigned>(needT) : maxT;
                    }
                    const unsigned padded = tw * th;
                    *pkt = {};
                    pkt->Width = static_cast<uint16_t>(tw);
                    pkt->Height = static_cast<uint16_t>(th);
                    pkt->Depth = static_cast<uint16_t>(taps);
                    pkt->Filters = 1;
                    pkt->Tiles = static_cast<uint8_t>(count);
                    pkt->InputZero = zero;
                    pkt->OutputZero = outZero;
                    pkt->Scale[0] = scaleBits;
                    pkt->Bias[0] = static_cast<uint32_t>(bias);
                    const unsigned wire = SunxiPwBankBytes(pkt);
                    if (!wire) { ok = false; break; }
                    std::memcpy(pay, weights, taps);
                    uint8_t *inBase = pay + taps;
                    const size_t tileBytes = size_t(taps) * padded;
                    for (unsigned ti = 0; ti < count; ++ti) {
                        const size_t tStart = start + size_t(ti) * padded;
                        const unsigned len = static_cast<unsigned>(n - tStart < padded ? n - tStart : padded);
                        uint8_t *tIn = inBase + size_t(ti) * tileBytes;
                        for (unsigned t = 0; t < taps; ++t) {
                            uint8_t *ch = tIn + size_t(t) * padded;
                            for (unsigned j = 0; j < len; ++j)
                                ch[j] = read(tStart + j, t);
                            if (padded > len) std::memset(ch + len, zero, padded - len);
                        }
                    }
                    const size_t used = sizeof(*pkt) + taps + size_t(count) * tileBytes;
                    if (used < wire) std::memset(tlsPwLin.get() + used, 0, wire - used);
                    const int rc = SubmitPwBank(device, pkt);
                    if (rc) {
                        if (rc == 1 && start == 0) { ok = false; break; }
                        return false;
                    }
                    if (sequence) *sequence = pkt->Sequence;
                    for (unsigned ti = 0; ti < count; ++ti) {
                        const size_t tStart = start + size_t(ti) * padded;
                        const unsigned len = static_cast<unsigned>(n - tStart < padded ? n - tStart : padded);
                        const uint8_t *tOut = pay + size_t(ti) * padded;
                        for (unsigned j = 0; j < len; ++j) write(tStart + j, tOut[j]);
                    }
                    start += size_t(count) * padded;
                }
                if (ok) return true;
            }
        }
    }
    SUNXI_QCONV_WIDE op = {};
    Plane layout;
    layout.kernel = 1;
    layout.filter(op.Filter, weights, taps);
    op.InputZero = zero;
    op.FilterZero = 128;
    op.OutputZero = outZero;
    op.BiasBits = static_cast<uint32_t>(bias);
    op.ScaleBits = scaleBits;
    const unsigned channels = layout.hwDepth(taps);
    op.ExtraChannels = static_cast<uint8_t>(channels - 1);
    const unsigned step = layout.packed(taps) ? 3 : 1;
    const unsigned side = (TileSide(channels) - 1) / step + 1;
    const unsigned perTile = side * side;
    if (n > perTile && SupportsLargeBankDyn(device)) {
        const unsigned width = (side - 1) * step + 3, height = width;
        const unsigned inBytes = channels * width * height;
        const unsigned outW = width - 2u;
        const unsigned outVals = outW * outW;
        const unsigned weightBytes = 9u * channels;
        SUNXI_NPU_BANK_LARGE probe = {};
        probe.Width = width;
        probe.Height = height;
        probe.Depth = static_cast<uint8_t>(channels);
        probe.Filters = 1;
        probe.InputZero = zero;
        probe.OutputZero = outZero;
        unsigned maxT = SUNXI_LARGE_BANK_TILES;
        while (maxT > 1u) {
            probe.Tiles = static_cast<uint8_t>(maxT);
            if (SunxiLargeBankBytes(&probe)) break;
            --maxT;
        }
        if (maxT >= 2u) {
            thread_local std::unique_ptr<uint8_t[]> tlsLinearBank;
            if (!tlsLinearBank)
                tlsLinearBank.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_MAX_BYTES]);
            if (tlsLinearBank) {
                auto *packet = reinterpret_cast<SUNXI_NPU_BANK_LARGE *>(tlsLinearBank.get());
                auto *payload = tlsLinearBank.get() + sizeof(*packet);
                bool ok = true;
                for (size_t start = 0; start < n; ) {
                    const size_t rem = n - start;
                    const size_t needTiles = (rem + perTile - 1) / perTile;
                    if (needTiles == 1u) {
                        // Fall through to single-tile fast path for a small tail.
                        const unsigned len = static_cast<unsigned>(rem);
                        const unsigned cols = len < side ? len : side;
                        const unsigned rows = (len + cols - 1) / cols;
                        const unsigned tw = (cols - 1) * step + 3, th = (rows - 1) * step + 3;
                        op.Width = tw;
                        op.Height = th;
                        std::memset(op.Input, zero, channels * tw * th);
                        const unsigned planeStride = tw * th;
                        for (unsigned t = 0; t < taps; ++t) {
                            const unsigned pos = step == 3 ? t : 9 * t + 4;
                            auto *line = op.Input + (pos / 9) * planeStride + (pos % 9 / 3) * tw + pos % 3;
                            unsigned r = 0, c = 0;
                            for (unsigned j = 0; j < len; ++j) {
                                line[(r * tw + c) * step] = read(start + j, t);
                                if (++c == cols) { c = 0; ++r; }
                            }
                        }
                        uint8_t out[SUNXI_QCONV_MAX_OUTPUT];
                        if (SunxiNpuEpRunWide(device, &op, out, sizeof(out), sequence)) return false;
                        unsigned r = 0, c = 0;
                        const unsigned ow = tw - 2u;
                        for (unsigned j = 0; j < len; ++j) {
                            write(start + j, out[(r * ow + c) * step]);
                            if (++c == cols) { c = 0; ++r; }
                        }
                        return true;
                    }
                    const unsigned count = needTiles < maxT ? static_cast<unsigned>(needTiles) : maxT;
                    *packet = {};
                    packet->Width = width;
                    packet->Height = height;
                    packet->Depth = static_cast<uint8_t>(channels);
                    packet->Filters = 1;
                    packet->Tiles = static_cast<uint8_t>(count);
                    packet->InputZero = zero;
                    packet->OutputZero = outZero;
                    packet->Scale[0] = op.ScaleBits;
                    packet->Bias[0] = op.BiasBits;
                    const unsigned wire = SunxiLargeBankBytes(packet);
                    if (!wire) { ok = false; break; }
                    std::memcpy(payload, op.Filter, weightBytes);
                    uint8_t *inBase = payload + weightBytes;
                    std::memset(inBase, zero, size_t(count) * inBytes);
                    const unsigned planeStride = width * height;
                    for (unsigned ti = 0; ti < count; ++ti) {
                        const size_t tileStart = start + size_t(ti) * perTile;
                        const unsigned len = static_cast<unsigned>(n - tileStart < perTile ? n - tileStart : perTile);
                        uint8_t *tileIn = inBase + size_t(ti) * inBytes;
                        for (unsigned t = 0; t < taps; ++t) {
                            const unsigned pos = step == 3 ? t : 9 * t + 4;
                            auto *line = tileIn + (pos / 9) * planeStride + (pos % 9 / 3) * width + pos % 3;
                            unsigned r = 0, c = 0;
                            for (unsigned j = 0; j < len; ++j) {
                                line[(r * width + c) * step] = read(tileStart + j, t);
                                if (++c == side) { c = 0; ++r; }
                            }
                        }
                    }
                    const size_t used = sizeof(*packet) + weightBytes + size_t(count) * inBytes;
                    if (used < wire) std::memset(tlsLinearBank.get() + used, 0, wire - used);
                    const int rc = SubmitLargeBank(device, packet);
                    if (rc) {
                        if (rc == 1 && start == 0) { ok = false; break; }
                        return false;
                    }
                    if (sequence) *sequence = packet->Sequence;
                    for (unsigned ti = 0; ti < count; ++ti) {
                        const size_t tileStart = start + size_t(ti) * perTile;
                        const unsigned len = static_cast<unsigned>(n - tileStart < perTile ? n - tileStart : perTile);
                        const uint8_t *tileOut = payload + size_t(ti) * outVals;
                        unsigned r = 0, c = 0;
                        for (unsigned j = 0; j < len; ++j) {
                            write(tileStart + j, tileOut[(r * outW + c) * step]);
                            if (++c == side) { c = 0; ++r; }
                        }
                    }
                    start += size_t(count) * perTile;
                }
                if (ok) return true;
            }
        }
    }
    uint8_t out[SUNXI_QCONV_MAX_OUTPUT];
    for (size_t start = 0; start < n; ) {
        const unsigned len = static_cast<unsigned>(n - start < perTile ? n - start : perTile);
        const unsigned cols = len < side ? len : side;
        const unsigned rows = (len + cols - 1) / cols;
        const unsigned width = (cols - 1) * step + 3, height = (rows - 1) * step + 3;
        op.Width = width;
        op.Height = height;
        std::memset(op.Input, zero, channels * width * height);
        const unsigned planeStride = width * height;
        for (unsigned t = 0; t < taps; ++t) {
            unsigned pos = step == 3 ? t : 9 * t + 4;
            auto *line = op.Input + (pos / 9) * planeStride + (pos % 9 / 3) * width + pos % 3;
            unsigned r = 0, c = 0;
            for (unsigned j = 0; j < len; ++j) {
                line[(r * width + c) * step] = read(start + j, t);
                if (++c == cols) { c = 0; ++r; }
            }
        }
        if (SunxiNpuEpRunWide(device, &op, out, sizeof(out), sequence)) return false;
        unsigned r = 0, c = 0;
        const unsigned ow = width - 2u;
        for (unsigned j = 0; j < len; ++j) {
            write(start + j, out[(r * ow + c) * step]);
            if (++c == cols) { c = 0; ++r; }
        }
        start += len;
    }
    return true;
}

// Quantized matrix product with pretransposed, centered columns. Feed
// the same row block to every column bank. A return of 1 is only valid
// before the first packet executes and selects the single-column path.
template<class Read, class Write>
inline int QuantizedBank(SUNXI_NPU_EP_HANDLE device, unsigned rows, unsigned taps, unsigned cols,
                         const uint8_t *weights, uint8_t zero, const float *scales, uint8_t outZero,
                         Read read, Write write)
{
    if (cols < 2 || !SupportsBank(device)) return 1;
    if (!rows || !taps || taps > SUNXI_WIDE_WEIGHTS || !weights || !scales) return -1;
    // Fast path: native V83 1x1 pointwise bank (zero 3x3 halo packing, up to 128 cols/escape).
    if (taps >= 2u && taps <= SUNXI_PW_BANK_MAX_DEPTH && SupportsPwBank(device)) {
        auto probeGeom = [&](unsigned nf, unsigned w, unsigned h) -> unsigned {
            SUNXI_NPU_PW_BANK pr = {};
            pr.Width = static_cast<uint16_t>(w);
            pr.Height = static_cast<uint16_t>(h);
            pr.Depth = static_cast<uint16_t>(taps);
            pr.Filters = static_cast<uint8_t>(nf);
            return SunxiPwBankBytes(&pr);
        };
        unsigned filtersPerBatch = cols < SUNXI_PW_BANK_FILTERS ? cols : SUNXI_PW_BANK_FILTERS;
        unsigned stripW = 0, stripH = 0, stripLen = 0;
        if (rows <= SUNXI_PW_BANK_MAX_PIXELS) {
            const unsigned fullW = rows < SUNXI_PW_BANK_MAX_SIDE ? rows : SUNXI_PW_BANK_MAX_SIDE;
            const unsigned fullH = (rows + fullW - 1u) / fullW;
            if (fullH <= SUNXI_PW_BANK_MAX_SIDE && fullW * fullH <= SUNXI_PW_BANK_MAX_PIXELS) {
                const unsigned minF = filtersPerBatch < 16u ? filtersPerBatch : 16u;
                unsigned fTry = filtersPerBatch;
                while (fTry >= minF && !probeGeom(fTry, fullW, fullH)) --fTry;
                if (fTry >= minF && probeGeom(fTry, fullW, fullH)) {
                    filtersPerBatch = fTry;
                    stripW = fullW;
                    stripH = fullH;
                    stripLen = rows;
                }
            }
        }
        if (!stripLen) {
            unsigned fTry = filtersPerBatch;
            while (fTry > 1u && !probeGeom(fTry, 1u, 1u)) --fTry;
            if (probeGeom(fTry, 1u, 1u)) {
                filtersPerBatch = fTry;
                const unsigned sw = rows < SUNXI_PW_BANK_MAX_SIDE ? rows : SUNXI_PW_BANK_MAX_SIDE;
                unsigned sh = SUNXI_PW_BANK_MAX_PIXELS / sw;
                if (sh > SUNXI_PW_BANK_MAX_SIDE) sh = SUNXI_PW_BANK_MAX_SIDE;
                while (sh > 1u && !probeGeom(filtersPerBatch, sw, sh)) --sh;
                if (probeGeom(filtersPerBatch, sw, sh)) {
                    stripW = sw;
                    stripH = sh;
                    stripLen = sw * sh;
                } else {
                    unsigned w = sw;
                    while (w > 1u && !probeGeom(filtersPerBatch, w, 1u)) --w;
                    if (probeGeom(filtersPerBatch, w, 1u)) {
                        stripW = w;
                        stripH = 1u;
                        stripLen = w;
                    }
                }
            }
        }
        if (stripLen) {
            thread_local std::unique_ptr<uint8_t[]> tlsQMatPkt, tlsQMatIn;
            if (!tlsQMatPkt) tlsQMatPkt.reset(new (std::nothrow) uint8_t[SUNXI_PW_BANK_MAX_BYTES]);
            if (!tlsQMatIn)  tlsQMatIn.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_INPUT_BYTES]);
            if (tlsQMatPkt && tlsQMatIn) {
                auto *pkt = reinterpret_cast<SUNXI_NPU_PW_BANK *>(tlsQMatPkt.get());
                auto *pay = tlsQMatPkt.get() + sizeof(*pkt);
                uint8_t *inBuf = tlsQMatIn.get();
                bool submitted = false, fallback = false;
                for (unsigned offset = 0; offset < rows && !fallback; offset += stripLen) {
                    const unsigned len = rows - offset < stripLen ? rows - offset : stripLen;
                    unsigned sw = stripW, sh = stripH;
                    if (len < stripLen) {
                        sw = len < SUNXI_PW_BANK_MAX_SIDE ? len : SUNXI_PW_BANK_MAX_SIDE;
                        sh = (len + sw - 1u) / sw;
                    }
                    const unsigned padded = sw * sh;
                    const size_t inBytes = size_t(taps) * padded;
                    if (padded == 1u) {
                        for (unsigned c = 0; c < taps; ++c) inBuf[c] = read(offset, c);
                    } else {
                        for (unsigned c = 0; c < taps; ++c) {
                            uint8_t *ch = inBuf + size_t(c) * padded;
                            for (unsigned r = 0; r < len; ++r) ch[r] = read(offset + r, c);
                            if (padded > len) std::memset(ch + len, zero, padded - len);
                        }
                    }
                    for (unsigned j = 0; j < cols; ) {
                        const unsigned remF = cols - j;
                        unsigned nf = remF < filtersPerBatch ? remF : filtersPerBatch;
                        *pkt = {};
                        pkt->Width = static_cast<uint16_t>(sw);
                        pkt->Height = static_cast<uint16_t>(sh);
                        pkt->Depth = static_cast<uint16_t>(taps);
                        pkt->InputZero = zero;
                        pkt->OutputZero = outZero;
                        unsigned wire = 0;
                        while (nf) {
                            pkt->Filters = static_cast<uint8_t>(nf);
                            wire = SunxiPwBankBytes(pkt);
                            if (wire) break;
                            --nf;
                        }
                        if (!wire) {
                            if (!submitted) { fallback = true; break; }
                            return -1;
                        }
                        for (unsigned f = 0; f < nf; ++f) {
                            std::memcpy(&pkt->Scale[f], scales + j + f, sizeof(float));
                            std::memcpy(pay + size_t(f) * taps, weights + size_t(j + f) * taps, taps);
                        }
                        std::memcpy(pay + size_t(nf) * taps, inBuf, inBytes);
                        const size_t used = sizeof(*pkt) + size_t(nf) * taps + inBytes;
                        if (used < wire) std::memset(tlsQMatPkt.get() + used, 0, wire - used);
                        const int rc = SubmitPwBank(device, pkt);
                        if (rc) {
                            if (rc == 1 && !submitted) { fallback = true; break; }
                            return -1;
                        }
                        submitted = true;
                        for (unsigned f = 0; f < nf; ++f) {
                            const uint8_t *sOut = pay + size_t(f) * padded;
                            for (unsigned r = 0; r < len; ++r)
                                write(size_t(offset + r) * cols + j + f, sOut[r]);
                        }
                        j += nf;
                    }
                }
                if (!fallback) return 0;
            }
        }
    }
    const bool large = SupportsLargeBank(device);
    const bool dyn = SupportsLargeBankDyn(device);
    const size_t pktMax = large ? SUNXI_LARGE_BANK_MAX_BYTES : SUNXI_BANK_MAX_BYTES;
    const unsigned maxFilters = large ? SUNXI_LARGE_BANK_FILTERS : SUNXI_BANK_FILTERS;
    const unsigned maxTiles = large ? (dyn ? SUNXI_LARGE_BANK_TILES : 32u) : SUNXI_BATCH_MAX;
    const unsigned maxJobs = large ? (dyn ? SUNXI_LARGE_BANK_JOBS : 256u) : (SUNXI_BANK_FILTERS * SUNXI_BATCH_MAX);
    Plane layout;
    layout.kernel = 1;
    layout.h = 1;
    layout.w = rows;
    const TileGrid grid(layout,taps,true,large);
    const unsigned scratchTiles = grid.tiles < maxTiles ? grid.tiles : maxTiles;
    std::unique_ptr<uint8_t[]> storage(new (std::nothrow)
        uint8_t[pktMax + size_t(scratchTiles)*SUNXI_QCONV_MAX_INPUT]);
    if (!storage) return 1;
    const unsigned width = grid.width(), height = grid.height();
    const unsigned values = grid.values(), bytes = grid.inputBytes();
    const unsigned count = grid.rows*grid.cols, stride = 9u*grid.channels;
    auto *scratch = storage.get()+pktMax;
    for (unsigned first = 0; first < grid.tiles; ) {
        unsigned tileLimit = scratchTiles;
        if (large) {
            const unsigned byJobs = maxJobs / (cols < maxFilters ? cols : maxFilters);
            if (byJobs < tileLimit) tileLimit = byJobs ? byJobs : 1u;
        }
        const unsigned tiles = grid.tiles-first < tileLimit ? grid.tiles-first : tileLimit;
        std::memset(scratch,zero,tiles*bytes);
        for (unsigned t = 0; t < tiles; ++t) {
            const size_t offset = size_t(first+t)*count;
            for (unsigned r = 0; r < count && offset+r < rows; ++r) {
                auto *cell = scratch+t*bytes+(r/grid.cols)*width*grid.dy+(r%grid.cols)*grid.dx;
                for (unsigned i = 0; i < taps; ++i) {
                    const unsigned tap = grid.packed ? i : 9*i+4;
                    cell[(tap/9)*width*height + (tap%9/3)*width + tap%3] = read(offset+r,i);
                }
            }
        }
        for (unsigned j = 0; j < cols; ) {
            const unsigned left = cols-j;
            const unsigned fCap = large && tiles > 0 ?
                (maxJobs / tiles < maxFilters ? maxJobs / tiles : maxFilters) : maxFilters;
            // Leave at least two filters for the last packet when Filters==1 is not supported.
            const unsigned filters = (!dyn && left == fCap+1u) ? fCap-1u :
                                     left < fCap ? left : fCap;
            if (large) {
                auto *packet = reinterpret_cast<SUNXI_NPU_BANK_LARGE *>(storage.get());
                auto *payload = storage.get()+sizeof(*packet);
                *packet = {};
                packet->Width = width;
                packet->Height = height;
                packet->Depth = static_cast<uint8_t>(grid.channels);
                packet->Tiles = static_cast<uint8_t>(tiles);
                packet->Filters = static_cast<uint8_t>(filters);
                packet->InputZero = zero;
                packet->OutputZero = outZero;
                const unsigned wire = SunxiLargeBankBytes(packet);
                if (!wire) return -1;
                for (unsigned f = 0; f < filters; ++f) {
                    std::memcpy(&packet->Scale[f],scales+j+f,sizeof(float));
                    layout.filter(payload+f*stride,weights+size_t(j+f)*taps,taps);
                }
                std::memcpy(payload+filters*stride,scratch,tiles*bytes);
                const size_t used = sizeof(*packet)+filters*stride+tiles*bytes;
                if (used < wire) std::memset(storage.get()+used,0,wire-used);
                const int rc = SubmitLargeBank(device,packet);
                if (rc) return rc == 1 && !first && !j ? 1 : -1;
                for (unsigned f = 0; f < filters; ++f)
                    for (unsigned t = 0; t < tiles; ++t) {
                        const auto *tile = payload+(f*tiles+t)*values;
                        grid.visit(first+t,[&](unsigned row, unsigned k) {
                            write(size_t(row)*cols+j+f,tile[k]);
                        });
                    }
            } else {
                auto *packet = reinterpret_cast<SUNXI_NPU_BANK *>(storage.get());
                auto *payload = storage.get()+sizeof(*packet);
                *packet = {};
                packet->Width = width;
                packet->Height = height;
                packet->Depth = static_cast<uint8_t>(grid.channels);
                packet->Tiles = static_cast<uint8_t>(tiles);
                packet->Filters = static_cast<uint8_t>(filters);
                packet->InputZero = zero;
                packet->OutputZero = outZero;
                const unsigned wire = SunxiBankBytes(packet);
                if (!wire) return -1;
                for (unsigned f = 0; f < filters; ++f) {
                    std::memcpy(&packet->Scale[f],scales+j+f,sizeof(float));
                    layout.filter(payload+f*stride,weights+size_t(j+f)*taps,taps);
                }
                std::memcpy(payload+filters*stride,scratch,tiles*bytes);
                const size_t used = sizeof(*packet)+filters*stride+tiles*bytes;
                if (used < wire) std::memset(storage.get()+used,0,wire-used);
                const int rc = SubmitBank(device,packet);
                if (rc) return rc == 1 && !first && !j ? 1 : -1;
                for (unsigned f = 0; f < filters; ++f)
                    for (unsigned t = 0; t < tiles; ++t) {
                        const auto *tile = payload+(f*tiles+t)*values;
                        grid.visit(first+t,[&](unsigned row, unsigned k) {
                            write(size_t(row)*cols+j+f,tile[k]);
                        });
                    }
            }
            j += filters;
        }
        first += tiles;
    }
    return 0;
}

inline bool Affine(SUNXI_NPU_EP_HANDLE device, size_t n, const uint8_t *a,
                   uint8_t *dst, int bias, const uint8_t *b = nullptr, int factor = 0)
{
    const uint8_t weights[] = {129, static_cast<uint8_t>(128 + factor)};
    return Linear(device, n, b ? 2u : 1u, weights, 0, bias, 1.f, 0,
        [=](size_t i, unsigned t) { return t ? b[i] : a[i]; },
        [=](size_t i, uint8_t v) { dst[i] = v; });
}

inline bool Clip(SUNXI_NPU_EP_HANDLE device, size_t n, uint8_t *v, int lo, int hi)
{
    // Each affine pass saturates to [0,255]. Translate the desired
    // lower and upper bounds to the saturation endpoints in turn.
    if (lo > hi || lo < 0 || hi > 255) return false;
    if (lo && !Affine(device, n, v, v, -lo)) return false;
    if (!Affine(device, n, v, v, 255 - hi + lo)) return false;
    return hi == 255 || Affine(device, n, v, v, hi - 255);
}

// ORT's quantized binary and pooling kernels include the zero point
// before rounding to nearest even. VIP adds it after rounding. For an
// odd zero point and reciprocal integer scale, move one output unit
// into the accumulator so exact half-way samples have the same parity.
inline void AlignZeroPoint(float scale, int32_t &bias, uint8_t &zero)
{
    if (!(zero & 1u) || !(scale > 0.f)) return;
    float units = std::round(1.f / scale);
    if (units < 1.f || units > 16777216.f || 1.f / units != scale) return;
    bias += static_cast<int32_t>(units);
    --zero;
}

// Encode y - yz in signed powers of two and one or two shared correction
// taps. Per sample the host routes x or its zero point to each input.
// The hardware accumulates the product before the only requantization.
template<class X, class Y, class Out>
inline bool Product(SUNXI_NPU_EP_HANDLE device, size_t n, X x, Y y, Out out,
                    uint8_t xz, uint8_t yz, uint8_t oz, float scale)
{
    uint8_t weights[10] = {129, 130, 132, 136, 144, 160, 192, 0, 128, 128};
    unsigned taps = 8;
    const int correction = 128 - yz;
    if (correction == 128) {
        weights[taps++] = 255;
        weights[taps++] = 129;
    } else if (correction) {
        weights[taps++] = static_cast<uint8_t>(128 + correction);
    }
    int32_t bias = 0;
    AlignZeroPoint(scale, bias, oz);
    return Linear(device, n, taps, weights, xz, bias, scale, oz,
        [=](size_t i, unsigned t) -> uint8_t {
            return t >= 8 || ((y(i) ^ 128) & (1u << t)) ? x(i) : xz;
        }, out);
}
} // namespace sunxi

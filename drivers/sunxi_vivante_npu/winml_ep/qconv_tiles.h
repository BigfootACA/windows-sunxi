/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "sunxi_npu_ep.h"
#include <cstring>
#include <cmath>

namespace sunxi {
constexpr unsigned MaxPlane = 4096;
constexpr unsigned MaxChannels = 1536;
constexpr unsigned MaxBatch = 64;
constexpr size_t MaxTensorBytes = 64u << 20;
inline unsigned TileSide(unsigned channels)
{
    unsigned side = SUNXI_QCONV_MAX_SIDE;
    while (side > 3 && side * side * channels > SUNXI_QCONV_MAX_INPUT) --side;
    return side - 2;
}

// Logical NCHW geometry. The VIP packet always describes a valid, stride-one
// 3x3 operation. Packing changes only the layout of samples and weights.
struct Plane {
    unsigned h = 0, w = 0, kernel = 3;
    unsigned pad[4] = {};  // top, left, bottom, right
    unsigned stride[2] = {1, 1}, dilation[2] = {1, 1};
    unsigned extent(unsigned d) const { return (kernel - 1) * dilation[d] + 1; }
    unsigned output(unsigned d) const {
        unsigned n = (d ? w : h) + pad[d] + pad[d + 2];
        return n >= extent(d) && stride[d] ? 1 + (n - extent(d)) / stride[d] : 0;
    }
    unsigned rows() const { return output(0); }
    unsigned cols() const { return output(1); }
    bool valid(bool floating = false) const {
        const bool wide = floating && (kernel == 5 || kernel == 7);
        if (!h || !w || h > MaxPlane || w > MaxPlane || (!wide && kernel != 1 && kernel != 3))
            return false;
        for (unsigned i = 0; i < 2; ++i) {
            if (!stride[i] || stride[i] > 2 || !dilation[i] || dilation[i] > 32 ||
                pad[i] >= extent(i) || pad[i + 2] >= extent(i) ||
                !output(i) || output(i) > MaxPlane) return false;
        }
        return true;
    }
    bool packed(unsigned depth) const { return kernel == 1 && depth > SUNXI_QCONV_MAX_CHANNELS; }
    unsigned hwDepth(unsigned depth) const { return packed(depth) ? (depth + 8) / 9 : depth; }

    // Nine pointwise coefficients fit in one VIP input plane. Padding taps
    // carry zero weight, so the device accumulates all channels just once.
    void filter(uint8_t *dst, const uint8_t *src, unsigned depth, uint8_t sign = 0) const {
        const unsigned n = kernel * kernel * depth;
        std::memset(dst, 128, 9 * hwDepth(depth));
        for (unsigned i = 0; i < n; ++i)
            dst[kernel == 1 && !packed(depth) ? 9 * i + 4 : i] = src[i] ^ sign;
    }
};

// ORT converts the int32 accumulator product to float32 before the
// nearest-even conversion to a byte. VIP rounds the higher precision
// product directly. At compile time, identify half-integer thresholds
// where the two representations disagree. The neighbouring VIP scale
// must move just that accumulator across the affected boundary.
struct Requantization {
    uint8_t choose[256] = {};
    uint32_t alternate[2] = {};
    bool active = false;

    void prepare(float scale, uint8_t zero) {
        if (!(scale > 0) || scale >= 256.f) return;
        const float adj[] = {std::nextafter(scale, 0.f), std::nextafter(scale, 256.f)};
        std::memcpy(alternate, adj, sizeof(adj));
        for (int low = 0; low < 255; ++low) {
            const double half = low + 0.5 - zero;
            const double x = std::nearbyint(half / scale);
            if (std::fabs(x) > 16777216.0) continue;
            const float fp = static_cast<float>(x) * scale;
            if (fp != half) continue;
            const double computed = std::nearbyint(x * scale);
            const double desired = std::nearbyint(half);
            if (computed == desired) continue;
            const unsigned index = static_cast<unsigned>(computed + zero);
            const unsigned dir = (x > 0) == (desired > computed) ? 1 : 0;
            const double candidate = adj[dir];
            if (!std::isnormal(adj[dir]) || std::nearbyint(x * candidate) != desired ||
                (x - 1) * candidate >= half || (x + 1) * candidate <= half) continue;
            choose[index] |= static_cast<uint8_t>(1u << (dir * 2 + (desired > computed)));
            active = true;
        }
    }

    int apply(SUNXI_NPU_EP_HANDLE device, SUNXI_QCONV_WIDE &op, uint8_t *tile,
              unsigned count, uint32_t *sequence, const uint8_t *packedInput, unsigned need) const {
        if (!need) return 0;
        if (packedInput) std::memcpy(op.Input, packedInput,
            op.Width * op.Height * SUNXI_QCONV_CHANNELS(&op));
        uint8_t next[SUNXI_QCONV_MAX_OUTPUT], original[SUNXI_QCONV_MAX_OUTPUT];
        std::memcpy(original, tile, count);
        const uint32_t primary = op.ScaleBits;
        for (unsigned d = 0; d < 2; ++d) {
            if (!(need & (3u << (d * 2)))) continue;
            op.ScaleBits = alternate[d];
            const int rc = SunxiNpuEpRunWide(device, &op, next, count, sequence);
            op.ScaleBits = primary;
            if (rc) return rc;
            for (unsigned i = 0; i < count; ++i) {
                const unsigned mask = choose[original[i]] >> (d * 2);
                const int change = next[i] - original[i];
                if ((change == -1 && (mask & 1u)) || (change == 1 && (mask & 2u)))
                    tile[i] = next[i];
            }
        }
        return 0;
    }
};

// These are private transport functions shared by the EP translation units.
// A missing capability selects the old path before the first submission.
bool SupportsTileBatch(SUNXI_NPU_EP_HANDLE device);
bool SupportsBank(SUNXI_NPU_EP_HANDLE device, bool independent = false);
int SubmitBank(SUNXI_NPU_EP_HANDLE device, SUNXI_NPU_BANK *packet);
bool SupportsLargeBank(SUNXI_NPU_EP_HANDLE device, bool independent = false);
bool SupportsLargeBankDyn(SUNXI_NPU_EP_HANDLE device, bool independent = false);
int SubmitLargeBank(SUNXI_NPU_EP_HANDLE device, SUNXI_NPU_BANK_LARGE *packet);
bool SupportsPwBank(SUNXI_NPU_EP_HANDLE device);
bool SupportsPwInt16Multi(SUNXI_NPU_EP_HANDLE device);
bool SupportsConv3x3Multi(SUNXI_NPU_EP_HANDLE device);
bool SupportsLarge3x3(SUNXI_NPU_EP_HANDLE device);
int SubmitPwBank(SUNXI_NPU_EP_HANDLE device, SUNXI_NPU_PW_BANK *packet);
int SubmitTiles(SUNXI_NPU_EP_HANDLE device, SUNXI_NPU_ESCAPE_BATCH &packet);

struct TileGrid {
    const Plane &p;
    const unsigned depth, channels, oh, ow;
    const bool point, packed, dilated;
    unsigned dx, dy, cols, rows, across, tiles;

    TileGrid(const Plane &shape, unsigned c, bool batching = false, bool largeBank = false, bool large3x3 = false)
        : p(shape), depth(c), channels(p.hwDepth(c)), oh(p.rows()), ow(p.cols()),
          point(p.kernel == 1), packed(p.packed(c)),
          dilated(!point && (p.dilation[0] != 1 || p.dilation[1] != 1)) {
        dx = packed || dilated ? 3 : point ? 1 : p.stride[1];
        dy = packed || dilated ? 3 : point ? 1 : p.stride[0];
        unsigned side = TileSide(channels);
        if (!point && largeBank && large3x3) {
            unsigned s = SUNXI_LARGE_BANK_MAX_SIDE;
            while (s > 3u && s * s * channels > SUNXI_LARGE_BANK_MAX_INPUT) --s;
            side = s - 2u;
        }
        cols = 1 + (side - 1) / dx;
        rows = 1 + (side - 1) / dy;
        if (point) {
            // Pointwise outputs have no spatial dependencies. Flatten
            // NCHW positions and fit a rectangle, including partial rows.
            // A 960-channel input fits two 3x3 cells but only one square.
            const unsigned budget = SUNXI_QCONV_MAX_INPUT / channels;
            cols = rows = 1;
            unsigned best = 0;
            for (unsigned h = 3; h <= SUNXI_QCONV_MAX_SIDE; h += dy) {
                const unsigned w = budget / h < SUNXI_QCONV_MAX_SIDE ?
                                   budget / h : SUNXI_QCONV_MAX_SIDE;
                if (w < 3) break;
                const unsigned height = 1 + (h - 3) / dy;
                const unsigned maxWidth = 1 + (w - 3) / dx;
                // Legacy arena halves slots above 512 bytes; LargeBank uses
                // 1024-byte VIP_NBG_OUTPUT slots (all valid tiles fit 1 slot).
                const unsigned physical = channels == 1 && h <= 6 ? 6 : h - 2;
                const unsigned compactWidth = 1 + (512 / physical - 1) / dx;
                for (unsigned choice = 0; choice < 2; ++choice) {
                    if (choice && (!batching || largeBank || compactWidth >= maxWidth)) break;
                    const unsigned width = choice ? compactWidth : maxWidth;
                    const unsigned area = width * height;
                    const unsigned slots = largeBank ? SUNXI_LARGE_BANK_TILES :
                        (batching ? SunxiTileLimit((width-1)*dx+3,h,channels) : 1);
                    const unsigned requests = (oh * ow + area * slots - 1) / (area * slots);
                    if (!best || requests < best || (requests == best && area > cols * rows)) {
                        cols = width;
                        rows = height;
                        best = requests;
                    }
                }
            }
            if (cols > ow * oh) cols = ow * oh;
            const unsigned required = (ow * oh + cols - 1) / cols;
            if (rows > required) rows = required;
            across = 0;
            tiles = (ow * oh + cols * rows - 1) / (cols * rows);
        } else {
            if (cols > ow) cols = ow;
            if (rows > oh) rows = oh;
            across = (ow + cols - 1) / cols;
            const unsigned down = (oh + rows - 1) / rows;
            // Balance tile dimensions across the grid to minimize padding/DMA waste
            // (e.g. 112x112 with max 64 -> 2x2 tiles of 56x56 instead of 64x64).
            if (largeBank && large3x3 && across > 1u) cols = (ow + across - 1u) / across;
            if (largeBank && large3x3 && down > 1u) rows = (oh + down - 1u) / down;
            tiles = across * down;
        }
    }

    unsigned width() const { return (cols - 1) * dx + 3; }
    unsigned height() const { return (rows - 1) * dy + 3; }
    unsigned values() const { return (width() - 2) * (height() - 2); }
    unsigned inputBytes() const { return channels * width() * height(); }

    // For spatial layers each rectangle owns disjoint output rows/columns.
    // The final padded slots in a batch are discarded during scatter.
    void pack(unsigned tile, const uint8_t *input, uint8_t *dst, uint8_t zero, uint8_t sign) const {
        const unsigned tw = width(), th = height();
        const unsigned planeStride = tw * th;
        const unsigned srcPlaneStride = p.h * p.w;
        std::memset(dst, zero, channels * planeStride);
        if (point) {
            const unsigned first = tile * rows * cols;
            const unsigned limit = rows * cols < oh * ow - first ? rows * cols : oh * ow - first;
            const unsigned tw2 = tw * 2u;
            const bool unitStride = (p.stride[0] == 1u && p.stride[1] == 1u);
            unsigned r = 0, cIdx = 0;
            for (unsigned i = 0; i < limit; ++i) {
                const unsigned pos = first + i;
                const auto *src = unitStride
                    ? (input + pos)
                    : (input + (pos / ow) * p.stride[0] * p.w + (pos % ow) * p.stride[1]);
                auto *cell = dst + r * dy * tw + cIdx * dx;
                if (++cIdx == cols) { cIdx = 0; ++r; }
                if (packed) {
                    unsigned c = 0;
                    for (unsigned pl = 0; pl < channels; ++pl) {
                        auto *d = cell + pl * planeStride;
                        const unsigned rem = depth - c;
                        if (rem >= 9u) {
                            const auto *s = src + c * srcPlaneStride;
                            if (!sign) {
                                d[0]       = s[0];
                                d[1]       = s[srcPlaneStride];
                                d[2]       = s[2u * srcPlaneStride];
                                d[tw]      = s[3u * srcPlaneStride];
                                d[tw + 1u] = s[4u * srcPlaneStride];
                                d[tw + 2u] = s[5u * srcPlaneStride];
                                d[tw2]     = s[6u * srcPlaneStride];
                                d[tw2 + 1u]= s[7u * srcPlaneStride];
                                d[tw2 + 2u]= s[8u * srcPlaneStride];
                            } else {
                                d[0]       = s[0] ^ sign;
                                d[1]       = s[srcPlaneStride] ^ sign;
                                d[2]       = s[2u * srcPlaneStride] ^ sign;
                                d[tw]      = s[3u * srcPlaneStride] ^ sign;
                                d[tw + 1u] = s[4u * srcPlaneStride] ^ sign;
                                d[tw + 2u] = s[5u * srcPlaneStride] ^ sign;
                                d[tw2]     = s[6u * srcPlaneStride] ^ sign;
                                d[tw2 + 1u]= s[7u * srcPlaneStride] ^ sign;
                                d[tw2 + 2u]= s[8u * srcPlaneStride] ^ sign;
                            }
                            c += 9u;
                        } else {
                            static constexpr unsigned rowOf[9] = {0,0,0, 1,1,1, 2,2,2};
                            static constexpr unsigned colOf[9] = {0,1,2, 0,1,2, 0,1,2};
                            for (unsigned t = 0; t < rem; ++t)
                                d[rowOf[t] * tw + colOf[t]] = src[(c + t) * srcPlaneStride] ^ sign;
                            c += rem;
                        }
                    }
                } else {
                    auto *d = cell + tw + 1u;
                    for (unsigned c = 0; c < depth; ++c)
                        d[c * planeStride] = src[c * srcPlaneStride] ^ sign;
                }
            }
            return;
        }
        const unsigned y = tile / across * rows, x = tile % across * cols;
        if (!dilated && !sign) {
            const int xBase = static_cast<int>(x * p.stride[1]) - static_cast<int>(p.pad[1]);
            const unsigned k0 = xBase < 0 ? static_cast<unsigned>(-xBase) : 0u;
            const int xEnd = xBase + static_cast<int>(tw);
            const unsigned k1 = xEnd > static_cast<int>(p.w) ?
                (xBase < static_cast<int>(p.w) ? static_cast<unsigned>(static_cast<int>(p.w) - xBase) : 0u) : tw;
            if (k0 < k1) {
                const unsigned copyLen = k1 - k0;
                const unsigned srcX0 = static_cast<unsigned>(xBase + static_cast<int>(k0));
                for (unsigned c = 0; c < depth; ++c) {
                    const auto *src = input + c * srcPlaneStride;
                    auto *plane = dst + c * planeStride;
                    for (unsigned j = 0; j < th; ++j) {
                        const unsigned iy = y * p.stride[0] - p.pad[0] + j;
                        if (iy < p.h) std::memcpy(plane + j * tw + k0, src + iy * p.w + srcX0, copyLen);
                    }
                }
            }
            return;
        }
        for (unsigned c = 0; c < depth; ++c) {
            const auto *src = input + c * srcPlaneStride;
            auto *plane = dst + c * planeStride;
            for (unsigned j = 0; j < th; ++j) {
                const unsigned iy = y * p.stride[0] - p.pad[0] +
                    (dilated ? j / 3 * p.stride[0] + j % 3 * p.dilation[0] : j);
                if (iy >= p.h) continue;
                for (unsigned k = 0; k < tw; ++k) {
                    const unsigned ix = x * p.stride[1] - p.pad[1] +
                        (dilated ? k / 3 * p.stride[1] + k % 3 * p.dilation[1] : k);
                    if (ix < p.w) plane[j * tw + k] = src[iy * p.w + ix] ^ sign;
                }
            }
        }
    }

    // The VIP writes every convolution center. Only consumed centers
    // can need the secondary scale used for ORT nearest-even ties.
    template<class Visit>
    void visit(unsigned tile, Visit fn) const {
        const unsigned y = point ? 0 : tile / across * rows;
        const unsigned x = point ? 0 : tile % across * cols;
        for (unsigned j = 0; j < rows; ++j) {
            for (unsigned k = 0; k < cols; ++k) {
                const unsigned pos = point ? (tile * rows + j) * cols + k : (y + j) * ow + x + k;
                if (point ? pos >= oh * ow : (y + j >= oh || x + k >= ow)) continue;
                fn(pos, j * dy * (width() - 2) + k * dx);
            }
        }
    }

    void scatter(unsigned tile, const uint8_t *src, uint8_t *out, uint8_t sign) const {
        const unsigned outW = width() - 2u;
        if (dx == 1u && dy == 1u && !sign) {
            if (point) {
                const unsigned total = oh * ow;
                for (unsigned j = 0; j < rows; ++j) {
                    const unsigned base = (tile * rows + j) * cols;
                    if (base >= total) break;
                    const unsigned n = cols < total - base ? cols : total - base;
                    std::memcpy(out + base, src + j * outW, n);
                }
                return;
            }
            const unsigned y = tile / across * rows, x = tile % across * cols;
            const unsigned maxCols = x < ow ? (cols < ow - x ? cols : ow - x) : 0u;
            if (maxCols) {
                for (unsigned j = 0; j < rows && y + j < oh; ++j)
                    std::memcpy(out + (y + j) * ow + x, src + j * outW, maxCols);
            }
            return;
        }
        if (point && !sign) {
            const unsigned total = oh * ow;
            const unsigned rowStride = dy * outW;
            for (unsigned j = 0; j < rows; ++j) {
                const unsigned base = (tile * rows + j) * cols;
                if (base >= total) break;
                const unsigned n = cols < total - base ? cols : total - base;
                const auto *s = src + j * rowStride;
                auto *d = out + base;
                for (unsigned k = 0; k < n; ++k) d[k] = s[k * dx];
            }
            return;
        }
        visit(tile,[&](unsigned pos, unsigned offset) { out[pos] = src[offset] ^ sign; });
    }
};

inline int RunPlane(SUNXI_NPU_EP_HANDLE device, SUNXI_QCONV_WIDE &op, const Plane &p,
                    unsigned depth, const uint8_t *input, uint8_t *output, uint32_t *sequence,
                    uint8_t inputSign = 0, uint8_t outputSign = 0,
                    const Requantization *rounding = nullptr, SUNXI_NPU_ESCAPE_BATCH *batch = nullptr,
                    const uint8_t *packedGroup = nullptr)
{
    if (!device || !p.valid() || !input || !output || !depth || depth > MaxChannels) return -1;
    if (p.hwDepth(depth) > SUNXI_WIDE_CHANNELS) return SUNXI_EP_UNSUPPORTED;
    const TileGrid grid(p, depth, batch != nullptr);
    op.ExtraChannels = static_cast<uint8_t>(grid.channels - 1);
    op.Width = grid.width();
    op.Height = grid.height();
    const unsigned limit = batch ? SunxiBatchLimit(&op) : 1;
    if (!limit) return -1;
    if (batch && grid.tiles > 1)
        std::memcpy(&batch->First.Conv, &op, offsetof(SUNXI_QCONV_WIDE, Input));

    const auto fill = [&](unsigned index, uint8_t *dst) {
        if (packedGroup) {
            const size_t n = grid.inputBytes();
            std::memcpy(dst, packedGroup + index * n, n);
        } else {
            grid.pack(index, input, dst, op.InputZero, inputSign);
        }
    };
    uint8_t single[SUNXI_QCONV_MAX_OUTPUT];
    for (unsigned first = 0; first < grid.tiles; ) {
        const unsigned count = grid.tiles - first < limit ? grid.tiles - first : limit;
        if (count == 1) {
            fill(first, op.Input);
            const int rc = SunxiNpuEpRunWide(device, &op, single, grid.values(), sequence);
            if (rc) return rc;
        } else {
            batch->Count = count;
            for (unsigned i = 0; i < count; ++i) {
                auto *slot = i ? batch->Extra[i - 1].Input : batch->First.Conv.Input;
                fill(first + i, slot);
            }
            const int rc = SubmitTiles(device, *batch);
            if (rc) return rc;
            if (sequence) *sequence = batch->First.Sequence;
        }
        for (unsigned i = 0; i < count; ++i) {
            auto *tile = count == 1 ? single :
                (i ? batch->Extra[i - 1].Output : batch->First.Output);
            if (rounding && rounding->active) {
                const auto *packedInput = count == 1 ? nullptr :
                    (i ? batch->Extra[i - 1].Input : batch->First.Conv.Input);
                unsigned need = 0;
                grid.visit(first + i,[&](unsigned, unsigned offset) {
                    need |= rounding->choose[tile[offset]];
                });
                const int rc = rounding->apply(device, op, tile, grid.values(), sequence, packedInput, need);
                if (rc) return rc;
            }
            grid.scatter(first + i, tile, output, outputSign);
        }
        first += count;
    }
    return 0;
}
} // namespace sunxi

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "vip_vector.h"
#include "../vip_half.h"

namespace sunxi {
// A finite binary32 value occupies at most 13 consecutive base-four
// digits. Digit 0 has weight 2^-150. No quantization step is involved.
struct Digits {
    uint32_t value;
    unsigned first;
    bool negative;
    static constexpr unsigned Count = 139;

    bool split(float x, bool *used) {
        uint32_t bits;
        std::memcpy(&bits, &x, sizeof(bits));
        negative = (bits >> 31) != 0;
        unsigned exp = (bits >> 23) & 255;
        if (exp == 255) return false;
        value = bits & 0x7fffff;
        if (exp) value |= 0x800000;
        else exp = 1;
        first = exp / 2;
        value <<= exp & 1;
        for (unsigned j = first, v = value; v; v >>= 2, ++j)
            if (v & 3) used[j] = true;
        return true;
    }
    uint8_t at(unsigned pos) const {
        unsigned digit = pos - first;
        if (digit >= 13) return 128;
        int v = (value >> (2 * digit)) & 3;
        return static_cast<uint8_t>(negative ? 128 - v : 128 + v);
    }
};

inline float FloatValue(const void *p, size_t i, bool half)
{
    return half ? FromHalf(static_cast<const uint16_t *>(p)[i]) : static_cast<const float *>(p)[i];
}

#include "float_bank.inl"

// Exact integer dot products on the VIP followed by host reconstruction
// of the binary exponents. Twelve terms in [-3,3] accumulate in [-108,108],
// leaving room for the unsigned byte zero point without saturation.
struct Matrix {
    unsigned rows = 0, cols = 0, depth = 0;
    bool transposeA = false, transposeB = false, half = false;
    float alpha = 1, beta = 1;
    unsigned biasRows = 1, biasCols = 1;

    bool multiply(SUNXI_NPU_EP_HANDLE device, const void *a, const void *b, const void *bias,
                  void *out, uint32_t *sequence = nullptr) const {
        if (!device || !a || !b || !out || !rows || !cols || !depth ||
            !std::isfinite(alpha) || !std::isfinite(beta)) return false;
        constexpr unsigned R = 64, K = 12;
        std::unique_ptr<uint8_t[]> bank;
        if (SupportsLargeBank(device)) bank.reset(new (std::nothrow) uint8_t[SUNXI_LARGE_BANK_MAX_BYTES]);
        else if (SupportsBank(device)) bank.reset(new (std::nothrow) uint8_t[SUNXI_BANK_MAX_BYTES]);
        Digits lhs[R][K], rhs[K];
        double sums[R];
        for (unsigned col = 0; col < cols; ++col) {
            for (unsigned base = 0; base < rows; base += R) {
                const unsigned n = rows - base < R ? rows - base : R;
                std::memset(sums, 0, sizeof(sums));
                for (unsigned block = 0; block < depth; block += K) {
                    const unsigned k = depth - block < K ? depth - block : K;
                    bool usedA[Digits::Count] = {}, usedB[Digits::Count] = {};
                    for (unsigned t = 0; t < k; ++t) {
                        const unsigned inner = block + t;
                        const size_t j = transposeB ? size_t(col)*depth + inner : size_t(inner)*cols + col;
                        if (!rhs[t].split(FloatValue(b, j, half), usedB)) return false;
                        for (unsigned i = 0; i < n; ++i) {
                            const unsigned row = base + i;
                            const size_t r = transposeA ? size_t(inner)*rows + row : size_t(row)*depth + inner;
                            if (!lhs[i][t].split(FloatValue(a, r, half), usedA)) return false;
                        }
                    }
                    // For a caller requesting a completion, even a block
                    // containing an all-zero operand needs one real dot
                    // product. A single base-four digit is exact for it.
                    if (sequence) {
                        bool aPresent = false, bPresent = false;
                        for (unsigned i = 0; i < Digits::Count; ++i) {
                            aPresent |= usedA[i];
                            bPresent |= usedB[i];
                        }
                        if (!aPresent || !bPresent) {
                            std::memset(usedA, 0, sizeof(usedA));
                            std::memset(usedB, 0, sizeof(usedB));
                            usedA[75] = usedB[75] = true;
                        }
                    }
                    if (bank) {
                        const int status = DigitProducts(device,n,k,lhs,rhs,usedA,usedB,sums,bank.get(),sequence);
                        if (status < 0) return false;
                        if (!status) continue;
                    }
                    for (unsigned v = 0; v < Digits::Count; ++v) {
                        if (!usedB[v]) continue;
                        uint8_t weights[K];
                        for (unsigned t = 0; t < k; ++t) weights[t] = rhs[t].at(v);
                        for (unsigned u = 0; u < Digits::Count; ++u) {
                            if (!usedA[u]) continue;
                            const int exponent = int((u + v) * 2) - 300;
                            if (!Linear(device, n, k, weights, 128, 0, 1.f, 128,
                                [&](size_t i, unsigned t) { return lhs[i][t].at(u); },
                                [&](size_t i, uint8_t result) {
                                    sums[i] += std::ldexp(double(int(result) - 128), exponent);
                                }, sequence)) return false;
                        }
                    }
                }
                for (unsigned i = 0; i < n; ++i) {
                    const size_t row = base + i;
                    double y = alpha * sums[i];
                    if (bias) {
                        const size_t c = (biasRows == 1 ? 0 : row) * biasCols + (biasCols == 1 ? 0 : col);
                        y += double(beta) * FloatValue(bias, c, half);
                    }
                    if (half) static_cast<uint16_t *>(out)[row*cols+col] = ToHalf(float(y));
                    else static_cast<float *>(out)[row*cols+col] = float(y);
                }
            }
        }
        return true;
    }
};
} // namespace sunxi

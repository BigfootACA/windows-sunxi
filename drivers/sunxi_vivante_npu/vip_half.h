/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <cstring>
#include <cstdint>

namespace sunxi {
// Binary16 storage. Convert through integer bit fields to keep subnormals
// independent of the host floating point flush-to-zero mode.
inline float FromHalf(uint16_t h)
{
    const unsigned sign = unsigned(h & 0x8000u) << 16;
    unsigned exp = (h >> 10) & 31, frac = h & 1023;
    if (exp == 31) exp = 255;
    else if (exp) exp += 112;
    else if (frac) {
        exp = 113;
        while (!(frac & 1024)) { frac <<= 1; --exp; }
        frac &= 1023;
    }
    uint32_t bits = sign | (exp << 23) | (frac << 13);
    float value;
    std::memcpy(&value, &bits, sizeof(bits));
    return value;
}

inline uint16_t ToHalf(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000;
    const int exp = int((bits >> 23) & 255) - 127;
    uint32_t frac = bits & 0x7fffff;
    if (exp > 15) return static_cast<uint16_t>(sign | (exp == 128 && frac ? 0x7e00 : 0x7c00));
    if (exp < -25) return static_cast<uint16_t>(sign);
    unsigned shift = 13;
    unsigned result = 0;
    if (exp < -14) {
        shift += unsigned(-14 - exp);
        frac |= 0x800000;
    } else result = unsigned(exp + 15) << 10;
    const uint32_t half = 1u << (shift - 1);
    result |= frac >> shift;
    const uint32_t tail = frac & (2 * half - 1);
    if (tail > half || (tail == half && (result & 1))) ++result;
    return static_cast<uint16_t>(sign | result);
}

} // namespace sunxi

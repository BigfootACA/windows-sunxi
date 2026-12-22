/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <cstdint>
#include <cstddef>

namespace sunxi {
constexpr const char *AdapterMetadata = "sunxi.adapter_luid";

// DXCore normally returns the unsigned decimal LUID. Also accept an
// explicit 0x prefix. Never accept a truncated or overflowing identifier.
template<class Char>
inline bool ParseLuid(const Char *s, uint64_t &parsed)
{
    if (!s || !*s) return false;
    const bool hex = s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    if (hex) s += 2;
    if (!*s) return false;
    const unsigned radix = hex ? 16u : 10u;
    uint64_t value = 0;
    for (; *s; ++s) {
        unsigned digit;
        if (*s >= '0' && *s <= '9') digit = static_cast<unsigned>(*s - '0');
        else if (hex && *s >= 'a' && *s <= 'f') digit = static_cast<unsigned>(*s - 'a') + 10u;
        else if (hex && *s >= 'A' && *s <= 'F') digit = static_cast<unsigned>(*s - 'A') + 10u;
        else return false;
        if (value > (UINT64_MAX - digit) / radix) return false;
        value = value*radix + digit;
    }
    parsed = value;
    return true;
}

inline bool SameLuid(const char *s, uint64_t expected)
{
    uint64_t value = 0;
    return ParseLuid(s,value) && value == expected;
}

struct AdapterMatch {
    uint64_t luid;
    size_t exact = 0, fallback = 0, exactCount = 0, fallbackCount = 0;

    void consider(size_t index, uint32_t vendor, const char *key) {
        if (key && *key) {
            if (SameLuid(key, luid)) {
                ++exactCount;
                exact = index;
            }
            return;
        }
        // Some runtimes omit the LUID for ACPI devices or report "RADX".
        if (!vendor || vendor == 0x58444152u || vendor == 0x1f3au) {
            ++fallbackCount;
            fallback = index;
        }
    }

    bool select(size_t &index) const {
        if (exactCount == 1) {
            index = exact;
            return true;
        }
        if (exactCount || fallbackCount != 1) return false;
        index = fallback;
        return true;
    }
};
} // namespace sunxi

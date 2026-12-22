/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>
#include <string.h>

// The old RGB example and a two-image, two-group test share a command
// queue. In both cases the input and output span page boundaries.
namespace gpuva_sample {
constexpr unsigned Storage = 13u * 4096u;
struct Case {
    unsigned images, groups, filters, h, w;
    unsigned pixels() const { return h*w; }
    unsigned outputs() const { return images*filters*(h-2)*(w-2); }
    unsigned inputBytes() const { return images*groups*3*pixels(); }
    unsigned offset(unsigned i) const {
        if (!i) return 4096u - 32;
        if (i == 9) return (images == 1 ? 8192u : 32768u) - 16;
        return i * 256;
    }

    void init(uint8_t *p) const {
        memset(p, 128, Storage);
        const float one = 1;
        for (unsigned i = 1; i < 9; i += 3) memcpy(p+offset(i), &one, 4);
        auto *input = p + offset(0);
        for (unsigned g = 0; g < images*groups; ++g) {
            auto *x = input + g * 3 * pixels();
            memset(x, 228, pixels());
            memset(x + pixels(), 226, pixels());
            for (unsigned i = 0; i < pixels(); ++i)
                x[2*pixels() + i] = static_cast<uint8_t>((i + g*37) % 211);
        }
        for (unsigned f = 0; f < filters; ++f) {
            auto *filter = p + offset(3) + 27*f;
            filter[4] = 130;
            filter[13] = 126;
            filter[18 + (f % 2 ? 2 : 4)] = 129;
            const uint32_t bias = f*3;
            memcpy(p + offset(6) + 4*f, &bias, 4);
        }
    }

    unsigned expected(unsigned i) const {
        const unsigned plane = i / ((h-2)*(w-2));
        const unsigned f = plane % filters;
        const unsigned g = plane / (filters / groups);
        const unsigned row = i/(w-2) % (h-2), col = i % (w-2);
        const unsigned pos = f % 2 ? row*w + col+2 : (row+1)*w + col+1;
        return (pos + 37*g) % 211 + 4 + f*3;
    }
};
constexpr Case Rgb = {1,1,1,8,8}, Tiled = {2,2,4,35,65};
} // namespace gpuva_sample

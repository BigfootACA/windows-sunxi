/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "vip_matrix.h"
#include <memory>
#include <new>

namespace sunxi {
// Logical NCHW convolution. At most 64 lowered positions are resident at
// a time. OIHW is already the transposed RHS layout required by Matrix.
struct FloatConv {
    Plane p;
    unsigned images = 0, inputs = 0, outputs = 0, groups = 1;
    bool half = false, relu = false;
    size_t width() const { return half ? sizeof(uint16_t) : sizeof(float); }
    size_t inputCount() const { return size_t(images)*inputs*p.h*p.w; }
    size_t outputCount() const { return size_t(images)*outputs*p.rows()*p.cols(); }
    unsigned taps() const { return inputs/groups*p.kernel*p.kernel; }
    size_t weightCount() const { return size_t(outputs)*taps(); }
    bool valid() const {
        if (!images || images > MaxBatch || !inputs || inputs > MaxChannels ||
            !outputs || outputs > MaxChannels || !groups || inputs%groups || outputs%groups ||
            !p.valid(true)) return false;
        const size_t limit = MaxTensorBytes/width();
        return inputCount() <= limit && weightCount() <= limit && outputCount() <= limit;
    }
    bool finite(const void *data, size_t count) const {
        for (size_t i = 0; i < count; ++i)
            if (!std::isfinite(FloatValue(data,i,half))) return false;
        return true;
    }
    void gather(const uint8_t *x, uint8_t *patch, unsigned start, unsigned n) const {
        const unsigned cols = p.cols(), depth = inputs/groups;
        const size_t item = width();
        for (unsigned r = 0; r < n; ++r) {
            const unsigned top = (start+r)/cols*p.stride[0];
            const unsigned left = (start+r)%cols*p.stride[1];
            for (unsigned c = 0; c < depth; ++c)
                for (unsigned ky = 0; ky < p.kernel; ++ky)
                    for (unsigned kx = 0; kx < p.kernel; ++kx) {
                        const unsigned iy = top + ky*p.dilation[0] - p.pad[0];
                        const unsigned ix = left + kx*p.dilation[1] - p.pad[1];
                        if (iy < p.h && ix < p.w)
                            std::memcpy(patch,x+((size_t(c)*p.h+iy)*p.w+ix)*item,item);
                        else std::memset(patch,0,item);
                        patch += item;
                    }
        }
    }
    int run(SUNXI_NPU_EP_HANDLE h, const void *input, const void *weights,
            const void *bias, void *output, uint32_t *sequence) const {
        if (sequence) *sequence = 0;
        if (!h || !input || !weights || !output || !valid()) return -1;
        if (!finite(input,inputCount()) || !finite(weights,weightCount()) ||
            (bias && !finite(bias,outputs))) return -1;
        const auto *x = static_cast<const uint8_t *>(input);
        const auto *w = static_cast<const uint8_t *>(weights);
        const auto *b = static_cast<const uint8_t *>(bias);
        const unsigned positions = p.rows()*p.cols(), filters = outputs/groups;
        const unsigned block = positions < 64u ? positions : 64u;
        const size_t item = width(), resultBytes = outputCount()*item;
        const size_t inputStride = size_t(inputs/groups)*p.h*p.w*item;
        std::unique_ptr<uint8_t[]> patch(new (std::nothrow) uint8_t[size_t(block)*taps()*item]);
        std::unique_ptr<uint8_t[]> tile(new (std::nothrow) uint8_t[size_t(block)*filters*item]);
        std::unique_ptr<uint8_t[]> result(new (std::nothrow) uint8_t[resultBytes]);
        if (!patch || !tile || !result) return -2;
        Matrix matrix;
        matrix.half = half;
        matrix.depth = taps();
        matrix.cols = matrix.biasCols = filters;
        matrix.transposeB = true;
        uint32_t completed = 0;
        for (unsigned image = 0; image < images; ++image) {
            for (unsigned g = 0; g < groups; ++g) {
                const unsigned first = g*filters;
                for (unsigned start = 0; start < positions; start += block) {
                    matrix.rows = positions-start < block ? positions-start : block;
                    gather(x+(image*groups+g)*inputStride,patch.get(),start,matrix.rows);
                    if (!matrix.multiply(h,patch.get(),w+size_t(first)*matrix.depth*item,
                        b ? b+first*item : nullptr,tile.get(),&completed) || !completed) return -3;
                    for (unsigned f = 0; f < filters; ++f) {
                        const size_t base = (size_t(image)*outputs+first+f)*positions+start;
                        for (unsigned row = 0; row < matrix.rows; ++row) {
                            const size_t index = size_t(row)*filters+f;
                            auto *dst = result.get()+(base+row)*item;
                            if (relu && FloatValue(tile.get(),index,half) < 0) std::memset(dst,0,item);
                            else std::memcpy(dst,tile.get()+index*item,item);
                        }
                    }
                }
            }
        }
        std::memcpy(output,result.get(),resultBytes);
        if (sequence) *sequence = completed;
        return 0;
    }
};

inline int NativeFloatConv(SUNXI_NPU_EP_HANDLE h, const SUNXI_EP_CONV2D_PARAMS *args,
                           const void *x, const void *w, const void *b, void *y, bool half)
{
    if (!args || args->KH != args->KW) return -1;
    FloatConv conv;
    conv.images = args->N;
    conv.inputs = args->CIn;
    conv.outputs = args->COut;
    conv.half = half;
    conv.relu = args->FuseRelu;
    conv.p.h = args->HIn;
    conv.p.w = args->WIn;
    conv.p.kernel = args->KH;
    conv.p.stride[0] = args->StrideH;
    conv.p.stride[1] = args->StrideW;
    conv.p.pad[0] = conv.p.pad[2] = args->PadH;
    conv.p.pad[1] = conv.p.pad[3] = args->PadW;
    return conv.run(h,x,w,b,y,nullptr);
}
} // namespace sunxi

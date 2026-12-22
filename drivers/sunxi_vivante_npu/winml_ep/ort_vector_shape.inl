/* SPDX-License-Identifier: GPL-2.0-or-later */
// Copyable invocation data. Never resolve symbols into the shared kernel.
struct VectorLayout {
    Kind kind = Kind::None;
    Tensor a, b, y;
    float low = 0.f, high = 0.f;
    size_t vectorWidth = 1;
    unsigned window[2] = {}, stride[2] = {1,1}, pad[4] = {};
    unsigned dilation[2] = {1,1};
    bool includePad = false, ceilMode = false, globalPool = false, runtimeShape = false;
    bool reverseSub = false;
    int samePad = 0;
    int flattenAxis = -1;
    int64_t target[4] = {};

    bool floatPair() const {
        return kind == Kind::FloatAdd || kind == Kind::FloatSub || kind == Kind::FloatMul;
    }
    bool outputDimension(size_t index, size_t size) {
        if (!size || index >= y.rank || size > MaxTensorBytes/vectorWidth/y.count ||
            (y.dims[index] != -1 && size_t(y.dims[index]) != size)) return false;
        y.dims[index] = int64_t(size);
        y.count *= size;
        return true;
    }
    bool reshape() {
        if (flattenAxis >= 0) {
            size_t first = 1;
            for (int i = 0; i < flattenAxis; ++i) first *= size_t(a.dims[i]);
            return outputDimension(0,first) && outputDimension(1,a.count/first);
        }
        size_t infer = y.rank;
        for (size_t i = 0; i < y.rank; ++i) {
            if (target[i] == -1) {
                if (infer != y.rank) return false;
                infer = i;
                continue;
            }
            if (target[i] < 0 || (!target[i] && i >= a.rank)) return false;
            if (!outputDimension(i,size_t(target[i] ? target[i] : a.dims[i]))) return false;
        }
        if (infer != y.rank && (a.count % y.count || !outputDimension(infer,a.count/y.count))) return false;
        return y.count == a.count;
    }
    bool resolvePool() {
        if (a.rank != 4 || y.rank != 4 ||
            !outputDimension(0,size_t(a.dims[0])) || !outputDimension(1,size_t(a.dims[1]))) return false;
        for (unsigned d = 0; d < 2; ++d) {
            if (a.dims[d+2] <= 0 || a.dims[d+2] > MaxPlane || !stride[d]) return false;
            const unsigned input = unsigned(a.dims[d+2]);
            if (globalPool) window[d] = input;
            if (!window[d] || !dilation[d]) return false;
            const unsigned extent = (window[d]-1)*dilation[d]+1;
            if (samePad) {
                const unsigned last = (input-1)/stride[d]*stride[d];
                const unsigned extra = last+extent > input ? last+extent-input : 0u;
                pad[d] = (extra + (samePad < 0 ? 1u : 0u))/2;
                pad[d+2] = extra - pad[d];
            }
            const unsigned span = input + pad[d] + pad[d+2];
            const unsigned effective = span + (ceilMode ? stride[d]-1u : 0u);
            if (pad[d] >= extent || pad[d+2] >= extent || effective < extent) return false;
            unsigned result = 1u + (effective-extent)/stride[d];
            if (ceilMode && (result-1)*stride[d] >= input+pad[d]) --result;
            // With dilation, a window can straddle the entire input
            // without a single real sample. Reject it before any dispatch.
            if (dilation[d] != 1) {
                for (unsigned k = 0; k < result; ++k) {
                    const unsigned origin = k*stride[d];
                    const unsigned skip = origin < pad[d] ?
                        (pad[d]-origin+dilation[d]-1)/dilation[d] : 0;
                    if (skip >= window[d] || origin+skip*dilation[d]-pad[d] >= input) return false;
                }
            }
            if (!outputDimension(d+2,result)) return false;
        }
        return globalPool || window[0]*window[1] <= SUNXI_QCONV_MAX_WEIGHTS;
    }
    bool resolveFloat() {
        if (!a.count || a.count > MaxTensorBytes/vectorWidth) return false;
        y.count = 1;
        if (kind == Kind::Reshape) return reshape();
        if (kind == Kind::FloatPool || kind == Kind::FloatAvg) return resolvePool();
        if (floatPair()) {
            if (!b.count || b.count > MaxTensorBytes/vectorWidth ||
                y.rank != (a.rank > b.rank ? a.rank : b.rank)) return false;
            for (size_t k = 1; k <= y.rank; ++k) {
                const auto l = k <= a.rank ? a.dims[a.rank-k] : 1;
                const auto r = k <= b.rank ? b.dims[b.rank-k] : 1;
                if ((l != r && l != 1 && r != 1) ||
                    !outputDimension(y.rank-k,size_t(l > r ? l : r))) return false;
            }
            return true;
        }
        if (a.rank != y.rank) return false;
        for (size_t i = 0; i < a.rank; ++i)
            if (!outputDimension(i,size_t(a.dims[i]))) return false;
        return true;
    }
#include "ort_float_vector.inl"
#include "ort_float_pool.inl"

    bool runFloat(SUNXI_NPU_EP_HANDLE device, const void *left, const void *right, void *output) const {
        if (kind == Kind::Reshape) {
            std::memmove(output,left,y.count*vectorWidth);
            return true;
        }
        if (floatPair()) return floatBinary(device,left,right,output,vectorWidth==2);
        if (kind == Kind::FloatAvg) return floatAverage(device,left,output,vectorWidth==2);
        if (kind == Kind::FloatPool && globalPool) return globalMax(device,left,output,vectorWidth==2);
        return floatCompare(device,left,output,vectorWidth==2);
    }
};

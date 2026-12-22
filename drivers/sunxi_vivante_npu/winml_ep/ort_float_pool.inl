/* SPDX-License-Identifier: GPL-2.0-or-later */
// Global max reduces pairs of ordered keys on VIP. A row need not fit
// into the temporary vector and the final block may contain one item.
bool globalMax(SUNXI_NPU_EP_HANDLE device, const void *src, void *dst, bool half) const
{
    const size_t plane = size_t(window[0])*window[1];
    float temp[1024];
    for (size_t c = 0; c < y.count; ++c) {
        float previous = -INFINITY;
        for (size_t base = 0; base < plane; ) {
            const size_t n = plane-base < 1023 ? plane-base : 1023;
            temp[0] = previous;
            for (size_t k = 0; k < n; ++k) {
                temp[k+1] = FloatValue(src,c*plane+base+k,half);
                if (!std::isfinite(temp[k+1])) return false;
            }
            for (size_t count = n+1; count > 1; count = (count+1)/2) {
                if (!compareFloats(device,temp,temp+(count+1)/2,count/2,false)) return false;
            }
            previous = temp[0];
            base += n;
        }
        if (half) static_cast<uint16_t *>(dst)[c] = ToHalf(previous);
        else static_cast<float *>(dst)[c] = previous;
    }
    return true;
}

// The magnitude of one base-4 digit is at most 3. Sum at most 42
// terms on the device so that every signed result lies in [-126,126].
// Combine bit weights in FP64 and divide only after all blocks retire.
bool floatAverage(SUNXI_NPU_EP_HANDLE device, const void *src, void *dst, bool half) const
{
    constexpr unsigned rows = 32, block = 42;
    const unsigned ih = unsigned(a.dims[2]), iw = unsigned(a.dims[3]);
    const unsigned oh = unsigned(y.dims[2]), ow = unsigned(y.dims[3]);
    const unsigned taps = window[0]*window[1];
    Digits parts[rows][block];
    uint8_t ones[block];
    std::memset(ones,129,sizeof(ones));
    for (size_t base = 0; base < y.count; base += rows) {
        const size_t n = y.count-base < rows ? y.count-base : rows;
        double sum[rows] = {};
        unsigned divisor[rows] = {};
        for (unsigned start = 0; start < taps; start += block) {
            const unsigned k = taps-start < block ? taps-start : block;
            bool active[Digits::Count] = {};
            for (size_t i = 0; i < n; ++i) {
                const size_t pos = base+i;
                for (unsigned t = 0; t < k; ++t) {
                    const unsigned r = unsigned(pos/ow%oh)*stride[0] + (start+t)/window[1]*dilation[0];
                    const unsigned c = unsigned(pos%ow)*stride[1] + (start+t)%window[1]*dilation[1];
                    const bool real = r-pad[0] < ih && c-pad[1] < iw;
                    if (real || (includePad && r < ih+pad[0]+pad[2] && c < iw+pad[1]+pad[3]))
                        ++divisor[i];
                    const float x = real ? FloatValue(src,(pos/(oh*ow)*ih+(r-pad[0]))*iw+(c-pad[1]),half) : 0.f;
                    if (!parts[i][t].split(x,active)) return false;
                }
            }
            bool any = false;
            for (bool flag : active) any |= flag;
            if (!any) active[75] = true;
            for (unsigned digit = 0; digit < Digits::Count; ++digit) {
                if (!active[digit]) continue;
                if (!Linear(device,n,k,ones,128,0,1.f,128,
                    [&](size_t i,unsigned t) { return parts[i][t].at(digit); },
                    [&](size_t i,uint8_t q) { sum[i] += std::ldexp(double(int(q)-128),2*int(digit)-150); }))
                    return false;
            }
        }
        for (size_t i = 0; i < n; ++i) {
            if (!divisor[i]) return false;
            const float result = static_cast<float>(sum[i]/divisor[i]);
            if (half) static_cast<uint16_t *>(dst)[base+i] = ToHalf(result);
            else static_cast<float *>(dst)[base+i] = result;
        }
    }
    return true;
}

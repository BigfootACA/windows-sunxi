/* SPDX-License-Identifier: GPL-2.0-or-later */
// Methods on Op. FP16 is widened exactly for input decoding. Device
// comparisons use the leading unequal byte of an order-preserving key.
static uint32_t floatKey(float x)
{
    uint32_t bits;
    std::memcpy(&bits,&x,sizeof(bits));
    return bits ^ ((bits >> 31) ? 0xffffffffu : 0x80000000u);
}

static bool compareFloats(SUNXI_NPU_EP_HANDLE device, float *left, const float *right,
                          size_t n, bool minimum)
{
    constexpr size_t cap = 512;
    uint8_t l[cap], r[cap], decision[cap];
    if (!n || n > cap) return false;
    for (size_t i = 0; i < n; ++i) {
        uint32_t x = floatKey(left[i]), z = floatKey(right[i]);
        const uint32_t d = x ^ z;
        const unsigned shift = d >> 24 ? 24u : d >> 16 ? 16u : d >> 8 ? 8u : 0u;
        l[i] = static_cast<uint8_t>(x >> shift);
        r[i] = static_cast<uint8_t>(z >> shift);
    }
    // Saturating byte subtraction on the VIP yields a positive byte
    // exactly when the first operand exceeds the second.
    if (!Affine(device,n,l,decision,0,r,-1)) return false;
    for (size_t i = 0; i < n; ++i)
        if ((decision[i] != 0) == minimum) left[i] = right[i];
    return true;
}

bool floatBinary(SUNXI_NPU_EP_HANDLE device, const void *src, const void *rhs, void *dst, bool half) const
{
    constexpr unsigned cap = 512;
    const uint8_t coeff[2] = {static_cast<uint8_t>(reverseSub ? 127 : 129),
        static_cast<uint8_t>(kind == Kind::FloatSub && !reverseSub ? 127 : 129)};
    Digits left[cap], right[cap];
    double sums[cap];
    for (size_t base = 0; base < y.count; base += cap) {
        bool active[Digits::Count] = {}, other[Digits::Count] = {};
        const size_t n = y.count-base < cap ? y.count-base : cap;
        std::memset(sums,0,n*sizeof(double));
        for (size_t i = 0; i < n; ++i) {
            if (!left[i].split(FloatValue(src,a.from(base+i,y),half),active) ||
                !right[i].split(FloatValue(rhs,b.from(base+i,y),half),other)) return false;
        }
        bool any = false, anyRight = false;
        const bool mul = kind == Kind::FloatMul;
        for (unsigned u = 0; u < Digits::Count; ++u) {
            if (!mul && other[u]) active[u] = true;
            any |= active[u];
            anyRight |= other[u];
        }
        if (!any || (mul && !anyRight)) {
            std::memset(active,0,sizeof(active));
            std::memset(other,0,sizeof(other));
            active[75] = other[75] = true;
        }
        for (unsigned digit = 0; digit < Digits::Count; ++digit) {
            if (!active[digit]) continue;
            if (mul) {
                for (unsigned v = 0; v < Digits::Count; ++v) {
                    if (!other[v]) continue;
                    if (!Product(device,n,
                        [&](size_t i) { return left[i].at(digit); },
                        [&](size_t i) { return right[i].at(v); },
                        [&](size_t i,uint8_t q) {
                            sums[i] += std::ldexp(double(int(q)-128),int(digit+v)*2-300);
                        },128,128,128,1.f)) return false;
                }
                continue;
            }
            if (!Linear(device,n,2,coeff,128,0,1.f,128,
                [&](size_t i,unsigned t) { return (t ? right[i] : left[i]).at(digit); },
                [&](size_t i,uint8_t v) { sums[i] += std::ldexp(double(int(v)-128),int(digit)*2-150); }))
                return false;
        }
        for (size_t i = 0; i < n; ++i) {
            const float v = static_cast<float>(sums[i]);
            if (half) static_cast<uint16_t *>(dst)[base+i] = ToHalf(v);
            else static_cast<float *>(dst)[base+i] = v;
        }
    }
    return true;
}

bool floatCompare(SUNXI_NPU_EP_HANDLE device, const void *src, void *dst, bool half) const
{
    constexpr size_t cap = 512;
    float accum[cap], operand[cap];
    const bool pool = kind == Kind::FloatPool;
    const unsigned taps = pool ? window[0]*window[1] : 0;
    const unsigned ih = unsigned(a.dims[2]), iw = unsigned(a.dims[3]);
    const unsigned oh = unsigned(y.dims[2]), ow = unsigned(y.dims[3]);
    for (size_t base = 0; base < y.count; base += cap) {
        const size_t n = y.count-base < cap ? y.count-base : cap;
        if (pool) {
            for (size_t i = 0; i < n; ++i) accum[i] = -INFINITY;
            for (unsigned k = 0; k < taps; ++k) {
                for (size_t i = 0; i < n; ++i) {
                    const size_t pos = base+i;
                    const unsigned r = unsigned(pos/ow%oh)*stride[0] + (k/window[1])*dilation[0] - pad[0];
                    const unsigned c = unsigned(pos%ow)*stride[1] + (k%window[1])*dilation[1] - pad[1];
                    if (r >= ih || c >= iw) operand[i] = -INFINITY;
                    else {
                        operand[i] = FloatValue(src,(pos/(oh*ow)*ih+r)*iw+c,half);
                        if (!std::isfinite(operand[i])) return false;
                    }
                }
                if (!compareFloats(device,accum,operand,n,false)) return false;
            }
        } else {
            for (size_t i = 0; i < n; ++i) {
                accum[i] = FloatValue(src,base+i,half);
                if (!std::isfinite(accum[i])) return false;
                operand[i] = low;
            }
            if (!compareFloats(device,accum,operand,n,false)) return false;
            if (kind == Kind::FloatClip) {
                for (size_t i = 0; i < n; ++i) operand[i] = high;
                if (!compareFloats(device,accum,operand,n,true)) return false;
            }
        }
        for (size_t i = 0; i < n; ++i) {
            if (half) static_cast<uint16_t *>(dst)[base+i] = ToHalf(accum[i]);
            else static_cast<float *>(dst)[base+i] = accum[i];
        }
    }
    return true;
}

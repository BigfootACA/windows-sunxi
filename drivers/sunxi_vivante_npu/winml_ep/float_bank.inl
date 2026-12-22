/* SPDX-License-Identifier: GPL-2.0-or-later */
// Exact base-four digit products. Each filter is a different weight
// digit. Each tile is a different input digit over the same rows.
// One bank can retire 64 products with two hardware completions.
static inline int DigitProducts(SUNXI_NPU_EP_HANDLE device, unsigned rows, unsigned depth,
    const Digits (&lhs)[64][12], const Digits (&rhs)[12], const bool *activeA, const bool *activeB,
    double *sums, uint8_t *scratch, uint32_t *sequence)
{
    unsigned a[Digits::Count], b[Digits::Count], na = 0, nb = 0;
    for (unsigned i = 0; i < Digits::Count; ++i) {
        if (activeA[i]) a[na++] = i;
        if (activeB[i]) b[nb++] = i;
    }
    if (!na || nb < 2 || !scratch) return 1;
    const unsigned cols = rows < 8 ? rows : 8;
    const unsigned lines = (rows + cols - 1) / cols;
    const unsigned pitch = (cols+2)*(lines+2);
    const bool large = SupportsLargeBank(device);
    const bool dyn = SupportsLargeBankDyn(device);
    const unsigned maxF = large ? SUNXI_LARGE_BANK_FILTERS : SUNXI_BANK_FILTERS;
    const unsigned maxT = large ? (dyn ? SUNXI_LARGE_BANK_TILES : 32u) : SUNXI_BATCH_MAX;
    const unsigned maxJobs = large ? (dyn ? SUNXI_LARGE_BANK_JOBS : 256u) : (SUNXI_BANK_FILTERS * SUNXI_BATCH_MAX);
    for (unsigned v = 0; v < nb; ) {
        const unsigned left = nb-v;
        const unsigned nf = (!dyn && left == maxF+1u) ? maxF-1u : left < maxF ? left : maxF;
        const unsigned tCap = large ? (maxJobs / nf < maxT ? maxJobs / nf : maxT) : maxT;
        for (unsigned u = 0; u < na; ) {
            unsigned nt = na-u < tCap ? na-u : tCap;
            if (large) {
                auto *packet = reinterpret_cast<SUNXI_NPU_BANK_LARGE *>(scratch);
                auto *payload = scratch + sizeof(*packet);
                *packet = {};
                packet->Width = cols+2;
                packet->Height = lines+2;
                packet->Depth = static_cast<uint8_t>(depth);
                packet->Filters = static_cast<uint8_t>(nf);
                packet->InputZero = packet->OutputZero = 128;
                unsigned bytes = 0;
                while (nt) {
                    packet->Tiles = static_cast<uint8_t>(nt);
                    bytes = SunxiLargeBankBytes(packet);
                    if (bytes) break;
                    --nt;
                }
                if (!bytes) return -1;
                std::memset(payload,128,bytes-sizeof(*packet));
                for (unsigned f = 0; f < nf; ++f) {
                    packet->Scale[f] = 0x3f800000u;
                    for (unsigned k = 0; k < depth; ++k)
                        payload[(f*depth+k)*9+4] = rhs[k].at(b[v+f]);
                }
                auto *input = payload + nf*depth*9;
                for (unsigned t = 0; t < nt; ++t)
                    for (unsigned i = 0; i < rows; ++i) {
                        const unsigned at = (1+i/cols)*(cols+2)+1+i%cols;
                        for (unsigned k = 0; k < depth; ++k)
                            input[(t*depth+k)*pitch+at] = lhs[i][k].at(a[u+t]);
                    }
                const int status = SubmitLargeBank(device,packet);
                if (status) return status == 1 && !v && !u ? 1 : -1;
                if (sequence) *sequence = packet->Sequence;
                for (unsigned f = 0; f < nf; ++f)
                    for (unsigned t = 0; t < nt; ++t) {
                        const int exponent = 2*int(a[u+t]+b[v+f])-300;
                        const auto *result = payload+(f*nt+t)*cols*lines;
                        for (unsigned i = 0; i < rows; ++i)
                            sums[i] += std::ldexp(double(int(result[i])-128),exponent);
                    }
            } else {
                auto *packet = reinterpret_cast<SUNXI_NPU_BANK *>(scratch);
                auto *payload = scratch + sizeof(*packet);
                *packet = {};
                packet->Width = cols+2;
                packet->Height = lines+2;
                packet->Depth = static_cast<uint8_t>(depth);
                packet->Filters = static_cast<uint8_t>(nf);
                packet->Tiles = static_cast<uint8_t>(nt);
                packet->InputZero = packet->OutputZero = 128;
                const unsigned bytes = SunxiBankBytes(packet);
                if (!bytes) return -1;
                std::memset(payload,128,bytes-sizeof(*packet));
                for (unsigned f = 0; f < nf; ++f) {
                    packet->Scale[f] = 0x3f800000u;
                    for (unsigned k = 0; k < depth; ++k)
                        payload[(f*depth+k)*9+4] = rhs[k].at(b[v+f]);
                }
                auto *input = payload + nf*depth*9;
                for (unsigned t = 0; t < nt; ++t)
                    for (unsigned i = 0; i < rows; ++i) {
                        const unsigned at = (1+i/cols)*(cols+2)+1+i%cols;
                        for (unsigned k = 0; k < depth; ++k)
                            input[(t*depth+k)*pitch+at] = lhs[i][k].at(a[u+t]);
                    }
                const int status = SubmitBank(device,packet);
                if (status) return status == 1 && !v && !u ? 1 : -1;
                if (sequence) *sequence = packet->Sequence;
                for (unsigned f = 0; f < nf; ++f)
                    for (unsigned t = 0; t < nt; ++t) {
                        const int exponent = 2*int(a[u+t]+b[v+f])-300;
                        const auto *result = payload+(f*nt+t)*cols*lines;
                        for (unsigned i = 0; i < rows; ++i)
                            sums[i] += std::ldexp(double(int(result[i])-128),exponent);
                    }
            }
            u += nt;
        }
        v += nf;
    }
    return 0;
}

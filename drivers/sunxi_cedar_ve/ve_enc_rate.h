/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#ifdef _KERNEL_MODE
#include "ve_hw.h"
#else
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#endif

/* One state per open file. The fractional byte is committed only once the
 * whole access unit has been delivered, including any filler data NAL. */
typedef struct {
    uint64_t Divisor, Fraction, Carry;
    uint32_t Whole, Qp[2];
    uint32_t Bps,Num,Den,Distance;
} VE_ENC_RATE;

/* A zero bitrate with a valid ratio requests SPS timing only. There
 * is no HRD model or byte budget until VeRateInit enables CBR. */
static inline bool VeRateTiming(VE_ENC_RATE *rate, uint32_t num, uint32_t den)
{
    if (!num || !den || num>240ull*den) return false;
    uint32_t x=num, y=den;
    while (y) { uint32_t rem=x%y; x=y; y=rem; }
    if (num/x>0x7fffffffu) return false;
    memset(rate,0,sizeof(*rate));
    rate->Num=num/x;
    rate->Den=den/x;
    return true;
}

static inline bool VeRateInit(VE_ENC_RATE *rate, uint32_t bps, uint32_t num, uint32_t den)
{
    if (!num || !den || !bps || num>240ull*den) return false;
    const uint64_t dividend=(uint64_t)bps*den, divisor=8ull*num;
    /* Common capacity across HD, UHD and both bitstream slots. */
    if (dividend<128u*divisor || dividend>4194304ull*divisor) return false;
    if (!VeRateTiming(rate,num,den)) return false;
    rate->Bps=bps;
    rate->Divisor=divisor;
    rate->Whole=(uint32_t)(dividend/divisor);
    rate->Fraction=dividend%divisor;
    rate->Carry=0;
    rate->Qp[0]=26;
    rate->Qp[1]=26;
    return true;
}

static inline uint32_t VeRateBudget(const VE_ENC_RATE *rate)
{
    return rate->Whole+(rate->Carry+rate->Fraction>=rate->Divisor ? 1u : 0u);
}

/* AVC all-intra startup. On A733, starting UHD at QP 26 can exhaust the
 * retry budget and force a first picture at 51. Estimate a starting value
 * from bytes per macroblock. 8 bytes/MB at 26 is a heuristic. Each six
 * QP steps halve the estimated size. Keep subsequent feedback unchanged. */
static inline uint32_t VeRateFirstAvcQp(uint32_t width, uint32_t height, uint32_t budget)
{
    const uint64_t mb = ((width + 15ull) / 16u) * ((height + 15ull) / 16u);
    uint64_t estimate = 8u * mb;
    uint32_t qp = 26u;
    while (estimate > budget && qp < 38u) {
        estimate = (estimate * 912u + 512u) >> 10;  /* 2^(-1/6), Q10 */
        ++qp;
    }
    return qp;
}

static inline void VeRateCommit(VE_ENC_RATE *rate, bool predicted, uint32_t qp, uint32_t bytes)
{
    const uint32_t budget=VeRateBudget(rate);
    rate->Distance=predicted ? rate->Distance+1u : 1u;
    rate->Carry+=rate->Fraction;
    if (rate->Carry>=rate->Divisor) rate->Carry-=rate->Divisor;
    /* Track I/P complexity separately. Avoid a retry for tiny fluctuations. */
    const uint32_t step=bytes*2u<budget ? 4u : bytes*4u<budget*3u ? 2u : bytes*8u<budget*7u ? 1u : 0u;
    rate->Qp[predicted ? 1 : 0]=qp>step ? qp-step : 0u;
}

static inline uint32_t VeRateRetry(uint32_t qp, uint32_t bytes, uint32_t budget, uint32_t retries)
{
    /* Bound the number of hardware attempts even on an impossible target. */
    const uint32_t step=bytes>budget*4u ? 12u : bytes>budget*2u ? 6u : bytes*4u>budget*5u ? 3u : 1u;
    return retries>=4u || qp+step>51u ? 51u : qp+step;
}

static inline bool VeRatePad(uint8_t *data, uint32_t capacity, uint32_t bytes,
                             uint32_t budget, bool hevc)
{
    if (bytes>budget || budget>capacity) return false;
    uint8_t *p=data+bytes;
    const uint32_t gap=budget-bytes;
    if (gap<(hevc ? 7u : 6u)) {
        /* Annex B trailing_zero_8bits for a gap shorter than one NAL. */
        memset(p,0,gap);
        return true;
    }
    *p++=0; *p++=0; *p++=0; *p++=1;
    if (hevc) { *p++=38u<<1; *p++=1; } /* FD_NUT, temporal_id_plus1=1 */
    else *p++=12; /* filler_data, nal_ref_idc=0 */
    memset(p,0xff,gap-(hevc ? 7u : 6u));
    data[budget-1]=0x80;
    return true;
}

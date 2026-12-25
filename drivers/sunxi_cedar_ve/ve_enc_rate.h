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
    int64_t Debt; /* bytes sent beyond the constant rate */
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

/* The parameter sets announce a buffer of one second that starts half
 * full. A picture may borrow up to 0.4 s of data from it, and the next
 * pictures pay it back. At a very low frame rate one picture is most of
 * the buffer, and there is less to borrow. */
static inline int64_t VeRateReserve(const VE_ENC_RATE *rate)
{
    const int64_t second=rate->Bps/8u, spare=second-(int64_t)rate->Whole;
    const int64_t reserve=second*2/5;
    return spare<=0 ? 0 : spare<reserve ? spare : reserve;
}

/* Largest and smallest access unit that keep the buffer within bounds.
 * The largest is never below the constant budget. A P picture leaves
 * half of the rest for the pictures after it. */
static inline uint32_t VeRateMax(const VE_ENC_RATE *rate, bool predicted, uint32_t capacity)
{
    int64_t spare=VeRateReserve(rate)-rate->Debt;
    if (spare<0) spare=0;
    const int64_t size=VeRateBudget(rate)+(predicted ? spare/2 : spare);
    return size>capacity ? capacity : (uint32_t)size;
}

static inline uint32_t VeRateMin(const VE_ENC_RATE *rate)
{
    const int64_t size=VeRateBudget(rate)-VeRateReserve(rate)-rate->Debt;
    return size>0 ? (uint32_t)size : 0u;
}

/* Wanted size. An IDR that P pictures follow may take five budgets. The
 * others return the debt within half a second. */
static inline uint32_t VeRateTarget(const VE_ENC_RATE *rate, bool predicted, bool sequence)
{
    const int64_t budget=VeRateBudget(rate);
    if (sequence && !predicted) {
        const int64_t size=budget+VeRateReserve(rate)*3/4-(rate->Debt>0 ? rate->Debt : 0);
        return (uint32_t)(size<budget ? budget : size>budget*5 ? budget*5 : size);
    }
    int64_t frames=rate->Num/(2u*rate->Den);
    if (frames<4) frames=4;
    const int64_t size=budget-rate->Debt/frames;
    return (uint32_t)(size<budget/4 ? budget/4 : size>budget*2 ? budget*2 : size);
}

/* Starting QP for all-intra AVC. On A733, starting UHD at QP 26 can exhaust
 * the retry budget and force a first picture at 51. Estimate a starting value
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

/* QP of the next picture. An IDR is the reference of its whole GOP and
 * gets two steps less than the P pictures. AVC needs about twice the
 * bytes of HEVC for the same first picture. */
static inline uint32_t VeRateQp(const VE_ENC_RATE *rate, bool predicted, bool sequence,
                                bool hevc, uint32_t width, uint32_t height)
{
    if (!rate->Distance && !predicted) {
        const uint32_t target=VeRateTarget(rate,false,sequence);
        if (sequence) return VeRateFirstAvcQp(width,height,hevc ? target : target/2u);
        return hevc ? rate->Qp[0] : VeRateFirstAvcQp(width,height,target);
    }
    if (!predicted && sequence) return rate->Qp[1]>2u ? rate->Qp[1]-2u : 0u;
    return rate->Qp[predicted ? 1 : 0];
}

static inline void VeRateCommit(VE_ENC_RATE *rate, bool predicted, bool sequence, uint32_t qp,
                                uint32_t payload, uint32_t bytes)
{
    const uint64_t target=VeRateTarget(rate,predicted,sequence);
    const bool first=!rate->Distance;
    rate->Distance=predicted ? rate->Distance+1u : 1u;
    /* Fillers count as sent data, but say nothing about the picture. */
    rate->Debt+=(int64_t)bytes-VeRateBudget(rate);
    rate->Carry+=rate->Fraction;
    if (rate->Carry>=rate->Divisor) rate->Carry-=rate->Divisor;
    if (sequence && !predicted) {
        if (first) rate->Qp[1]=qp<50u ? qp+2u : 51u;
        return;
    }
    int next=(int)qp;
    const uint64_t size=payload;
    if (size>target*2u) next+=3;
    else if (size*2u>target*3u) next+=2;
    else if (size*8u>target*9u) next+=1;
    else if (size*3u<target) next-=3;
    else if (size*8u<target*5u) next-=2;
    else if (size*8u<target*7u) next-=1;
    /* Below 10 a picture only grows. */
    rate->Qp[predicted ? 1 : 0]=(uint32_t)(next<10 ? 10 : next>51 ? 51 : next);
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

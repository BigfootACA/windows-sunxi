/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ve_enc_rate.h"

/* Annex B writer shared by the two encoders. Put escapes payload only. */
typedef struct {
    uint8_t *dst;
    uint32_t capacity, length, zeros, pending, count;
} VE_NAL_BITS;

static inline void Byte(VE_NAL_BITS *b, uint8_t value)
{
    if (b->length < b->capacity) b->dst[b->length] = value;
    ++b->length;
}

static inline void Put(VE_NAL_BITS *b, uint32_t value, uint32_t count)
{
    while (count) {
        b->pending = (b->pending << 1) | ((value >> --count) & 1u);
        if (++b->count != 8u) continue;
        if (b->zeros == 2u && b->pending <= 3u) {
            Byte(b, 3u);
            b->zeros = 0;
        }
        Byte(b, (uint8_t)b->pending);
        b->zeros = b->pending ? 0u : b->zeros + 1u;
        b->count = b->pending = 0;
    }
}

static inline void Ue(VE_NAL_BITS *b, uint32_t value)
{
    uint32_t n = 0;
    for (uint32_t code = value + 1u; code > 1u; code >>= 1) ++n;
    Put(b, 0u, n);
    Put(b, value + 1u, n + 1u);
}

static inline void Nal(VE_NAL_BITS *b, uint8_t type)
{
    Byte(b, 0); Byte(b, 0); Byte(b, 0); Byte(b, 1);
    Byte(b, (uint8_t)(type << 1)); Byte(b, 1);
    b->zeros = 0;
}

static inline void End(VE_NAL_BITS *b)
{
    Put(b, 1u, 1u);
    if (b->count) Put(b, 0u, 8u - b->count);
}


/* NAL HRD, one CPB, one second at the represented bitrate. Bitrate
 * syntax is quantized in 64 bit/s steps. Round up, never down. */
static inline void VeRateVui(VE_NAL_BITS *b, const VE_ENC_RATE *r, bool hevc)
{
    Put(b,0,hevc ? 8u : 4u); /* no aspect, colour, chroma or display overrides */
    Put(b,1,1); /* timing_info_present_flag */
    Put(b,r->Den,32);
    Put(b,hevc ? r->Num : 2u*r->Num,32);
    if (!r->Bps) {
        /* HEVC: one tick per POC, no HRD. AVC: fixed rate, no NAL
         * or VCL HRD, no pic_struct. No bitstream restrictions. */
        if (hevc) Put(b,12,4);
        else Put(b,16,5);
        return;
    }
    const uint32_t units = (r->Bps - 1u) / 64u + 1u;
    if (hevc) {
        Put(b,7,3); /* POC proportional, one tick/POC, HRD present */
        Put(b,4,3); /* NAL only, no sub-pictures */
    } else {
        Put(b,3,2); /* fixed frame rate, NAL HRD */
        Ue(b,0);
    }
    Put(b,0,8); /* bit_rate_scale and cpb_size_scale */
    if (hevc) {
        Put(b,23,5); Put(b,15,5); Put(b,7,5);
        Put(b,7,3); /* fixed_pic_rate_general, duration=1, CPB count=1 */
    }
    Ue(b,units-1);
    Ue(b,units*4u-1);
    Put(b,1,1); /* cbr_flag */
    if (!hevc) {
        Put(b,23,5); Put(b,15,5); Put(b,7,5); Put(b,0,5);
        Put(b,0,3); /* no VCL HRD, low_delay_hrd=0, no pic_struct */
    }
    Put(b,0,1); /* bitstream_restriction_flag */
}

static inline void VeAvcNal(VE_NAL_BITS *b, uint8_t header)
{
    Byte(b,0); Byte(b,0); Byte(b,0); Byte(b,1);
    Byte(b,header);
    b->zeros=0;
}

/* SEI payloadSize counts unescaped bytes, before emulation prevention.
 * Delay at an IDR is measured from the preceding buffering period.
 * This encoder never reorders pictures. */
static inline void VeCbrSei(VE_NAL_BITS *b, const VE_ENC_RATE *r, bool hevc, bool idr)
{
    if (hevc) Nal(b,39);
    else VeAvcNal(b,6);
    if (idr) {
        Put(b,0,8); Put(b,hevc ? 9u : 7u,8); /* buffering_period */
        Ue(b,0);
        if (hevc) Put(b,0,18); /* no IRAP offsets, concatenation or delay delta */
        /* Half a second in 90 kHz units, less what is still owed. The
         * delay and its offset add up to the size of the buffer. */
        int64_t wait=45000-(r->Bps ? r->Debt*720000/(int64_t)r->Bps : 0);
        if (wait<1) wait=1;
        if (wait>89999) wait=89999;
        Put(b,(uint32_t)wait,24); Put(b,(uint32_t)(90000-wait),24);
        End(b);
    }
    Put(b,1,8); Put(b,3,8); /* pic_timing */
    uint32_t delay=hevc ? (r->Distance ? r->Distance-1u : 0u) : 2u*r->Distance;
    Put(b,delay,16);
    Put(b,0,8);
    End(b);
}

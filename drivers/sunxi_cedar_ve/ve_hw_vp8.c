/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw.h"

/*
 * VP8 frame decoding on the H.264 block of the A733 video engine (ve_hw.h,
 * section "VP8"). Sequence and fields from Cedrus' cedrus_vp8_setup()
 * (cedrus_vp8.c:654-832) and the header walk cedrus_read_header()
 * (cedrus_vp8.c:436-592); register facts only, restated in our own code.
 * The walk follows VP8's frame header syntax (RFC 6386 9.3-9.11, 19.2):
 * every flag the engine returns decides what it reads next, so a corrupt
 * header can only make it read a bounded number of other bits.
 */

#define VE_BUSY_POLLS       10000u
#define VE_MAX_BITSTREAM    (32u * 1024u * 1024u)
#define VE_ADDR_LIMIT       0x100000000ULL
#define PROB_HALF           128u

static uint32_t Rd(const SUNXI_VE_HW_IO *io, uint32_t off)
{
    return io->Read32(io->Context, off);
}

static void Wr(const SUNXI_VE_HW_IO *io, uint32_t off, uint32_t value)
{
    io->Write32(io->Context, off, value);
}

static bool Below4G(uint64_t addr, uint64_t bytes)
{
    return addr < VE_ADDR_LIMIT && bytes <= VE_ADDR_LIMIT - addr;
}

static bool Aligned(uint64_t addr)
{
    return (addr & (SUNXI_VE_VP8_ADDR_ALIGN - 1u)) == 0u;
}

static bool In8(int8_t v, int lo, int hi)
{
    return v >= lo && v <= hi;
}

static uint32_t HeaderBytes(const SUNXI_VE_VP8_PARAMS *p)
{
    return p->KeyFrame ? 10u : 3u;      /* frame tag, plus start code and size on key frames (vp8:674) */
}

SUNXI_VE_SLICE_CHECK SunxiVeHwVp8CheckFrame(const SUNXI_VE_VP8_DESC *desc)
{
    if (!desc) return SunxiVeSliceBadArgument;
    const SUNXI_VE_VP8_PARAMS *p = &desc->Vp8;
    if (p->Width == 0u || p->Height == 0u || p->Width > SUNXI_VE_VP8_MAX_MBS * 16u ||
        p->Height > SUNXI_VE_VP8_MAX_MBS * 16u) {
        return SunxiVeSliceUnsupported;
    }
    if (p->Version > 3u || p->FilterLevel > 63u || p->Sharpness > 7u || p->Log2Partitions > 3u ||
        p->BaseQIndex > 127u || p->LastSharpness > 7u) {
        return SunxiVeSliceBadValue;
    }
    if (!In8(p->Y1DcDelta, -15, 15) || !In8(p->Y2DcDelta, -15, 15) || !In8(p->Y2AcDelta, -15, 15) ||
        !In8(p->UvDcDelta, -15, 15) || !In8(p->UvAcDelta, -15, 15)) {
        return SunxiVeSliceBadValue;
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (p->SegmentAbsDelta ? !In8(p->SegmentQuant[i], 0, 127) || !In8(p->SegmentLf[i], 0, 63)
                               : !In8(p->SegmentQuant[i], -127, 127) || !In8(p->SegmentLf[i], -63, 63)) {
            return SunxiVeSliceBadValue;
        }
        if (!In8(p->RefLfDelta[i], -63, 63) || !In8(p->ModeLfDelta[i], -63, 63)) return SunxiVeSliceBadValue;
    }

    if (desc->BitstreamPhys == 0ULL || desc->BitstreamBytes > VE_MAX_BITSTREAM) return SunxiVeSliceBadArgument;
    if ((desc->BitstreamPhys & 0xFULL) != 0ULL) return SunxiVeSliceBadAlignment;
    if (!Below4G(desc->BitstreamPhys, (uint64_t)desc->BitstreamBytes + SUNXI_VE_VP8_BITSTREAM_TAIL)) {
        return SunxiVeSliceAddressAbove4G;
    }
    if (p->FirstPartSize == 0u || desc->BitstreamBytes <= HeaderBytes(p) ||
        p->FirstPartSize > desc->BitstreamBytes - HeaderBytes(p)) {
        return SunxiVeSliceBadValue;
    }
    if (desc->EntropyPhys == 0ULL) return SunxiVeSliceBadArgument;
    if (!Aligned(desc->EntropyPhys)) return SunxiVeSliceBadAlignment;
    if (!Below4G(desc->EntropyPhys, SUNXI_VE_VP8_ENTROPY_BYTES)) return SunxiVeSliceAddressAbove4G;
    const uint32_t width = ((uint32_t)p->Width + 15u) & ~15u;
    if ((desc->Pitch & 15u) != 0u || desc->Pitch < width || desc->Pitch > 0xFFF0u) return SunxiVeSliceBadValue;

    for (uint32_t i = 0u; i < SUNXI_VE_VP8_FRAMES; ++i) {
        const SUNXI_VE_VP8_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0ULL) {
            if (i == SUNXI_VE_VP8_CUR) return SunxiVeSliceBadFrame;
            continue;
        }
        if (f->ChromaPhys == 0ULL) return SunxiVeSliceBadFrame;
        if (!Aligned(f->LumaPhys) || !Aligned(f->ChromaPhys)) return SunxiVeSliceBadAlignment;
        if (!Below4G(f->LumaPhys, 1u) || !Below4G(f->ChromaPhys, 1u)) return SunxiVeSliceAddressAbove4G;
    }
    return SunxiVeSliceOk;
}

bool SunxiVeHwVp8FrameFits(const SUNXI_VE_VP8_DESC *desc, const SUNXI_VE_VP8_EXTENTS *ext)
{
    if (!desc || !ext) return false;
    const SUNXI_VE_VP8_PARAMS *p = &desc->Vp8;
    if (ext->Bitstream < (uint64_t)desc->BitstreamBytes + SUNXI_VE_VP8_BITSTREAM_TAIL) return false;
    if (ext->Entropy < SUNXI_VE_VP8_ENTROPY_BYTES) return false;
    const uint64_t luma = (uint64_t)desc->Pitch * (((uint32_t)p->Height + 15u) & ~15u);
    for (uint32_t i = 0u; i < SUNXI_VE_VP8_FRAMES; ++i) {
        if (p->Frames[i].LumaPhys == 0ULL) continue;
        if (ext->Frames[i].Luma < luma || ext->Frames[i].Chroma < luma / 2u) return false;
    }
    return true;
}

/* ---- the header walk (vp8:436-592) ------------------------------------------ */

typedef struct {
    const SUNXI_VE_HW_IO *io;
    bool ok;
} WALK;

static bool WaitClear(const SUNXI_VE_HW_IO *io, uint32_t bit)
{
    for (uint32_t i = 0u; i < VE_BUSY_POLLS; ++i) {
        if ((Rd(io, SUNXI_VE_H264_STATUS) & bit) == 0u) return true;
    }
    return false;
}

/* count bits (1..8) through the boolean decoder at probability prob (vp8:436-447). */
static uint32_t Get(WALK *w, uint32_t count, uint32_t prob)
{
    if (!w->ok) return 0u;
    Wr(w->io, SUNXI_VE_H264_TRIGGER,
       SUNXI_VE_H264_TRIG_VP8_GET_BITS | ((count - 1u) & 7u) << 16 | (prob & 0xFFu) << 24);
    if (!WaitClear(w->io, SUNXI_VE_H264_STAT_VLD_BUSY)) {
        w->ok = false;
        return 0u;
    }
    return Rd(w->io, SUNXI_VE_H264_BASIC_BITS);
}

static uint32_t Flag(WALK *w)
{
    return Get(w, 1u, PROB_HALF);
}

/* A signed field: flag, magnitude, sign (RFC 6386 19.2). */
static void SkipOptionalSigned(WALK *w, uint32_t bits)
{
    if (Flag(w)) {
        (void)Get(w, bits, PROB_HALF);
        (void)Flag(w);
    }
}

/* mv_entropy_update_probs (RFC 6386 17.2, the update probabilities of the MV probabilities). */
static const uint8_t kMvUpdateProbs[2][19] = {
    { 237, 246, 253, 253, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 250, 250, 252, 254, 254 },
    { 231, 243, 245, 253, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 251, 251, 254, 254, 254 },
};

static bool WalkHeader(const SUNXI_VE_HW_IO *io, const SUNXI_VE_VP8_PARAMS *p)
{
    WALK w = { io, true };
    if (p->KeyFrame) {
        (void)Flag(&w);                                     /* color_space */
        (void)Flag(&w);                                     /* clamping_type */
    }
    if (Flag(&w)) {                                         /* segmentation_enabled */
        const uint32_t updateMap = Flag(&w);
        if (Flag(&w)) {                                     /* update_segment_feature_data */
            (void)Flag(&w);                                 /* segment_feature_mode */
            for (uint32_t i = 0u; i < 4u; ++i) SkipOptionalSigned(&w, 7u);
            for (uint32_t i = 0u; i < 4u; ++i) SkipOptionalSigned(&w, 6u);
        }
        if (updateMap) {
            for (uint32_t i = 0u; i < 3u; ++i)
                if (Flag(&w)) (void)Get(&w, 8u, PROB_HALF);
        }
    }
    (void)Flag(&w);                                         /* filter_type */
    (void)Get(&w, 6u, PROB_HALF);                           /* loop_filter_level */
    (void)Get(&w, 3u, PROB_HALF);                           /* sharpness_level */
    if (Flag(&w)) {                                         /* loop_filter_adj_enable */
        if (Flag(&w)) {                                     /* mode_ref_lf_delta_update */
            for (uint32_t i = 0u; i < 8u; ++i) SkipOptionalSigned(&w, 6u);
        }
    }
    (void)Get(&w, 2u, PROB_HALF);                           /* log2_nbr_of_dct_partitions */
    (void)Get(&w, 7u, PROB_HALF);                           /* y_ac_qi */
    for (uint32_t i = 0u; i < 5u; ++i) SkipOptionalSigned(&w, 4u);
    if (!p->KeyFrame) {
        const uint32_t refreshGolden = Flag(&w), refreshAlt = Flag(&w);
        if (!refreshGolden) (void)Get(&w, 2u, PROB_HALF);   /* copy_buffer_to_golden */
        if (!refreshAlt) (void)Get(&w, 2u, PROB_HALF);      /* copy_buffer_to_alternate */
        (void)Flag(&w);                                     /* sign_bias_golden */
        (void)Flag(&w);                                     /* sign_bias_alternate */
    }
    (void)Flag(&w);                                         /* refresh_entropy_probs */
    if (!p->KeyFrame) (void)Flag(&w);                       /* refresh_last */
    if (!w.ok) return false;

    /* token_prob_update: the engine reads and applies it to the table (vp8:562-564). */
    Wr(io, SUNXI_VE_H264_TRIGGER, SUNXI_VE_H264_TRIG_VP8_UPDATE_COEF);
    if (!WaitClear(io, SUNXI_VE_H264_STAT_VP8_UPPROB_BUSY)) return false;
    Wr(io, SUNXI_VE_H264_STATUS, SUNXI_VE_H264_STAT_INT_MASK);

    if (Flag(&w)) (void)Get(&w, 8u, PROB_HALF);             /* mb_no_coeff_skip, prob_skip_false */
    if (!p->KeyFrame) {
        (void)Get(&w, 8u, PROB_HALF);                       /* prob_intra */
        (void)Get(&w, 8u, PROB_HALF);                       /* prob_last */
        (void)Get(&w, 8u, PROB_HALF);                       /* prob_gf */
        if (Flag(&w))                                       /* intra_16x16_prob_update_flag */
            for (uint32_t i = 0u; i < 4u; ++i) (void)Get(&w, 8u, PROB_HALF);
        if (Flag(&w))                                       /* intra_chroma_prob_update_flag */
            for (uint32_t i = 0u; i < 3u; ++i) (void)Get(&w, 8u, PROB_HALF);
        for (uint32_t i = 0u; i < 2u; ++i)                  /* mv_prob_update */
            for (uint32_t j = 0u; j < 19u; ++j)
                if (Get(&w, 1u, kMvUpdateProbs[i][j])) (void)Get(&w, 7u, PROB_HALF);
    }
    return w.ok;
}

static uint32_t LfDeltas(const int8_t *d)
{
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) v |= ((uint32_t)(int32_t)d[i] & 0x7Fu) << (8u * i);
    return v;
}

static uint32_t Segments(const int8_t *d)
{
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) v |= ((uint32_t)(int32_t)d[i] & 0xFFu) << (8u * i);
    return v;
}

bool SunxiVeHwVp8StartFrame(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_VP8_DESC *desc)
{
    if (!io || !io->Read32 || !io->Write32 || !desc) return false;
    const SUNXI_VE_VP8_PARAMS *p = &desc->Vp8;
    const uint32_t mbw = ((uint32_t)p->Width + 15u) / 16u, mbh = ((uint32_t)p->Height + 15u) / 16u;
    const uint32_t width = mbw * 16u, rows = mbh * 16u;

    /* ---- engine (H.264 block, cedrus_hw.c:50-54) and output ---- */
    uint32_t mode = SUNXI_VE_MODE_ENGINE_H264 | SUNXI_VE_MODE_DDR_BW_128 | SUNXI_VE_MODE_REC_WR_2MB;
    if (width > 2048u) mode |= SUNXI_VE_MODE_WIDTH_OVER_2048;
    if (width > 4095u) mode |= SUNXI_VE_MODE_WIDTH_4096;
    if (quirks & SUNXI_VE_QUIRK_MODE_BIT10) mode |= SUNXI_VE_MODE_BIT10;
    Wr(io, SUNXI_VE_MODE, mode);
    Wr(io, SUNXI_VE_BUF_CTRL, Rd(io, SUNXI_VE_BUF_CTRL) & ~SUNXI_VE_BUF_CTRL_MASK);
    Wr(io, SUNXI_VE_PRIMARY_OUT_FMT,
       (Rd(io, SUNXI_VE_PRIMARY_OUT_FMT) & ~SUNXI_VE_PRIMARY_OUT_FMT_MASK) | SUNXI_VE_PRIMARY_OUT_FMT_NV12);
    Wr(io, SUNXI_VE_PRIMARY_CHROMA_LEN, desc->Pitch * rows / 4u);
    Wr(io, SUNXI_VE_PRIMARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));

    /* ---- VP8 mode, partitions, bitstream from after the uncompressed header (vp8:667-701) ---- */
    /* Bit 10 kept, as the H.264 path keeps it (SUNXI_VE_QUIRK_CTRL_BIT10, the vendor value after every reset): VP8 frames never completed on the A7Z (GPU 307) with it cleared. */
    const uint32_t ctrl10 = (quirks & SUNXI_VE_QUIRK_CTRL_BIT10) ? SUNXI_VE_H264_CTRL_BIT10 : 0u;
    Wr(io, SUNXI_VE_H264_CTRL, SUNXI_VE_H264_CTRL_VP8 | ctrl10);
    Wr(io, SUNXI_VE_VP8_FIRST_PART_LEN, p->FirstPartSize * 8u);
    Wr(io, SUNXI_VE_VP8_PART_SIZE_OFFSET, p->FirstPartSize + HeaderBytes(p));
    /* As the H.264 start: the bitstream DMA idle before its registers change (STATUS bit 22 was set on the A7Z). */
    if (quirks & SUNXI_VE_QUIRK_WAIT_DMA_IDLE) {
        for (uint32_t i = 0u; i < VE_BUSY_POLLS; ++i) {
            if ((Rd(io, SUNXI_VE_H264_STATUS) & SUNXI_VE_H264_STAT_DMA_BUSY) == 0u) break;
        }
    }
    const uint32_t bs = (uint32_t)desc->BitstreamPhys;
    Wr(io, SUNXI_VE_H264_VLD_LEN, desc->BitstreamBytes * 8u);
    Wr(io, SUNXI_VE_H264_VLD_OFFSET, HeaderBytes(p) * 8u);
    Wr(io, SUNXI_VE_H264_VLD_END, bs + desc->BitstreamBytes - ((quirks & SUNXI_VE_QUIRK_VLD_END_LAST_BYTE) ? 1u : 0u));
    Wr(io, SUNXI_VE_H264_VLD_ADDR,
       (bs & 0x0FFFFFF0u) | (bs >> 28) | SUNXI_VE_H264_VLD_ADDR_FIRST | SUNXI_VE_H264_VLD_ADDR_VALID |
           SUNXI_VE_H264_VLD_ADDR_LAST);
    Wr(io, SUNXI_VE_H264_TRIGGER, SUNXI_VE_H264_TRIG_INIT_VLD);
    Wr(io, SUNXI_VE_VP8_ENTROPY_ADDR, (uint32_t)desc->EntropyPhys);

    /* ---- picture parameters (vp8:705-750) ---- */
    uint32_t pps = 0u;
    switch (p->Version) {
    case 1u: pps |= SUNXI_VE_VP8_PPS_FILTER_SIMPLE | SUNXI_VE_VP8_PPS_BILINEAR; break;
    case 2u: pps |= SUNXI_VE_VP8_PPS_LPF_DISABLE | SUNXI_VE_VP8_PPS_BILINEAR; break;
    case 3u: pps |= SUNXI_VE_VP8_PPS_LPF_DISABLE | SUNXI_VE_VP8_PPS_FULL_PIXEL; break;
    default: break;
    }
    if (p->UpdateMbSegmentationMap) pps |= SUNXI_VE_VP8_PPS_UPDATE_SEGMENT_MAP;
    if (p->SegmentAbsDelta) pps |= SUNXI_VE_VP8_PPS_SEGMENT_ABS;
    if (p->SegmentationEnabled) pps |= SUNXI_VE_VP8_PPS_SEGMENTATION;
    if (p->LastFilterSimple) pps |= SUNXI_VE_VP8_PPS_LAST_LF_SIMPLE;
    pps |= ((uint32_t)p->Sharpness & 7u) << SUNXI_VE_VP8_PPS_SHARPNESS_SHIFT;
    if (p->FilterSimple) pps |= SUNXI_VE_VP8_PPS_LF_SIMPLE;
    pps |= ((uint32_t)p->FilterLevel & 0x3Fu) << SUNXI_VE_VP8_PPS_LF_LEVEL_SHIFT;
    if (p->LfDeltaEnabled) pps |= SUNXI_VE_VP8_PPS_LF_DELTA_ENABLE;
    if (p->LfDeltaUpdate) pps |= SUNXI_VE_VP8_PPS_LF_DELTA_UPDATE;
    pps |= ((uint32_t)p->Log2Partitions & 3u) << SUNXI_VE_VP8_PPS_PARTITIONS_SHIFT;
    if (p->MbNoCoeffSkip) pps |= SUNXI_VE_VP8_PPS_MB_NO_COEFF_SKIP;
    pps |= SUNXI_VE_VP8_PPS_RELOAD_PROBS;
    if (p->SignBiasGolden) pps |= SUNXI_VE_VP8_PPS_GOLDEN_SIGN_BIAS;
    if (p->SignBiasAltref) pps |= SUNXI_VE_VP8_PPS_ALTREF_SIGN_BIAS;
    if (p->LastFrameP) pps |= SUNXI_VE_VP8_PPS_LAST_P_FRAME;
    pps |= ((uint32_t)p->LastSharpness & 7u) << SUNXI_VE_VP8_PPS_LAST_SHARPNESS_SHIFT;
    if (!p->KeyFrame) pps |= SUNXI_VE_VP8_PPS_P_FRAME;
    Wr(io, SUNXI_VE_VP8_PPS, pps);

    /* ---- the header, through the engine (vp8:752) ---- */
    if (!WalkHeader(io, p)) return false;

    /* ---- what the walk changed, then the frame (vp8:754-816) ---- */
    Wr(io, SUNXI_VE_H264_CUR_MB_NUM, 0u);
    Wr(io, SUNXI_VE_H264_MB_ADDR, 0u);
    Wr(io, SUNXI_VE_H264_ERROR_CASE, 0u);
    Wr(io, SUNXI_VE_VP8_QP_DELTA,
       ((uint32_t)(int32_t)p->UvAcDelta & 0x1Fu) << 27 | ((uint32_t)(int32_t)p->UvDcDelta & 0x1Fu) << 22 |
           ((uint32_t)(int32_t)p->Y2AcDelta & 0x1Fu) << 17 | ((uint32_t)(int32_t)p->Y2DcDelta & 0x1Fu) << 12 |
           ((uint32_t)(int32_t)p->Y1DcDelta & 0x1Fu) << 7 | ((uint32_t)p->BaseQIndex & 0x7Fu));
    Wr(io, SUNXI_VE_VP8_FSIZE, (mbw & 0xFFu) << 8 | (mbh & 0xFFu));
    Wr(io, SUNXI_VE_VP8_PICSIZE, ((uint32_t)p->Width & 0xFFFu) << 16 | ((uint32_t)p->Height & 0xFFFu));
    Wr(io, SUNXI_VE_VP8_SEGMENT_QUANT, Segments(p->SegmentQuant));
    Wr(io, SUNXI_VE_VP8_SEGMENT_LF, Segments(p->SegmentLf));
    Wr(io, SUNXI_VE_VP8_REF_LF_DELTA, LfDeltas(p->RefLfDelta));
    Wr(io, SUNXI_VE_VP8_MODE_LF_DELTA, LfDeltas(p->ModeLfDelta));

    const SUNXI_VE_VP8_FRAME *cur = &p->Frames[SUNXI_VE_VP8_CUR];
    const SUNXI_VE_VP8_FRAME *last = p->Frames[SUNXI_VE_VP8_LAST].LumaPhys ? &p->Frames[SUNXI_VE_VP8_LAST] : cur;
    const SUNXI_VE_VP8_FRAME *gold = p->Frames[SUNXI_VE_VP8_GOLDEN].LumaPhys ? &p->Frames[SUNXI_VE_VP8_GOLDEN] : cur;
    const SUNXI_VE_VP8_FRAME *alt = p->Frames[SUNXI_VE_VP8_ALTREF].LumaPhys ? &p->Frames[SUNXI_VE_VP8_ALTREF] : cur;
    Wr(io, SUNXI_VE_VP8_REC_LUMA, (uint32_t)cur->LumaPhys);
    Wr(io, SUNXI_VE_VP8_REC_CHROMA, (uint32_t)cur->ChromaPhys);
    Wr(io, SUNXI_VE_VP8_FWD_LUMA, (uint32_t)last->LumaPhys);
    Wr(io, SUNXI_VE_VP8_FWD_CHROMA, (uint32_t)last->ChromaPhys);
    Wr(io, SUNXI_VE_VP8_BWD_LUMA, (uint32_t)gold->LumaPhys);
    Wr(io, SUNXI_VE_VP8_BWD_CHROMA, (uint32_t)gold->ChromaPhys);
    Wr(io, SUNXI_VE_VP8_ALT_LUMA, (uint32_t)alt->LumaPhys);
    Wr(io, SUNXI_VE_VP8_ALT_CHROMA, (uint32_t)alt->ChromaPhys);

    /* ---- interrupts, decode (vp8:818-820, 866-872) ---- */
    Wr(io, SUNXI_VE_H264_STATUS, SUNXI_VE_H264_STAT_INT_MASK);
    Wr(io, SUNXI_VE_H264_CTRL, SUNXI_VE_H264_CTRL_VP8 | ctrl10 | SUNXI_VE_H264_CTRL_INT_ERROR | SUNXI_VE_H264_CTRL_INT_SLICE);
    Wr(io, SUNXI_VE_H264_TRIGGER, SUNXI_VE_H264_TRIG_VP8_DECODE);
    return true;
}

uint32_t SunxiVeHwVp8AckIrq(const SUNXI_VE_HW_IO *io)
{
    return SunxiVeHwAckIrq(io);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw.h"

/*
 * MPEG-4 Part 2 / H.263 / Sorenson Spark packet decoding on the MPEG engine
 * of the A733 video engine (ve_hw.h, section "MPEG-4 Part 2"). Register
 * layout from Allwinner's LGPL mp4_register.h, the order from mp4_hal.c
 * mp4_set_vop_info() / mp4_set_vbv_info() (m4hal:237-678), restated in our
 * own code. The output and reference format (linear NV12 through the primary
 * output) is the one the MPEG-1/2 path uses (notes §5).
 */

#define VE_MAX_BITSTREAM    (16u * 1024u * 1024u)   /* VLD_LEN has 28 bits */
#define VE_ADDR_LIMIT       0x100000000ULL

static uint32_t Rd(const SUNXI_VE_HW_IO *io, uint32_t off)
{
    return io->Read32(io->Context, off);
}

static void Wr(const SUNXI_VE_HW_IO *io, uint32_t off, uint32_t value)
{
    io->Write32(io->Context, off, value);
}

static bool Below(uint64_t addr, uint64_t bytes, uint64_t limit)
{
    return addr < limit && bytes <= limit - addr;
}

static uint32_t Mpeg4Mode(uint32_t quirks, uint32_t picWidth)
{
    uint32_t mode = SUNXI_VE_MODE_ENGINE_MPEG | SUNXI_VE_MODE_DDR_BW_128 | SUNXI_VE_MODE_REC_WR_2MB;
    if (picWidth > 2048u) mode |= SUNXI_VE_MODE_WIDTH_OVER_2048;
    if (quirks & SUNXI_VE_QUIRK_MODE_BIT10) mode |= SUNXI_VE_MODE_BIT10;
    return mode;
}

SUNXI_VE_MPEG4_AUX_SIZES SunxiVeHwMpeg4AuxBytes(uint32_t widthInMbs, uint32_t heightInMbs)
{
    /* x, y: MB columns / rows rounded up to even; doubled rows of MB info and flags past 2048 pixels (notes §3) */
    const uint32_t x = (widthInMbs + 1u) & ~1u;
    const uint32_t y = (heightInMbs + 1u) & ~1u;
    const uint32_t wide = widthInMbs * 16u > 2048u ? 2u : 1u;
    SUNXI_VE_MPEG4_AUX_SIZES s;
    s.MbInfo = 2048u * y * wide;
    s.DcAc = 64u * x;
    s.NotCoded = 16u * y * wide;
    return s;
}

static bool FrameOk(const SUNXI_VE_MPEG12_FRAME *f)
{
    return (f->LumaPhys & (SUNXI_VE_MPEG_ADDR_ALIGN - 1u)) == 0u &&
           (f->ChromaPhys & (SUNXI_VE_MPEG_ADDR_ALIGN - 1u)) == 0u;
}

SUNXI_VE_SLICE_CHECK SunxiVeHwMpeg4CheckPacket(const SUNXI_VE_MPEG4_DESC *desc)
{
    if (!desc) return SunxiVeSliceBadArgument;
    const SUNXI_VE_MPEG4_PARAMS *p = &desc->Mpeg4;

    if (p->WidthInMbs == 0u || p->WidthInMbs > SUNXI_VE_MPEG4_MAX_MBS || p->HeightInMbs == 0u ||
        p->HeightInMbs > SUNXI_VE_MPEG_MAX_MBS) {
        return SunxiVeSliceUnsupported;
    }
    const uint32_t width = (uint32_t)p->WidthInMbs * 16u;
    const uint32_t height = (uint32_t)p->HeightInMbs * 16u;
    if (p->BoundaryWidth == 0u || p->BoundaryWidth > width || p->BoundaryHeight == 0u || p->BoundaryHeight > height) {
        return SunxiVeSliceBadValue;
    }
    if (p->VopCodingType > SUNXI_VE_MPEG4_VOP_S || p->ColocatedVopType > SUNXI_VE_MPEG4_VOP_S) return SunxiVeSliceBadValue;
    const bool b = p->VopCodingType == SUNXI_VE_MPEG4_VOP_B;
    const bool s = p->VopCodingType == SUNXI_VE_MPEG4_VOP_S;
    if (p->FcodeForward > 7u || p->FcodeBackward > 7u) return SunxiVeSliceBadValue;
    if (p->VopCodingType != SUNXI_VE_MPEG4_VOP_I && p->FcodeForward == 0u) return SunxiVeSliceBadValue;
    if (b && p->FcodeBackward == 0u) return SunxiVeSliceBadValue;
    if (p->IntraDcVlcThr > 7u || p->WarpingPoints > 3u || p->WarpingAccuracy > 3u) return SunxiVeSliceBadValue;
    if (p->QpelRounding > SUNXI_VE_MPEG4_QPEL_DIVX_OLD) return SunxiVeSliceBadValue;
    if (p->SpriteLumaShift > 31u || p->SpriteChromaShift > 31u) return SunxiVeSliceBadValue;
    if (!s && p->WarpingPoints != 0u) return SunxiVeSliceBadValue;
    /* short header: no interlace, quarter-pel, MPEG matrices or sprites (14496-2 6.2.5.1) */
    if (p->ShortVideoHeader && (p->Interlaced || p->QuarterSample || p->QuantType || s)) return SunxiVeSliceBadValue;
    if (p->QuantType) {
        for (uint32_t i = 0u; i < 64u; ++i) {
            if (p->IntraMatrix[i] == 0u || p->NonIntraMatrix[i] == 0u) return SunxiVeSliceBadValue;
        }
    }
    if (s) {
        /* the halved register form keeps 16 bits plus the low bit: deltas within 17 bits signed */
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (p->SpriteLuma[i] < -65536 || p->SpriteLuma[i] > 65535 || p->SpriteChroma[i] < -65536 ||
                p->SpriteChroma[i] > 65535) {
                return SunxiVeSliceBadValue;
            }
        }
    }

    const uint32_t mbs = (uint32_t)p->WidthInMbs * p->HeightInMbs;
    if (desc->MbCount == 0u || desc->FirstMb >= mbs || desc->MbCount > mbs - desc->FirstMb) return SunxiVeSliceBadValue;
    if (desc->Quantizer == 0u || desc->Quantizer > 31u) return SunxiVeSliceBadValue;

    if (desc->BitstreamPhys == 0ULL || desc->BitstreamBytes < 1u || desc->BitstreamBytes > VE_MAX_BITSTREAM) {
        return SunxiVeSliceBadArgument;
    }
    if (desc->StartBit >= desc->BitstreamBytes * 8u) return SunxiVeSliceBadValue;
    if ((desc->BitstreamPhys & 0xFULL) != 0ULL) return SunxiVeSliceBadAlignment;
    if (!Below(desc->BitstreamPhys, (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL, VE_ADDR_LIMIT)) {
        return SunxiVeSliceAddressAbove4G;
    }
    if ((desc->Pitch & 15u) != 0u || desc->Pitch < width || desc->Pitch > 0xFFF0u) return SunxiVeSliceBadValue;

    for (uint32_t i = 0u; i < SUNXI_VE_MPEG4_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0ULL) continue;
        if (f->ChromaPhys == 0ULL) return SunxiVeSliceBadFrame;
        if (!FrameOk(f)) return SunxiVeSliceBadAlignment;
        if (i == SUNXI_VE_MPEG4_CUR && ((f->LumaPhys | f->ChromaPhys) & (SUNXI_VE_MPEG_OUT_ALIGN - 1u)) != 0u) {
            return SunxiVeSliceBadAlignment;
        }
        if (!Below(f->LumaPhys, 1u, VE_ADDR_LIMIT) || !Below(f->ChromaPhys, 1u, VE_ADDR_LIMIT)) {
            return SunxiVeSliceAddressAbove4G;
        }
    }
    if (p->Frames[SUNXI_VE_MPEG4_CUR].LumaPhys == 0ULL) return SunxiVeSliceBadFrame;
    if (p->VopCodingType != SUNXI_VE_MPEG4_VOP_I && p->Frames[SUNXI_VE_MPEG4_FWD].LumaPhys == 0ULL) return SunxiVeSliceBadFrame;
    if (b && p->Frames[SUNXI_VE_MPEG4_BWD].LumaPhys == 0ULL) return SunxiVeSliceBadFrame;

    const uint64_t aux[3] = { p->MbInfoPhys, p->DcAcPhys, p->NotCodedPhys };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (aux[i] == 0ULL) return SunxiVeSliceBadArgument;
        if ((aux[i] & (SUNXI_VE_MPEG4_AUX_ALIGN - 1u)) != 0u) return SunxiVeSliceBadAlignment;
        if (!Below(aux[i], 1u, SUNXI_VE_MPEG4_AUX_LIMIT)) return SunxiVeSliceAddressAbove4G;
    }
    return SunxiVeSliceOk;
}

bool SunxiVeHwMpeg4PacketFits(const SUNXI_VE_MPEG4_DESC *desc, const SUNXI_VE_MPEG4_EXTENTS *ext)
{
    if (!desc || !ext) return false;
    const SUNXI_VE_MPEG4_PARAMS *p = &desc->Mpeg4;
    if (ext->Bitstream < (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL) return false;
    const uint64_t luma = (uint64_t)desc->Pitch * p->HeightInMbs * 16u;
    for (uint32_t i = 0u; i < SUNXI_VE_MPEG4_FRAMES; ++i) {
        if (p->Frames[i].LumaPhys == 0ULL) continue;
        if (ext->Frames[i].Luma < luma || ext->Frames[i].Chroma < luma / 2u) return false;
    }
    const SUNXI_VE_MPEG4_AUX_SIZES need = SunxiVeHwMpeg4AuxBytes(p->WidthInMbs, p->HeightInMbs);
    if (ext->MbInfo < need.MbInfo || ext->DcAc < need.DcAc || ext->NotCoded < need.NotCoded) return false;
    if (!Below(p->MbInfoPhys, ext->MbInfo, SUNXI_VE_MPEG4_AUX_LIMIT) ||
        !Below(p->DcAcPhys, ext->DcAc, SUNXI_VE_MPEG4_AUX_LIMIT) ||
        !Below(p->NotCodedPhys, ext->NotCoded, SUNXI_VE_MPEG4_AUX_LIMIT)) {
        return false;
    }
    return true;
}

static uint32_t Flag(uint8_t v, uint32_t bit)
{
    return v ? bit : 0u;
}

/*
 * Quarter-pel chroma MV rounding modes of CTRL (m4hal:330-390, notes §2.1).
 * Field MVs: mode 1 ("divided by 2, then Div2Round, y >> 1") for every
 * family, the derivation of 14496-2 and libavcodec's qpel_motion() for
 * field-based prediction (it has no encoder workaround there). The vendor's
 * mode 2 for non-XviD P-VOPs put the chroma of field-predicted macroblocks
 * off by up to 64 in a libavcodec interlaced qpel stream (A7Z 2026-12-14).
 */
static uint32_t QpelModes(const SUNXI_VE_MPEG4_PARAMS *p)
{
    if (!p->QuarterSample) return 0u;
    uint32_t mv1 = 0u, mv4 = 0u;
    const uint32_t fld = 1u;
    if (p->VopCodingType == SUNXI_VE_MPEG4_VOP_B) {
        if (p->QpelRounding != SUNXI_VE_MPEG4_QPEL_XVID) {
            mv1 = 1u;
            mv4 = 2u;
        }
    } else if (p->QpelRounding != SUNXI_VE_MPEG4_QPEL_XVID) {
        mv1 = p->QpelRounding == SUNXI_VE_MPEG4_QPEL_DIVX503 ? 2u : 1u;
        mv4 = 1u;
    }
    return (fld << SUNXI_VE_MPEG4_CTRL_FIELD_QPEL_SHIFT) | (mv1 << SUNXI_VE_MPEG4_CTRL_MV1_QPEL_SHIFT) |
           (mv4 << SUNXI_VE_MPEG4_CTRL_MV4_QPEL_SHIFT);
}

static bool Fits16(int32_t v)
{
    return v >= -32768 && v <= 32767;
}

static uint32_t Pair16(int32_t hi, int32_t lo)
{
    return ((uint32_t)hi << 16) | ((uint32_t)lo & 0xFFFFu);
}

/* The sprite registers (m4hal:432-486): deltas halved, with their low bits in SHIFT, when one needs 17 bits. */
static void WriteSprite(const SUNXI_VE_HW_IO *io, const SUNXI_VE_MPEG4_PARAMS *p)
{
    bool halve = false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!Fits16(p->SpriteLuma[i]) || !Fits16(p->SpriteChroma[i])) halve = true;
    }
    int32_t l[4], c[4];
    uint32_t low = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        l[i] = halve ? p->SpriteLuma[i] >> 1 : p->SpriteLuma[i];
        c[i] = halve ? p->SpriteChroma[i] >> 1 : p->SpriteChroma[i];
        if (halve) {
            low |= ((uint32_t)p->SpriteLuma[i] & 1u) << i;
            low |= ((uint32_t)p->SpriteChroma[i] & 1u) << (4u + i);
        }
    }
    const uint32_t shift = ((uint32_t)p->SpriteLumaShift & 0x1Fu) | (((uint32_t)p->SpriteChromaShift & 0x1Fu) << 8) |
                           (low << 16) | (halve ? (1u << 31) : 0u);
    Wr(io, SUNXI_VE_MPEG4_SPRITE_LUMA_OFFSET, Pair16(p->SpriteLumaX0, p->SpriteLumaY0));
    Wr(io, SUNXI_VE_MPEG4_SPRITE_LUMA_DX, Pair16(l[0], l[1]));
    Wr(io, SUNXI_VE_MPEG4_SPRITE_LUMA_DY, Pair16(l[2], l[3]));
    Wr(io, SUNXI_VE_MPEG4_SPRITE_SHIFT, shift);
    Wr(io, SUNXI_VE_MPEG4_SPRITE_CHROMA_X0, (uint32_t)p->SpriteChromaX0);
    Wr(io, SUNXI_VE_MPEG4_SPRITE_CHROMA_Y0, (uint32_t)p->SpriteChromaY0);
    Wr(io, SUNXI_VE_MPEG4_SPRITE_CHROMA_DX, Pair16(c[0], c[1]));
    Wr(io, SUNXI_VE_MPEG4_SPRITE_CHROMA_DY, Pair16(c[2], c[3]));
    Wr(io, SUNXI_VE_MPEG4_MV5, (((uint32_t)p->GmcLumaMv[0] & 0x7FFFu) << 16) | ((uint32_t)p->GmcLumaMv[1] & 0x7FFFu));
    Wr(io, SUNXI_VE_MPEG4_MV6, (((uint32_t)p->GmcChromaMv[0] & 0x7FFFu) << 16) | ((uint32_t)p->GmcChromaMv[1] & 0x7FFFu));
}

bool SunxiVeHwMpeg4StartPacket(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_MPEG4_DESC *desc)
{
    if (!io || !io->Read32 || !io->Write32 || !desc) return false;
    const SUNXI_VE_MPEG4_PARAMS *p = &desc->Mpeg4;
    const uint32_t width = (uint32_t)p->WidthInMbs * 16u;
    const uint32_t rows = (uint32_t)p->HeightInMbs * 16u;

    /*
     * ---- engine and output, linear NV12 (as MPEG-1/2, ve_hw_mpeg12.c; notes §5) ----
     * The reconstruction is not written (CTRL bit 7): the picture leaves the
     * engine through the rotate/scale output at 1:1 into the current frame
     * and references are read from those linear frames. With bit 7 clear the
     * engine wrote the reconstruction somewhere unmapped after ~5 macroblocks
     * (IOMMU L2 fault of VE_DEC0 at address 0, A7Z 2026-12-14, as MPEG-2 did
     * before VE 22.0.0.18).
     */
    const uint32_t chromaLen = desc->Pitch * rows / 4u;
    Wr(io, SUNXI_VE_MODE, Mpeg4Mode(quirks, width));
    Wr(io, SUNXI_VE_BUF_CTRL, Rd(io, SUNXI_VE_BUF_CTRL) & ~SUNXI_VE_BUF_CTRL_MASK);
    Wr(io, SUNXI_VE_PRIMARY_OUT_FMT, (Rd(io, SUNXI_VE_PRIMARY_OUT_FMT) & ~(SUNXI_VE_PRIMARY_OUT_FMT_MASK | 7u)) |
                                         SUNXI_VE_PRIMARY_OUT_FMT_NV12 | SUNXI_VE_SECONDARY_OUT_FMT_NV12);
    Wr(io, SUNXI_VE_PRIMARY_CHROMA_LEN, chromaLen);
    Wr(io, SUNXI_VE_PRIMARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));
    Wr(io, SUNXI_VE_SECONDARY_OUT, SUNXI_VE_SECONDARY_OUT_EXT | SUNXI_VE_SECONDARY_OUT_BIT29 | (chromaLen & 0x0FFFFFFFu));
    Wr(io, SUNXI_VE_SECONDARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));

    /* ---- matrices, by zigzag position (m4hal:609-627) ---- */
    if (p->QuantType) {
        for (uint32_t i = 0u; i < 64u; ++i) Wr(io, SUNXI_VE_MPEG_IQ_INPUT, SUNXI_VE_MPEG_IQ_INTRA | (i << 8) | p->IntraMatrix[i]);
        for (uint32_t i = 0u; i < 64u; ++i) Wr(io, SUNXI_VE_MPEG_IQ_INPUT, (i << 8) | p->NonIntraMatrix[i]);
    }

    /* ---- VOP header (m4hal:245-279) ---- */
    uint32_t hdr = ((uint32_t)p->FcodeBackward & 7u) | (((uint32_t)p->FcodeForward & 7u) << 3) |
                   Flag(p->AlternateVerticalScan, SUNXI_VE_MPEG4_HDR_ALT_VSCAN) |
                   Flag(p->TopFieldFirst, SUNXI_VE_MPEG4_HDR_TOP_FIELD_FIRST) |
                   (((uint32_t)p->IntraDcVlcThr & 7u) << 8) | Flag(p->H263Umv, SUNXI_VE_MPEG4_HDR_H263_UMV) |
                   Flag(p->H263AdvancedIntra, SUNXI_VE_MPEG4_HDR_H263_ADV_INTRA) |
                   Flag(p->H263ModifiedQuant, SUNXI_VE_MPEG4_HDR_H263_MOD_QUANT) |
                   Flag(p->H263Pmv, SUNXI_VE_MPEG4_HDR_H263_PMV) | Flag(p->H263Escape, SUNXI_VE_MPEG4_HDR_H263_ESCAPE) |
                   Flag(p->RoundingType, SUNXI_VE_MPEG4_HDR_ROUNDING) | (((uint32_t)p->VopCodingType & 3u) << 18) |
                   (((uint32_t)p->WarpingPoints & 3u) << 20) |
                   Flag(p->ResyncMarkerDisable, SUNXI_VE_MPEG4_HDR_RESYNC_DISABLE) |
                   Flag(p->QuarterSample, SUNXI_VE_MPEG4_HDR_QUARTER_SAMPLE) |
                   Flag(p->QuantType, SUNXI_VE_MPEG4_HDR_QUANT_MPEG) | (((uint32_t)p->WarpingAccuracy & 3u) << 25) |
                   Flag(p->Interlaced, SUNXI_VE_MPEG4_HDR_INTERLACED) |
                   Flag(p->SorensonEscape, SUNXI_VE_MPEG4_HDR_SORENSON_ESC) |
                   Flag(p->ShortVideoHeader, SUNXI_VE_MPEG4_HDR_SHORT_HEADER);
    if (p->VopCodingType == SUNXI_VE_MPEG4_VOP_B) hdr |= ((uint32_t)p->ColocatedVopType & 3u) << 28;
    Wr(io, SUNXI_VE_MPEG4_VOP_HDR, hdr);

    /* ---- sizes (m4hal:171-200), first macroblock, quantiser (m4hal:697-730) ---- */
    const uint32_t stored = ((uint32_t)p->WidthInMbs + 1u) & ~1u;
    Wr(io, SUNXI_VE_MPEG4_FSIZE, ((uint32_t)p->HeightInMbs & 0xFFu) | (((uint32_t)p->WidthInMbs & 0xFFu) << 8) |
                                     ((stored & 0xFFu) << 16));
    Wr(io, SUNXI_VE_MPEG4_PICSIZE, ((uint32_t)p->BoundaryHeight & 0xFFFu) | (((uint32_t)p->BoundaryWidth & 0xFFFu) << 16));
    const uint32_t mbx = desc->FirstMb % p->WidthInMbs;
    const uint32_t mby = desc->FirstMb / p->WidthInMbs;
    Wr(io, SUNXI_VE_MPEG_MB_ADDR, (mby & 0xFFu) | ((mbx & 0xFFu) << 8));
    Wr(io, SUNXI_VE_MPEG4_QC_INPUT, (uint32_t)desc->Quantizer & 0x3Fu);

    /* ---- control: interrupts, not-coded flags of P-VOPs, QP/AC/DC out, qpel modes, MC cache (m4hal:301-397) ---- */
    /*
     * (no reconstruction write, rotate/scale output on: see the output setup above.) Bit 19, the
     * vendor's field-MV half-pel chroma mode, stays clear: with it the chroma of field-predicted
     * macroblocks was off by up to 126 against 14496-2 / libavcodec (A7Z 2026-12-14).
     */
    const SUNXI_VE_MPEG12_FRAME *cur = &p->Frames[SUNXI_VE_MPEG4_CUR];
    uint32_t ctrl = SUNXI_VE_MPEG_CTRL_IRQ_MASK | SUNXI_VE_JPEG_CTRL_NO_WRITEBACK | SUNXI_VE_JPEG_CTRL_ROTATE_OUT |
                    SUNXI_VE_MPEG4_CTRL_QP_AC_DC_OUT | QpelModes(p) |
                    SUNXI_VE_MPEG_CTRL_MC_CACHE;
    if (p->VopCodingType == SUNXI_VE_MPEG4_VOP_P) ctrl |= SUNXI_VE_MPEG4_CTRL_NCF_OUT;
    Wr(io, SUNXI_VE_JPEG_OUT_LUMA, (uint32_t)cur->LumaPhys);
    Wr(io, SUNXI_VE_JPEG_OUT_CHROMA, (uint32_t)cur->ChromaPhys);
    Wr(io, SUNXI_VE_JPEG_SCALE, 0u);
    Wr(io, SUNXI_VE_MPEG_CTRL, ctrl);
    Wr(io, SUNXI_VE_MPEG_TRIGGER, SUNXI_VE_MPEG_TRIG_MPEG4);    /* format only, no start (m4hal:567-569) */

    /* ---- frames; a missing reference is the current frame ---- */
    const SUNXI_VE_MPEG12_FRAME *fwd = p->Frames[SUNXI_VE_MPEG4_FWD].LumaPhys ? &p->Frames[SUNXI_VE_MPEG4_FWD] : cur;
    const SUNXI_VE_MPEG12_FRAME *bwd = p->Frames[SUNXI_VE_MPEG4_BWD].LumaPhys ? &p->Frames[SUNXI_VE_MPEG4_BWD] : cur;
    Wr(io, SUNXI_VE_MPEG_REC_LUMA, (uint32_t)cur->LumaPhys);
    Wr(io, SUNXI_VE_MPEG_REC_CHROMA, (uint32_t)cur->ChromaPhys);
    Wr(io, SUNXI_VE_MPEG_FWD_LUMA, (uint32_t)fwd->LumaPhys);
    Wr(io, SUNXI_VE_MPEG_FWD_CHROMA, (uint32_t)fwd->ChromaPhys);
    Wr(io, SUNXI_VE_MPEG_BWD_LUMA, (uint32_t)bwd->LumaPhys);
    Wr(io, SUNXI_VE_MPEG_BWD_CHROMA, (uint32_t)bwd->ChromaPhys);

    /* ---- per-stream buffers (m4hal:203-228) ---- */
    Wr(io, SUNXI_VE_MPEG4_MBH_ADDR, (uint32_t)p->MbInfoPhys & 0x7FFFFC00u);
    Wr(io, SUNXI_VE_MPEG4_DCAC_ADDR, (uint32_t)p->DcAcPhys & 0x7FFFFC00u);
    Wr(io, SUNXI_VE_MPEG4_NCF_ADDR, (uint32_t)p->NotCodedPhys & 0x7FFFFC00u);

    /* ---- sprites (S) and direct-mode distances (B) (m4hal:576-606), else cleared ---- */
    if (p->VopCodingType == SUNXI_VE_MPEG4_VOP_S) WriteSprite(io, p);
    const bool b = p->VopCodingType == SUNXI_VE_MPEG4_VOP_B;
    Wr(io, SUNXI_VE_MPEG4_TRB_TRD_FRAME, b ? (((uint32_t)p->Trb << 16) | p->Trd) : 0u);
    Wr(io, SUNXI_VE_MPEG4_TRB_TRD_FIELD,
       (b && p->Interlaced) ? (((uint32_t)p->TrbField << 8) | p->TrdField) : 0u);

    /* ---- bitstream and go (m4hal:640-678): status, counters, VLD from StartBit, GOB-level start ---- */
    const uint32_t bs = (uint32_t)desc->BitstreamPhys;
    const uint32_t bits = desc->BitstreamBytes * 8u - desc->StartBit;
    Wr(io, SUNXI_VE_MPEG_STATUS, 0xFFFFFFFFu);
    Wr(io, SUNXI_VE_MPEG_CRT_MB, 0u);
    Wr(io, SUNXI_VE_MPEG_ERROR, 0u);
    Wr(io, SUNXI_VE_MPEG_VLD_OFFSET, desc->StartBit);
    Wr(io, SUNXI_VE_MPEG_VLD_LEN, (bits + 31u) & ~31u);
    Wr(io, SUNXI_VE_MPEG_VLD_END,
       bs + desc->BitstreamBytes - ((quirks & SUNXI_VE_QUIRK_VLD_END_LAST_BYTE) ? 1u : 0u));
    Wr(io, SUNXI_VE_MPEG_VLD_ADDR, SunxiVeHwMpegVldAddr(bs));
    Wr(io, SUNXI_VE_MPEG_TRIGGER, SUNXI_VE_MPEG_TRIG_MB_BOUNDARY | SUNXI_VE_MPEG_TRIG_MPEG4 |
                                      (((uint32_t)desc->MbCount & 0x7FFFu) << 8) | SUNXI_VE_MPEG_TRIG_GOB_VLD);
    return true;
}

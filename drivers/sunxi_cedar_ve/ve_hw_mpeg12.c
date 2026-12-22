/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw.h"

/*
 * MPEG-1 / MPEG-2 picture decoding on the MPEG engine of the A733 video
 * engine (ve_hw.h, section "MPEG-1 / MPEG-2"). The sequence is Cedrus'
 * cedrus_mpeg2_setup() / _trigger() (cedrus_mpeg2.c:51-191), the field
 * picture rules (sizes halved, top_field_first per field, the current
 * frame standing in for a missing reference) and the MPEG-1 constants are
 * from Allwinner's LGPL HAL mpeg2Hal.c and libvdpau-sunxi mpeg12.c. Register
 * facts only, restated in our own code.
 */

#define VE_MAX_BITSTREAM    (32u * 1024u * 1024u)
#define VE_ADDR_LIMIT       0x100000000ULL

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
    return (addr & (SUNXI_VE_MPEG_ADDR_ALIGN - 1u)) == 0u;
}

static uint32_t MpegMode(uint32_t quirks, uint32_t picWidth)
{
    uint32_t mode = SUNXI_VE_MODE_ENGINE_MPEG | SUNXI_VE_MODE_DDR_BW_128 | SUNXI_VE_MODE_REC_WR_2MB;
    if (picWidth > 2048u) mode |= SUNXI_VE_MODE_WIDTH_OVER_2048;
    if (picWidth > 4095u) mode |= SUNXI_VE_MODE_WIDTH_4096;
    if (quirks & SUNXI_VE_QUIRK_MODE_BIT10) mode |= SUNXI_VE_MODE_BIT10;
    return mode;
}

static bool FCodeOk(uint8_t f, bool mpeg1)
{
    /* MPEG-2: 1..9, 15 = not used (6.3.10); MPEG-1: forward/backward_f_code 1..7 */
    return mpeg1 ? (f >= 1u && f <= 7u) : ((f >= 1u && f <= 9u) || f == 15u);
}

SUNXI_VE_SLICE_CHECK SunxiVeHwMpeg12CheckPicture(const SUNXI_VE_MPEG12_DESC *desc)
{
    if (!desc) return SunxiVeSliceBadArgument;
    const SUNXI_VE_MPEG12_PARAMS *p = &desc->Mpeg;
    const bool mpeg1 = p->Mpeg1 != 0u;

    if (p->WidthInMbs == 0u || p->WidthInMbs > SUNXI_VE_MPEG_MAX_MBS || p->HeightInMbs == 0u ||
        p->HeightInMbs > SUNXI_VE_MPEG_MAX_MBS) {
        return SunxiVeSliceUnsupported;
    }
    if (p->PictureCodingType < SUNXI_VE_MPEG_PIC_I || p->PictureCodingType > SUNXI_VE_MPEG_PIC_B) {
        return SunxiVeSliceUnsupported;     /* MPEG-1 D pictures (4) */
    }
    if (p->PictureStructure < SUNXI_VE_MPEG_TOP_FIELD || p->PictureStructure > SUNXI_VE_MPEG_FRAME) {
        return SunxiVeSliceBadValue;
    }
    const bool field = p->PictureStructure != SUNXI_VE_MPEG_FRAME;
    if (mpeg1 && field) return SunxiVeSliceBadValue;
    if (field && (p->HeightInMbs & 1u)) return SunxiVeSliceBadValue;
    if (!field && p->SecondField) return SunxiVeSliceBadValue;
    for (uint32_t s = 0u; s < 2u; ++s) {
        for (uint32_t t = 0u; t < 2u; ++t) {
            if (!FCodeOk(p->FCode[s][t], mpeg1)) return SunxiVeSliceBadValue;
        }
    }
    if (p->IntraDcPrecision > 3u || (mpeg1 && p->IntraDcPrecision != 0u)) return SunxiVeSliceBadValue;
    if (!mpeg1 && (p->FullPelForward || p->FullPelBackward)) return SunxiVeSliceBadValue;
    for (uint32_t i = 0u; i < 64u; ++i) {
        if (p->IntraMatrix[i] == 0u || p->NonIntraMatrix[i] == 0u) return SunxiVeSliceBadValue;
    }

    if (desc->BitstreamPhys == 0ULL || desc->BitstreamBytes < 4u || desc->BitstreamBytes > VE_MAX_BITSTREAM) {
        return SunxiVeSliceBadArgument;
    }
    if ((desc->BitstreamPhys & 0xFULL) != 0ULL) return SunxiVeSliceBadAlignment;
    if (!Below4G(desc->BitstreamPhys, (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL)) {
        return SunxiVeSliceAddressAbove4G;
    }
    const uint32_t width = (uint32_t)p->WidthInMbs * 16u;
    if ((desc->Pitch & 15u) != 0u || desc->Pitch < width || desc->Pitch > 0xFFF0u) return SunxiVeSliceBadValue;

    for (uint32_t i = 0u; i < SUNXI_VE_MPEG_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0ULL) {
            if (i == SUNXI_VE_MPEG_CUR) return SunxiVeSliceBadFrame;
            continue;
        }
        if (f->ChromaPhys == 0ULL) return SunxiVeSliceBadFrame;
        if (!Aligned(f->LumaPhys) || !Aligned(f->ChromaPhys)) return SunxiVeSliceBadAlignment;
        if (i == SUNXI_VE_MPEG_CUR && ((f->LumaPhys | f->ChromaPhys) & (SUNXI_VE_MPEG_OUT_ALIGN - 1u)) != 0u) {
            return SunxiVeSliceBadAlignment;
        }
        if (!Below4G(f->LumaPhys, 1u) || !Below4G(f->ChromaPhys, 1u)) return SunxiVeSliceAddressAbove4G;
    }
    /* Predicted pictures need their references (a P picture's forward one, a B picture's both). */
    if (p->PictureCodingType != SUNXI_VE_MPEG_PIC_I && p->Frames[SUNXI_VE_MPEG_FWD].LumaPhys == 0ULL &&
        !(field && p->SecondField && p->PictureCodingType == SUNXI_VE_MPEG_PIC_P)) {
        return SunxiVeSliceBadFrame;
    }
    if (p->PictureCodingType == SUNXI_VE_MPEG_PIC_B && p->Frames[SUNXI_VE_MPEG_BWD].LumaPhys == 0ULL) {
        return SunxiVeSliceBadFrame;
    }
    return SunxiVeSliceOk;
}

bool SunxiVeHwMpeg12PictureFits(const SUNXI_VE_MPEG12_DESC *desc, const SUNXI_VE_MPEG12_EXTENTS *ext)
{
    if (!desc || !ext) return false;
    const SUNXI_VE_MPEG12_PARAMS *p = &desc->Mpeg;
    if (ext->Bitstream < (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL) return false;
    const uint64_t luma = (uint64_t)desc->Pitch * p->HeightInMbs * 16u;
    for (uint32_t i = 0u; i < SUNXI_VE_MPEG_FRAMES; ++i) {
        if (p->Frames[i].LumaPhys == 0ULL) continue;
        if (ext->Frames[i].Luma < luma || ext->Frames[i].Chroma < luma / 2u) return false;
    }
    return true;
}

static uint32_t Flag(uint8_t v, uint32_t bit)
{
    return v ? bit : 0u;
}

bool SunxiVeHwMpeg12StartPicture(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_MPEG12_DESC *desc)
{
    if (!io || !io->Read32 || !io->Write32 || !desc) return false;
    const SUNXI_VE_MPEG12_PARAMS *p = &desc->Mpeg;
    const bool field = p->PictureStructure != SUNXI_VE_MPEG_FRAME;
    const uint32_t width = (uint32_t)p->WidthInMbs * 16u;
    const uint32_t rows = (uint32_t)p->HeightInMbs * 16u;

    /* ---- engine and output, untiled NV12 (cedrus_hw.c:34-110, mpeg2:67) ---- */
    Wr(io, SUNXI_VE_MODE, MpegMode(quirks, width));
    Wr(io, SUNXI_VE_BUF_CTRL, Rd(io, SUNXI_VE_BUF_CTRL) & ~SUNXI_VE_BUF_CTRL_MASK);
    /*
     * The A733 way (x2 libawmpeg2 Mpeg2SetPictureInfo / Mpeg2SetRotateScaleBuf):
     * the reconstruction is not written (CTRL bit 7); the picture leaves the
     * engine through the rotate/scale ("secondary") output at 1:1 into the
     * current frame (MPEG+0xCC/0xD0, as the vendor falls back to the frame
     * buffer when nothing is scaled), and references are read from those
     * linear frames (FWD/BWD). With bit 7 clear the engine wrote the
     * reconstruction somewhere unmapped after ~5 macroblocks (IOMMU L2
     * fault, A7Z VE 22.0.0.18); with bit 7 set and no secondary output the
     * pictures completed but never reached the texture (VE 22.0.0.17).
     */
    const uint32_t chromaLen = desc->Pitch * rows / 4u;
    Wr(io, SUNXI_VE_PRIMARY_OUT_FMT, (Rd(io, SUNXI_VE_PRIMARY_OUT_FMT) & ~(SUNXI_VE_PRIMARY_OUT_FMT_MASK | 7u)) |
                                         SUNXI_VE_PRIMARY_OUT_FMT_NV12 | SUNXI_VE_SECONDARY_OUT_FMT_NV12);
    Wr(io, SUNXI_VE_PRIMARY_CHROMA_LEN, chromaLen);
    Wr(io, SUNXI_VE_PRIMARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));
    Wr(io, SUNXI_VE_SECONDARY_OUT, SUNXI_VE_SECONDARY_OUT_EXT | SUNXI_VE_SECONDARY_OUT_BIT29 | (chromaLen & 0x0FFFFFFFu));
    Wr(io, SUNXI_VE_SECONDARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));

    /* ---- quantiser matrices, zigzag index (mpeg2:71-87, hal:22-40) ---- */
    for (uint32_t i = 0u; i < 64u; ++i) Wr(io, SUNXI_VE_MPEG_IQ_INPUT, SUNXI_VE_MPEG_IQ_INTRA | (i << 8) | p->IntraMatrix[i]);
    for (uint32_t i = 0u; i < 64u; ++i) Wr(io, SUNXI_VE_MPEG_IQ_INPUT, (i << 8) | p->NonIntraMatrix[i]);

    /* ---- picture header (mpeg2:89-107; MPEG-1: hal:165-181, vdpau:110-111) ---- */
    uint32_t hdr = ((uint32_t)p->PictureCodingType & 7u) << 28;
    for (uint32_t s = 0u; s < 2u; ++s) {
        for (uint32_t t = 0u; t < 2u; ++t) hdr |= ((uint32_t)p->FCode[s][t] & 0xFu) << (24u - 4u * t - 8u * s);
    }
    if (p->Mpeg1) {
        /* frame picture, frame prediction / DCT, the "regardless" top_field_first bit; full-pel vectors */
        hdr |= (3u << 8) | SUNXI_VE_MPEG_HDR_TOP_FIELD_FIRST | SUNXI_VE_MPEG_HDR_FRAME_PRED_DCT |
               Flag(p->FullPelForward, SUNXI_VE_MPEG_HDR_FULL_PEL_FORWARD) |
               Flag(p->FullPelBackward, SUNXI_VE_MPEG_HDR_FULL_PEL_BACKWARD);
    } else {
        /* A field picture: top_field_first says whether the top field is the frame's first (hal:190-201). */
        const uint8_t tff = !field ? p->TopFieldFirst
                                   : (uint8_t)((p->PictureStructure == SUNXI_VE_MPEG_TOP_FIELD) ? !p->SecondField
                                                                                               : p->SecondField);
        hdr |= (((uint32_t)p->IntraDcPrecision & 3u) << 10) | (((uint32_t)p->PictureStructure & 3u) << 8) |
               Flag(tff, SUNXI_VE_MPEG_HDR_TOP_FIELD_FIRST) |
               Flag(p->FramePredFrameDct, SUNXI_VE_MPEG_HDR_FRAME_PRED_DCT) |
               Flag(p->ConcealmentMotionVectors, SUNXI_VE_MPEG_HDR_CONCEALMENT_MV) |
               Flag(p->QScaleType, SUNXI_VE_MPEG_HDR_Q_SCALE_TYPE) |
               Flag(p->IntraVlcFormat, SUNXI_VE_MPEG_HDR_INTRA_VLC) |
               Flag(p->AlternateScan, SUNXI_VE_MPEG_HDR_ALTERNATE_SCAN);
    }
    Wr(io, SUNXI_VE_MPEG_PIC_HDR, hdr);

    /* ---- sizes: of the field for field pictures (mpeg2:109-119, hal:109-133) ---- */
    const uint32_t mbRows = field ? p->HeightInMbs / 2u : p->HeightInMbs;
    Wr(io, SUNXI_VE_MPEG_CODED_SIZE, (((uint32_t)p->WidthInMbs & 0xFFu) << 8) | (mbRows & 0xFFu));
    Wr(io, SUNXI_VE_MPEG_BOUND_SIZE, ((width & 0xFFFu) << 16) | ((mbRows * 16u) & 0xFFFu));

    /* ---- frames (mpeg2:121-137); a missing reference is the current frame (hal:300-367) ---- */
    const SUNXI_VE_MPEG12_FRAME *cur = &p->Frames[SUNXI_VE_MPEG_CUR];
    const SUNXI_VE_MPEG12_FRAME *fwd = p->Frames[SUNXI_VE_MPEG_FWD].LumaPhys ? &p->Frames[SUNXI_VE_MPEG_FWD] : cur;
    const SUNXI_VE_MPEG12_FRAME *bwd = p->Frames[SUNXI_VE_MPEG_BWD].LumaPhys ? &p->Frames[SUNXI_VE_MPEG_BWD] : cur;
    Wr(io, SUNXI_VE_MPEG_FWD_LUMA, (uint32_t)fwd->LumaPhys);
    Wr(io, SUNXI_VE_MPEG_FWD_CHROMA, (uint32_t)fwd->ChromaPhys);
    Wr(io, SUNXI_VE_MPEG_BWD_LUMA, (uint32_t)bwd->LumaPhys);
    Wr(io, SUNXI_VE_MPEG_BWD_CHROMA, (uint32_t)bwd->ChromaPhys);
    Wr(io, SUNXI_VE_MPEG_REC_LUMA, (uint32_t)cur->LumaPhys);
    Wr(io, SUNXI_VE_MPEG_REC_CHROMA, (uint32_t)cur->ChromaPhys);

    /* ---- bitstream (mpeg2:139-158): the whole picture from bit 0 ---- */
    const uint32_t bs = (uint32_t)desc->BitstreamPhys;
    Wr(io, SUNXI_VE_MPEG_VLD_OFFSET, 0u);
    Wr(io, SUNXI_VE_MPEG_VLD_LEN, desc->BitstreamBytes * 8u);
    Wr(io, SUNXI_VE_MPEG_VLD_ADDR, SunxiVeHwMpegVldAddr(bs));
    Wr(io, SUNXI_VE_MPEG_VLD_END, bs + desc->BitstreamBytes - ((quirks & SUNXI_VE_QUIRK_VLD_END_LAST_BYTE) ? 1u : 0u));

    /* ---- start at macroblock 0, counters cleared (mpeg2:160-168) ---- */
    Wr(io, SUNXI_VE_MPEG_MB_ADDR, 0u);
    Wr(io, SUNXI_VE_MPEG_ERROR, 0u);
    Wr(io, SUNXI_VE_MPEG_CRT_MB, 0u);

    /* ---- interrupts and go (mpeg2:170-190) ---- */
    Wr(io, SUNXI_VE_MPEG_STATUS, SUNXI_VE_MPEG_STAT_INT_MASK);
    /* ---- the picture out through the rotate/scale output at 1:1 into the current frame (see above) ---- */
    Wr(io, SUNXI_VE_JPEG_OUT_LUMA, (uint32_t)cur->LumaPhys);
    Wr(io, SUNXI_VE_JPEG_OUT_CHROMA, (uint32_t)cur->ChromaPhys);
    Wr(io, SUNXI_VE_JPEG_SCALE, 0u);

    /* CTRL as the vendor's (0x80000180 + interrupts): no reconstruction, rotate/scale output on, MC cache. */
    Wr(io, SUNXI_VE_MPEG_CTRL, SUNXI_VE_MPEG_CTRL_IRQ_MASK | SUNXI_VE_JPEG_CTRL_NO_WRITEBACK |
                                   SUNXI_VE_JPEG_CTRL_ROTATE_OUT | SUNXI_VE_MPEG_CTRL_MC_CACHE);
    Wr(io, SUNXI_VE_MPEG_TRIGGER,
       SUNXI_VE_MPEG_TRIG_MB_BOUNDARY | (p->Mpeg1 ? SUNXI_VE_MPEG_TRIG_MPEG1 : SUNXI_VE_MPEG_TRIG_MPEG2) |
           SUNXI_VE_MPEG_TRIG_HW_VLD);
    return true;
}

/* cedrus_mpeg2_irq_status / _disable / _clear (mpeg2:16-49). */
uint32_t SunxiVeHwMpeg12AckIrq(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    const uint32_t hit = Rd(io, SUNXI_VE_MPEG_STATUS) & SUNXI_VE_MPEG_STAT_INT_MASK;
    if (hit == 0u) return 0u;
    Wr(io, SUNXI_VE_MPEG_CTRL, Rd(io, SUNXI_VE_MPEG_CTRL) & ~SUNXI_VE_MPEG_CTRL_IRQ_MASK);
    Wr(io, SUNXI_VE_MPEG_STATUS, SUNXI_VE_MPEG_STAT_INT_MASK);
    return hit;
}

uint32_t SunxiVeHwMpeg12DecodedMbs(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return Rd(io, SUNXI_VE_MPEG_CRT_MB);
}

void SunxiVeHwMpeg12Quiesce(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;
    Wr(io, SUNXI_VE_MODE, (Rd(io, SUNXI_VE_MODE) & ~SUNXI_VE_MODE_ENGINE_MASK) | SUNXI_VE_MODE_ENGINE_MPEG);
    Wr(io, SUNXI_VE_MPEG_CTRL, Rd(io, SUNXI_VE_MPEG_CTRL) & ~SUNXI_VE_MPEG_CTRL_IRQ_MASK);
    Wr(io, SUNXI_VE_MPEG_STATUS, SUNXI_VE_MPEG_STAT_INT_MASK);
}

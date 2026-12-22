/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw.h"

/*
 * Baseline JPEG / MJPEG picture decoding on the MPEG engine of the A733 video
 * engine (ve_hw.h, section "Baseline JPEG"). The sequence is the vendor's
 * InitJpegHw() / JpegHwDec() (mjhal:383-462) with the A733's linear-output
 * setup (notes §2.2 "linear" mode, §6); register names from Cedrus. Register
 * facts only, restated in our own code.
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

static bool Below4G(uint64_t addr, uint64_t bytes)
{
    return addr < VE_ADDR_LIMIT && bytes <= VE_ADDR_LIMIT - addr;
}

uint32_t SunxiVeHwJpegMcuWidth(uint32_t format)
{
    switch (format) {
    case SUNXI_VE_JPEG_420:
    case SUNXI_VE_JPEG_422: return 16u;
    case SUNXI_VE_JPEG_411: return 32u;
    case SUNXI_VE_JPEG_444:
    case SUNXI_VE_JPEG_422T:
    case SUNXI_VE_JPEG_400: return 8u;
    default: return 0u;
    }
}

uint32_t SunxiVeHwJpegMcuHeight(uint32_t format)
{
    switch (format) {
    case SUNXI_VE_JPEG_420:
    case SUNXI_VE_JPEG_422T: return 16u;
    case SUNXI_VE_JPEG_411:
    case SUNXI_VE_JPEG_422:
    case SUNXI_VE_JPEG_444:
    case SUNXI_VE_JPEG_400: return 8u;
    default: return 0u;
    }
}

SUNXI_VE_SLICE_CHECK SunxiVeHwJpegCheckPicture(const SUNXI_VE_JPEG_DESC *desc)
{
    if (!desc) return SunxiVeSliceBadArgument;
    const SUNXI_VE_JPEG_PARAMS *p = &desc->Jpeg;
    const uint32_t mw = SunxiVeHwJpegMcuWidth(p->Format);
    const uint32_t mh = SunxiVeHwJpegMcuHeight(p->Format);
    if (mw == 0u) return SunxiVeSliceUnsupported;
    if (p->Grey > 1u) return SunxiVeSliceBadValue;
    if (p->McuColumns == 0u || p->McuColumns > SUNXI_VE_JPEG_MAX_MCUS || p->McuRows == 0u ||
        p->McuRows > SUNXI_VE_JPEG_MAX_MCUS) {
        return SunxiVeSliceUnsupported;
    }
    const uint64_t width = (uint64_t)p->McuColumns * mw;
    const uint64_t rows = (uint64_t)p->McuRows * mh;
    if (width > 16384u || rows > 16384u) return SunxiVeSliceUnsupported;     /* TRM limit (notes §8.4) */
    for (uint32_t i = 0u; i < 64u; ++i) {
        if (p->QuantLuma[i] == 0u || p->QuantChroma[i] == 0u) return SunxiVeSliceBadValue;
    }

    if (desc->BitstreamPhys == 0ULL || desc->BitstreamBytes < 2u || desc->BitstreamBytes > VE_MAX_BITSTREAM) {
        return SunxiVeSliceBadArgument;
    }
    if (desc->DataOffset >= desc->BitstreamBytes) return SunxiVeSliceBadValue;
    if ((desc->BitstreamPhys & 0xFULL) != 0ULL) return SunxiVeSliceBadAlignment;
    if (!Below4G(desc->BitstreamPhys, (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL)) {
        return SunxiVeSliceAddressAbove4G;
    }
    if ((desc->Pitch & 15u) != 0u || desc->Pitch < width || desc->Pitch > 0xFFF0u) return SunxiVeSliceBadValue;

    const SUNXI_VE_MPEG12_FRAME *o = &p->Output;
    if (o->LumaPhys == 0ULL || o->ChromaPhys == 0ULL) return SunxiVeSliceBadFrame;
    if ((o->LumaPhys & (SUNXI_VE_JPEG_ADDR_ALIGN - 1u)) != 0u || (o->ChromaPhys & (SUNXI_VE_JPEG_ADDR_ALIGN - 1u)) != 0u) {
        return SunxiVeSliceBadAlignment;
    }
    if (!Below4G(o->LumaPhys, 1u) || !Below4G(o->ChromaPhys, 1u)) return SunxiVeSliceAddressAbove4G;
    return SunxiVeSliceOk;
}

bool SunxiVeHwJpegPictureFits(const SUNXI_VE_JPEG_DESC *desc, const SUNXI_VE_JPEG_EXTENTS *ext)
{
    if (!desc || !ext) return false;
    const SUNXI_VE_JPEG_PARAMS *p = &desc->Jpeg;
    if (ext->Bitstream < (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL) return false;
    const uint64_t luma = (uint64_t)desc->Pitch * p->McuRows * SunxiVeHwJpegMcuHeight(p->Format);
    return ext->Luma >= luma && ext->Chroma >= luma / 2u;
}

bool SunxiVeHwJpegStartPicture(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_JPEG_DESC *desc)
{
    if (!io || !io->Read32 || !io->Write32 || !desc) return false;
    const SUNXI_VE_JPEG_PARAMS *p = &desc->Jpeg;
    const uint32_t width = p->McuColumns * SunxiVeHwJpegMcuWidth(p->Format);
    const uint32_t rows = p->McuRows * SunxiVeHwJpegMcuHeight(p->Format);
    const uint32_t chromaLen = desc->Pitch * rows / 4u;    /* as the other paths program NV12 */

    /* ---- engine (the framework's VE_MODE for the MPEG engine, notes §1) ---- */
    uint32_t mode = SUNXI_VE_MODE_ENGINE_MPEG | SUNXI_VE_MODE_DDR_BW_128 | SUNXI_VE_MODE_REC_WR_2MB;
    if (width > 2048u) mode |= SUNXI_VE_MODE_WIDTH_OVER_2048;
    if (width > 4095u) mode |= SUNXI_VE_MODE_WIDTH_4096;
    if (quirks & SUNXI_VE_QUIRK_MODE_BIT10) mode |= SUNXI_VE_MODE_BIT10;
    Wr(io, SUNXI_VE_MODE, mode);

    /* ---- picture setup (mjhal:383-432, notes §2.1) ---- */
    Wr(io, SUNXI_VE_JPEG_RESTART, (uint32_t)p->RestartInterval | (p->Grey ? SUNXI_VE_JPEG_RESTART_GREY : 0u));
    const uint32_t trig = SUNXI_VE_MPEG_TRIG_JPEG | (((uint32_t)p->Format & 7u) << SUNXI_VE_MPEG_TRIG_CHROMA_SHIFT);
    Wr(io, SUNXI_VE_MPEG_TRIGGER, trig);        /* JPEG mode and format, no start */
    for (uint32_t i = 0u; i < 64u; ++i) Wr(io, SUNXI_VE_MPEG_IQ_INPUT, SUNXI_VE_MPEG_IQ_INTRA | (i << 8) | p->QuantLuma[i]);
    for (uint32_t i = 0u; i < 64u; ++i) Wr(io, SUNXI_VE_MPEG_IQ_INPUT, (i << 8) | p->QuantChroma[i]);
    Wr(io, SUNXI_VE_JPEG_OUT_LUMA, (uint32_t)p->Output.LumaPhys);
    Wr(io, SUNXI_VE_JPEG_OUT_CHROMA, (uint32_t)p->Output.ChromaPhys);
    Wr(io, SUNXI_VE_JPEG_MCU, ((p->McuRows - 1u) << 16) | ((p->McuColumns - 1u) & 0xFFFFu));
    Wr(io, SUNXI_VE_JPEG_SCALE, 0u);
    Wr(io, SUNXI_VE_JPEG_SRAM_OFFSET, 0u);
    for (uint32_t i = 0u; i < SUNXI_VE_JPEG_HUFFMAN_WORDS; ++i) Wr(io, SUNXI_VE_JPEG_SRAM_DATA, p->Huffman[i]);
    const uint32_t bs = (uint32_t)desc->BitstreamPhys;
    Wr(io, SUNXI_VE_MPEG_VLD_END,
       bs + desc->BitstreamBytes - ((quirks & SUNXI_VE_QUIRK_VLD_END_LAST_BYTE) ? 1u : 0u));

    /* ---- linear NV12 through the rotate/scale output (notes §2.2 writes 1-6) ---- */
    uint32_t ctrl = SUNXI_VE_JPEG_CTRL_NO_WRITEBACK | SUNXI_VE_JPEG_CTRL_ROTATE_OUT;
    if (p->Format == SUNXI_VE_JPEG_422 || p->Format == SUNXI_VE_JPEG_444) ctrl |= SUNXI_VE_JPEG_CTRL_FORCE_420;
    Wr(io, SUNXI_VE_MPEG_CTRL, ctrl);
    Wr(io, SUNXI_VE_PRIMARY_CHROMA_LEN, chromaLen);
    Wr(io, SUNXI_VE_PRIMARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));
    Wr(io, SUNXI_VE_PRIMARY_OUT_FMT, (Rd(io, SUNXI_VE_PRIMARY_OUT_FMT) & ~(SUNXI_VE_PRIMARY_OUT_FMT_MASK | 7u)) |
                                         SUNXI_VE_PRIMARY_OUT_FMT_NV12 | SUNXI_VE_SECONDARY_OUT_FMT_NV12);
    Wr(io, SUNXI_VE_SECONDARY_OUT, SUNXI_VE_SECONDARY_OUT_EXT | SUNXI_VE_SECONDARY_OUT_BIT29 | (chromaLen & 0x0FFFFFFFu));
    Wr(io, SUNXI_VE_SECONDARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));
    Wr(io, SUNXI_VE_MPEG_CTRL, ctrl | SUNXI_VE_JPEG_CTRL_IRQ_MASK);

    /* ---- bitstream and go (notes §2.2 writes 8-11) ---- */
    Wr(io, SUNXI_VE_MPEG_STATUS, 0xFFFFFFFFu);
    Wr(io, SUNXI_VE_MPEG_VLD_OFFSET, desc->DataOffset * 8u);
    Wr(io, SUNXI_VE_MPEG_VLD_LEN, desc->BitstreamBytes * 8u);
    Wr(io, SUNXI_VE_MPEG_VLD_ADDR, SunxiVeHwMpegVldAddr(bs));
    Wr(io, SUNXI_VE_MPEG_TRIGGER, trig | SUNXI_VE_MPEG_TRIG_HW_JPEG_VLD);
    return true;
}

uint32_t SunxiVeHwJpegAckIrq(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    const uint32_t st = Rd(io, SUNXI_VE_MPEG_STATUS);
    if ((st & SUNXI_VE_JPEG_STAT_ACK) == 0u) return 0u;
    Wr(io, SUNXI_VE_MPEG_CTRL, Rd(io, SUNXI_VE_MPEG_CTRL) & ~SUNXI_VE_JPEG_CTRL_IRQ_MASK);
    Wr(io, SUNXI_VE_MPEG_STATUS, SUNXI_VE_JPEG_STAT_ACK | SUNXI_VE_JPEG_STAT_RESTART_ERROR);
    uint32_t hit = st & (SUNXI_VE_MPEG_STAT_SUCCESS | SUNXI_VE_MPEG_STAT_ERROR | SUNXI_VE_MPEG_STAT_DATA_REQ);
    if (st & SUNXI_VE_JPEG_STAT_ROTATE_DONE) hit |= SUNXI_VE_MPEG_STAT_SUCCESS;
    if (st & SUNXI_VE_JPEG_STAT_RESTART_ERROR) hit |= SUNXI_VE_MPEG_STAT_ERROR;
    return hit;
}

void SunxiVeHwJpegQuiesce(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;
    Wr(io, SUNXI_VE_MODE, (Rd(io, SUNXI_VE_MODE) & ~SUNXI_VE_MODE_ENGINE_MASK) | SUNXI_VE_MODE_ENGINE_MPEG);
    Wr(io, SUNXI_VE_MPEG_CTRL, Rd(io, SUNXI_VE_MPEG_CTRL) & ~(SUNXI_VE_JPEG_CTRL_IRQ_MASK | SUNXI_VE_JPEG_CTRL_ROTATE_OUT));
    Wr(io, SUNXI_VE_MPEG_STATUS, SUNXI_VE_JPEG_STAT_ACK | SUNXI_VE_JPEG_STAT_RESTART_ERROR);
}

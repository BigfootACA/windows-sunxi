/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw_vp9.h"

/*
 * VP9 frame decoding on the H.265 block of the A733 video engine
 * (ve_hw_vp9.h). The register sequence is the vendor's VP9SetTopReg /
 * Vp9ConfigureFrameRegister / Vp9AsicRun on its plain (direct MMIO) path,
 * restated from out/ref/ve-notes/vp9-a733-programming.md §2 (register
 * facts only); the scale factors and tile offsets are libvpx's formulas
 * (vp9_scale.c, vp9_tile_common.c, BSD), written out here.
 */

#define VE_MAX_BITSTREAM    (32u * 1024u * 1024u)
#define VE_ADDR_LIMIT       0x100000000ULL
#define VE_DMA_POLLS        10001u

static uint32_t Rd(const SUNXI_VE_HW_IO *io, uint32_t off)
{
    return io->Read32(io->Context, off);
}

static void Wr(const SUNXI_VE_HW_IO *io, uint32_t off, uint32_t value)
{
    io->Write32(io->Context, off, value);
}

static uint32_t Field(uint32_t v, uint32_t hi, uint32_t lo)
{
    const uint32_t width = hi - lo + 1u;
    const uint32_t mask = width >= 32u ? 0xFFFFFFFFu : ((1u << width) - 1u);
    return (v & mask) << lo;
}

static uint32_t Flag(uint8_t v, uint32_t bit)
{
    return v ? bit : 0u;
}

static bool Below4G(uint64_t addr, uint64_t bytes)
{
    return addr < VE_ADDR_LIMIT && bytes <= VE_ADDR_LIMIT - addr;
}

static bool Aligned(uint64_t addr, uint32_t a)
{
    return (addr & (uint64_t)(a - 1u)) == 0u;
}

static uint32_t Addr(uint64_t a)
{
    return (uint32_t)(a >> 8);      /* (addr >> 10) << 2 for a 1 KiB aligned address */
}

uint32_t SunxiVeHwVp9ColMvBytes(uint32_t width, uint32_t height)
{
    const uint32_t c = ((width + 7u) / 8u + 15u) / 8u, r = ((height + 7u) / 8u + 15u) / 8u;
    return ((c * r * 640u + 1023u) & ~1023u) + 16u * 1024u;
}

uint32_t SunxiVeHwVp9TableBytes(uint32_t width, uint32_t height)
{
    return SUNXI_VE_VP9_TABLE_SEGMENT_IDS + ((width + 63u) / 64u) * ((height + 63u) / 64u) * 32u;
}

uint32_t SunxiVeHwVp9Rows(uint32_t height)
{
    return (height + 63u) & ~63u;
}

uint32_t SunxiVeHwVp9TileOffset(uint32_t idx, uint32_t mis, uint32_t log2)
{
    const uint32_t sbs = (mis + 7u) >> 3;
    const uint32_t offset = ((idx * sbs) >> log2) << 3;
    return offset < mis ? offset : mis;
}

void SunxiVeHwVp9TileColsRange(uint32_t width, uint32_t *minLog2, uint32_t *maxLog2)
{
    const uint32_t sb64Cols = (((width + 7u) / 8u) + 7u) >> 3;
    uint32_t lo = 0u, hi = 1u;
    while ((64u << lo) < sb64Cols) ++lo;            /* MAX_TILE_WIDTH_B64 */
    while ((sb64Cols >> hi) >= 4u) ++hi;            /* MIN_TILE_WIDTH_B64 */
    *minLog2 = lo;
    *maxLog2 = hi - 1u;
}

SUNXI_VE_SLICE_CHECK SunxiVeHwVp9CheckFrame(const SUNXI_VE_VP9_DESC *desc)
{
    if (!desc) return SunxiVeSliceBadArgument;
    const SUNXI_VE_VP9_PARAMS *p = &desc->Vp9;
    if (p->Width < 8u || p->Height < 8u || p->Width > SUNXI_VE_VP9_MAX_WIDTH || p->Height > SUNXI_VE_VP9_MAX_HEIGHT) {
        return SunxiVeSliceUnsupported;
    }
    if (p->InterpFilter > 4u || p->Sharpness > 7u || p->TxMode > 4u || p->ReferenceMode > 2u) return SunxiVeSliceBadValue;
    if (p->Lossless && p->TxMode != 0u) return SunxiVeSliceBadValue;   /* lossless: ONLY_4X4 */
    uint32_t minLog2, maxLog2;
    SunxiVeHwVp9TileColsRange(p->Width, &minLog2, &maxLog2);
    if (p->Log2TileCols < minLog2 || p->Log2TileCols > maxLog2 || p->Log2TileRows > 2u) return SunxiVeSliceBadValue;
    for (uint32_t s = 0u; s < 8u; ++s) {
        if (p->SegRefData[s] > 3u) return SunxiVeSliceBadValue;
        for (uint32_t r = 0u; r < 4u; ++r) {
            if (p->LoopFilterLevel[s][r][0] > 63u || p->LoopFilterLevel[s][r][1] > 63u) return SunxiVeSliceBadValue;
        }
        for (uint32_t c = 0u; c < 2u; ++c) {
            if (p->Dequant[c][s][0] == 0u || p->Dequant[c][s][1] == 0u) return SunxiVeSliceBadValue;
        }
    }
    if (p->Intra) {
        if (p->ReferenceMode != 0u || p->UsePrevFrameMvs) return SunxiVeSliceBadValue;
    } else {
        for (uint32_t i = 0u; i < 3u; ++i) {
            if (p->RefWidth[i] == 0u || p->RefHeight[i] == 0u || p->RefWidth[i] > SUNXI_VE_VP9_MAX_WIDTH ||
                p->RefHeight[i] > SUNXI_VE_VP9_MAX_HEIGHT) {
                return SunxiVeSliceBadValue;
            }
        }
    }

    if (desc->BitstreamPhys == 0ULL || desc->BitstreamBytes == 0u || desc->BitstreamBytes > VE_MAX_BITSTREAM ||
        desc->HeaderBytes >= desc->BitstreamBytes) {
        return SunxiVeSliceBadArgument;
    }
    if (!Aligned(desc->BitstreamPhys, SUNXI_VE_VP9_BITSTREAM_ALIGN)) return SunxiVeSliceBadAlignment;
    if (!Below4G(desc->BitstreamPhys, (uint64_t)desc->BitstreamBytes + SUNXI_VE_VP9_BITSTREAM_TAIL)) {
        return SunxiVeSliceAddressAbove4G;
    }
    if ((desc->Pitch & 15u) != 0u || desc->Pitch < ((p->Width + 15u) & ~15u) || desc->Pitch > 0xFFF0u ||
        SunxiVeHwVp9StrideAlignCode(p->Width, desc->Pitch) == 0xFFu) {
        return SunxiVeSliceBadValue;    /* the engine could not find reference rows at this pitch */
    }
    const uint64_t bufs[3] = { desc->TablePhys, desc->NeighbourPhys, desc->ColMvPhys };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (bufs[i] == 0ULL) return SunxiVeSliceBadArgument;
        if (!Aligned(bufs[i], SUNXI_VE_VP9_ADDR_ALIGN)) return SunxiVeSliceBadAlignment;
        if (!Below4G(bufs[i], 1u)) return SunxiVeSliceAddressAbove4G;
    }
    for (uint32_t i = 0u; i < SUNXI_VE_VP9_FRAMES; ++i) {
        const SUNXI_VE_VP9_FRAME *f = &p->Frames[i];
        const bool needed = i == SUNXI_VE_VP9_CUR || !p->Intra;
        if (f->LumaPhys == 0ULL || f->ChromaPhys == 0ULL) {
            if (needed) return SunxiVeSliceBadFrame;
            continue;
        }
        if (!Aligned(f->LumaPhys, SUNXI_VE_VP9_ADDR_ALIGN) || !Aligned(f->ChromaPhys, SUNXI_VE_VP9_ADDR_ALIGN)) {
            return SunxiVeSliceBadAlignment;
        }
        if (!Below4G(f->LumaPhys, 1u) || !Below4G(f->ChromaPhys, 1u)) return SunxiVeSliceAddressAbove4G;
    }
    return SunxiVeSliceOk;
}

bool SunxiVeHwVp9FrameFits(const SUNXI_VE_VP9_DESC *desc, const SUNXI_VE_VP9_EXTENTS *ext)
{
    if (!desc || !ext) return false;
    const SUNXI_VE_VP9_PARAMS *p = &desc->Vp9;
    if (ext->Bitstream < (uint64_t)desc->BitstreamBytes + SUNXI_VE_VP9_BITSTREAM_TAIL) return false;
    if (ext->Table < SunxiVeHwVp9TableBytes(p->Width, p->Height)) return false;
    if (ext->Neighbour < SUNXI_VE_VP9_NEIGHBOUR_BYTES) return false;
    if (ext->ColMv < SunxiVeHwVp9ColMvBytes(p->Width, p->Height)) return false;
    for (uint32_t i = 0u; i < SUNXI_VE_VP9_FRAMES; ++i) {
        if (p->Frames[i].LumaPhys == 0ULL) continue;
        /* a reference is read as large as its own size; the larger of the two bounds it */
        uint32_t h = p->Height;
        if (i != SUNXI_VE_VP9_CUR && !p->Intra && p->RefHeight[i - 1u] > h) h = p->RefHeight[i - 1u];
        const uint64_t luma = (uint64_t)desc->Pitch * SunxiVeHwVp9Rows(h);
        if (ext->Frames[i].Luma < luma || ext->Frames[i].Chroma < luma / 2u) return false;
    }
    return true;
}

/* x / y scale factors of a reference (libvpx vp9_setup_scale_factors_for_frame), invalid scales as 1.0. */
static void Scale(uint32_t refSize, uint32_t curSize, uint32_t *scaleFp, uint32_t *stepQ4)
{
    const bool valid = 2u * curSize >= refSize && curSize <= 16u * refSize;
    const uint32_t s = valid ? (uint32_t)(((uint64_t)refSize << 14) / curSize) : SUNXI_VE_VP9_SCALE_ONE;
    *scaleFp = s;
    *stepQ4 = (16u * s) >> 14;
}

static bool WaitBitstreamDma(const SUNXI_VE_HW_IO *io)
{
    for (uint32_t i = 0u; i < VE_DMA_POLLS; ++i) {
        if ((Rd(io, SUNXI_VE_HEVC_STATUS) & SUNXI_VE_VP9_STAT_BS_DMA_BUSY) == 0u) return true;
    }
    return false;
}

bool SunxiVeHwVp9StartFrame(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_VP9_DESC *desc)
{
    if (!io || !io->Read32 || !io->Write32 || !desc) return false;
    const SUNXI_VE_VP9_PARAMS *p = &desc->Vp9;
    const uint32_t rows = SunxiVeHwVp9Rows(p->Height);

    /* ---- engine, output: VETOP as VP9SetTopReg (§2.1) ---- */
    uint32_t mode = SUNXI_VE_MODE_ENGINE_HEVC | SUNXI_VE_MODE_DDR_BW_128 | SUNXI_VE_MODE_REC_WR_2MB;
    if (p->Width > 2048u) mode |= SUNXI_VE_MODE_WIDTH_OVER_2048;
    if (p->Width > 4095u) mode |= SUNXI_VE_MODE_WIDTH_4096;
    if (quirks & SUNXI_VE_QUIRK_MODE_BIT10) mode |= SUNXI_VE_MODE_BIT10;
    Wr(io, SUNXI_VE_MODE, mode);
    Wr(io, SUNXI_VE_BUF_CTRL, Rd(io, SUNXI_VE_BUF_CTRL) & ~SUNXI_VE_BUF_CTRL_MASK);
    Wr(io, SUNXI_VE_PRIMARY_CHROMA_LEN, desc->Pitch * rows / 4u);
    Wr(io, SUNXI_VE_PRIMARY_STRIDE, Field(desc->Pitch, 15u, 0u) | Field(desc->Pitch / 2u, 31u, 16u));   /* as the other paths */
    Wr(io, SUNXI_VE_PRIMARY_OUT_FMT, SUNXI_VE_PRIMARY_OUT_FMT_NV12);   /* full write, as the vendor */
    if ((quirks & SUNXI_VE_QUIRK_KEEP_SDROT) == 0u) {
        Wr(io, SUNXI_VE_HEVC_SDRT_CTRL, 0u);
        Wr(io, SUNXI_VE_HEVC_SDRT_LUMA, 0u);
        Wr(io, SUNXI_VE_HEVC_SDRT_CHROMA, 0u);
    }
    Wr(io, SUNXI_VE_HEVC_OFFSET_FIRST_OUT, 0u);     /* 8-bit: no 2-bit plane */
    Wr(io, SUNXI_VE_HEVC_10BIT_CONFIGURE, 0u);
    Wr(io, SUNXI_VE_HEVC_LOW_ADDR, 0u);

    /* ---- header syntax, size (§2.3) ---- */
    const bool tiles = ((1u << p->Log2TileCols) << p->Log2TileRows) > 1u;
    Wr(io, SUNXI_VE_VP9_HDR,
       Flag(tiles, SUNXI_VE_VP9_HDR_TILES) | Flag(!p->Intra, SUNXI_VE_VP9_HDR_INTER) |
       Field(8u, 4u, 2u) |                                  /* bit depth itself, 3 bits: 8 -> 0 */
       Flag(p->SignBias[0], 1u << 5) | Flag(p->SignBias[1], 1u << 6) | Flag(p->SignBias[2], 1u << 7) |
       Flag(p->AllowHighPrecisionMv, SUNXI_VE_VP9_HDR_HP_MV) | Field(p->InterpFilter, 11u, 9u) |
       Flag(p->LoopFilter, SUNXI_VE_VP9_HDR_LOOP_FILTER) | Field(p->Sharpness, 15u, 13u) |
       Flag(p->Lossless, SUNXI_VE_VP9_HDR_LOSSLESS) | Flag(p->SegEnabled, SUNXI_VE_VP9_HDR_SEG_ENABLED) |
       Flag(p->SegEnabled && p->SegUpdateMap, SUNXI_VE_VP9_HDR_SEG_UPDATE_MAP) |
       Flag(p->SegEnabled && p->SegTemporalUpdate, SUNXI_VE_VP9_HDR_SEG_TEMPORAL) | Field(p->TxMode, 22u, 20u) |
       Field(p->ReferenceMode, 24u, 23u) | Flag(p->UsePrevFrameMvs, SUNXI_VE_VP9_HDR_COL_MV) |
       SUNXI_VE_VP9_HDR_PREV_SEGMENT_ID | Flag(p->Counts, SUNXI_VE_VP9_HDR_COUNTS) | SUNXI_VE_VP9_HDR_ENABLE);
    Wr(io, SUNXI_VE_VP9_PIC_SIZE, Field(p->Width, 13u, 0u) | Field(p->Height, 29u, 16u));

    /* ---- references: sizes and scale factors (§2.4); intra frames: the stride code only ---- */
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t x = 0u, y = 0u;
        if (!p->Intra) {
            uint32_t xs, xstep, ys, ystep;
            Scale(p->RefWidth[i], p->Width, &xs, &xstep);
            Scale(p->RefHeight[i], p->Height, &ys, &ystep);
            Wr(io, SUNXI_VE_VP9_REF_SIZE(i), Field(p->RefWidth[i], 13u, 0u) | Field(p->RefHeight[i], 29u, 16u));
            x = Field(xstep - 1u, 4u, 0u) | Field(xs, 20u, 5u);
            y = Field(ystep - 1u, 4u, 0u) | (i == 1u ? Field(ys, 31u, 16u) : Field(ys, 20u, 5u));
        }
        if (i == 0u) y |= Field(SunxiVeHwVp9StrideAlignCode(p->Width, desc->Pitch) & 7u, 30u, 28u);
        Wr(io, SUNXI_VE_VP9_SCALE(i), x);
        Wr(io, SUNXI_VE_VP9_SCALE_Y(i), y);
    }

    /* ---- segment features (§2.5) ---- */
    uint32_t seg = 0u;
    for (uint32_t s = 0u; s < 8u; ++s) {
        if (p->SegEnabled) {
            seg |= ((p->SegRefEnabled >> s) & 1u) << s;
            seg |= ((p->SegSkipEnabled >> s) & 1u) << (8u + s);
        }
        seg |= ((uint32_t)p->SegRefData[s] & 3u) << (16u + 2u * s);
    }
    Wr(io, SUNXI_VE_VP9_SEGMENT_FEATURE, seg);

    /* ---- tile 0, tables, col-MV (§2.6) ---- */
    const uint32_t miCols = (p->Width + 7u) / 8u, miRows = (p->Height + 7u) / 8u;
    const uint32_t colEnd = SunxiVeHwVp9TileOffset(1u, miCols, p->Log2TileCols);
    const uint32_t rowEnd = SunxiVeHwVp9TileOffset(1u, miRows, p->Log2TileRows);
    Wr(io, SUNXI_VE_HEVC_NEIGHBOR_ADDR, Addr(desc->NeighbourPhys));
    Wr(io, SUNXI_VE_HEVC_ENTRY_POINT_ADDR, Addr(desc->TablePhys));
    Wr(io, SUNXI_VE_HEVC_TILE_START_CTB, (colEnd == 0u || rowEnd == 0u) ? (1u << 31) : 0u);
    Wr(io, SUNXI_VE_HEVC_TILE_END_CTB,
       Field((colEnd ? colEnd - 1u : 0u) / 8u, 8u, 0u) | Field((rowEnd ? rowEnd - 1u : 0u) / 8u, 24u, 16u));
    Wr(io, SUNXI_VE_VP9_COL_MV_ADDR, Addr(desc->ColMvPhys));

    /* ---- pictures (§2.7) ---- */
    Wr(io, SUNXI_VE_VP9_CUR_LUMA, Addr(p->Frames[SUNXI_VE_VP9_CUR].LumaPhys));
    Wr(io, SUNXI_VE_VP9_CUR_LUMA + 4u, Addr(p->Frames[SUNXI_VE_VP9_CUR].ChromaPhys));
    if (!p->Intra) {
        Wr(io, SUNXI_VE_VP9_CUR_LUMA + 8u, Addr(p->Frames[SUNXI_VE_VP9_LAST].LumaPhys));
        Wr(io, SUNXI_VE_VP9_CUR_LUMA + 12u, Addr(p->Frames[SUNXI_VE_VP9_LAST].ChromaPhys));
        Wr(io, SUNXI_VE_VP9_CUR_LUMA + 16u, Addr(p->Frames[SUNXI_VE_VP9_GOLDEN].LumaPhys));
        Wr(io, SUNXI_VE_VP9_CUR_LUMA + 20u, Addr(p->Frames[SUNXI_VE_VP9_GOLDEN].ChromaPhys));
        Wr(io, SUNXI_VE_VP9_CUR_LUMA + 24u, Addr(p->Frames[SUNXI_VE_VP9_ALTREF].LumaPhys));
        Wr(io, SUNXI_VE_VP9_ALTREF_CHROMA, Addr(p->Frames[SUNXI_VE_VP9_ALTREF].ChromaPhys));
    }

    /* ---- SRAM: dequantisers, loop-filter levels (§2.8) ---- */
    Wr(io, SUNXI_VE_HEVC_SRAM_OFFSET, SUNXI_VE_VP9_SRAM_DEQUANT);
    for (uint32_t c = 0u; c < 2u; ++c) {
        for (uint32_t s = 0u; s < 8u; ++s) {
            Wr(io, SUNXI_VE_HEVC_SRAM_DATA, (uint32_t)p->Dequant[c][s][0] | ((uint32_t)p->Dequant[c][s][1] << 16));
        }
    }
    Wr(io, SUNXI_VE_HEVC_SRAM_OFFSET, SUNXI_VE_VP9_SRAM_LOOP_FILTER);
    for (uint32_t s = 0u; s < 8u; ++s) {
        const uint8_t (*l)[2] = p->LoopFilterLevel[s];
        Wr(io, SUNXI_VE_HEVC_SRAM_DATA, Field(l[0][0], 5u, 0u) | Field(l[1][0], 21u, 16u) | Field(l[1][1], 29u, 24u));
        Wr(io, SUNXI_VE_HEVC_SRAM_DATA,
           Field(l[2][0], 5u, 0u) | Field(l[2][1], 13u, 8u) | Field(l[3][0], 21u, 16u) | Field(l[3][1], 29u, 24u));
    }

    /* ---- bitstream after both headers (§2.10) ---- */
    if (!WaitBitstreamDma(io)) return false;
    const uint64_t bs = desc->BitstreamPhys;
    Wr(io, SUNXI_VE_HEVC_BITS_OFFSET, Field(desc->HeaderBytes * 8u, 29u, 0u));
    Wr(io, SUNXI_VE_HEVC_BITS_END_ADDR, (uint32_t)((bs + desc->BitstreamBytes + SUNXI_VE_VP9_BITSTREAM_TAIL - 1u) >> 8));
    Wr(io, SUNXI_VE_HEVC_BITS_LEN, Field((desc->BitstreamBytes - desc->HeaderBytes) * 8u, 29u, 0u));
    Wr(io, SUNXI_VE_HEVC_BITS_ADDR,
       Field((uint32_t)(bs >> 8), 27u, 0u) | SUNXI_VE_HEVC_BITS_VALID | SUNXI_VE_HEVC_BITS_LAST | SUNXI_VE_HEVC_BITS_FIRST);

    /* ---- go (§2.11): interrupts, the size-window workaround, init then decode ---- */
    const uint32_t w16 = (p->Width + 15u) & ~15u, h16 = (p->Height + 15u) & ~15u;
    uint32_t ctrl = SUNXI_VE_HEVC_CTRL_IRQ_MASK;
    if (w16 >= 129u && w16 <= 192u && h16 > 64u) ctrl |= SUNXI_VE_VP9_CTRL_DDR_CONSISTENCY;
    Wr(io, SUNXI_VE_HEVC_STATUS, SUNXI_VE_HEVC_STAT_INT_MASK);
    Wr(io, SUNXI_VE_HEVC_CTRL, ctrl);
    Wr(io, SUNXI_VE_HEVC_TRIGGER, SUNXI_VE_HEVC_TRIG_INIT_SWDEC);
    Wr(io, SUNXI_VE_HEVC_TRIGGER, SUNXI_VE_HEVC_TRIG_DEC_SLICE);
    return true;
}

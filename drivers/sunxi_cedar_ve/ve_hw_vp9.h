/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * VP9 Profile 0 (8-bit 4:2:0) on the H.265 block of the A733 video engine
 * (VE+0x500, VE_MODE 4), ve_hw_vp9.c. "notes" =
 * out/ref/ve-notes/vp9-a733-programming.md (static analysis of the vendor's
 * libawvp9HwAL, register facts only); the HEVC-block registers it shares are
 * the SUNXI_VE_HEVC_* ones of ve_hw.h.
 *
 * One job = one frame, all tiles, one trigger. The CPU parses both frame
 * headers (the engine starts at the first tile-size marker), keeps the
 * probability contexts and adapts them from the counts the engine writes
 * (notes §5.1); user mode prepares the composite table buffer (tile list,
 * probabilities in the engine layout at SUNXI_VE_VP9_TABLE_PROBS, counts
 * and segment ids written by the engine) and this layer programs the frame:
 * header syntax, sizes, reference scaling, segment features, tile 0, the
 * picture addresses, the dequantiser and loop-filter tables in SRAM, the
 * bitstream after the headers.
 */
#ifndef VE_HW_VP9_H
#define VE_HW_VP9_H

#include "ve_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Registers (notes §2.0) beyond the shared SUNXI_VE_HEVC_* ones. */
#define SUNXI_VE_VP9_HDR                  0x0504u   /* HDR_SYN, §2.3 */
#define SUNXI_VE_VP9_PIC_SIZE             0x0508u   /* [13:0] width, [29:16] height */
#define SUNXI_VE_VP9_REF_SIZE(i)          (0x050Cu + 4u * (i))   /* LAST, GOLDEN, ALTREF */
#define SUNXI_VE_VP9_SCALE(i)             (0x0518u + 8u * (i))   /* x: [4:0] step - 1, [20:5] scale */
#define SUNXI_VE_VP9_SCALE_Y(i)           (0x051Cu + 8u * (i))   /* y: as x; GOLDEN's scale in [31:16] */
#define SUNXI_VE_VP9_SEGMENT_FEATURE      0x055Cu
#define SUNXI_VE_VP9_COL_MV_ADDR          0x0578u
#define SUNXI_VE_VP9_ALTREF_CHROMA        0x057Cu
#define SUNXI_VE_VP9_CUR_LUMA             0x0590u   /* then CUR chroma, LAST luma / chroma, GOLDEN luma / chroma, ALTREF luma */

#define SUNXI_VE_VP9_HDR_TILES            (1u << 0)
#define SUNXI_VE_VP9_HDR_INTER            (1u << 1)
#define SUNXI_VE_VP9_HDR_HP_MV            (1u << 8)
#define SUNXI_VE_VP9_HDR_LOOP_FILTER      (1u << 12)
#define SUNXI_VE_VP9_HDR_LOSSLESS         (1u << 16)
#define SUNXI_VE_VP9_HDR_SEG_ENABLED      (1u << 17)
#define SUNXI_VE_VP9_HDR_SEG_UPDATE_MAP   (1u << 18)
#define SUNXI_VE_VP9_HDR_SEG_TEMPORAL     (1u << 19)
#define SUNXI_VE_VP9_HDR_COL_MV           (1u << 25)
#define SUNXI_VE_VP9_HDR_PREV_SEGMENT_ID  (1u << 26)   /* always 1 (vendor) */
#define SUNXI_VE_VP9_HDR_COUNTS           (1u << 27)
#define SUNXI_VE_VP9_HDR_ENABLE           (1u << 31)

#define SUNXI_VE_VP9_STRIDE_ALIGN_CODE    1u        /* 0x51C [30:28]: log2(16 / 8) for 16-byte aligned strides */

/*
 * The engine finds the references' rows by the stride-align code alone
 * (0x51C [30:28] = log2(A / 8), stride = align(width, A)): it is not told the
 * pitch. So a frame's pitch must be align(Width, A) for A in 8, 16, 32, 64;
 * this returns that code, or 0xFF for a pitch that is none of them. (A CIF
 * stream in 384-byte rows with code 1 read its references as 352-byte rows:
 * every inter frame wrong on the A7Z, VE 22.0.0.19.)
 */
static inline uint32_t SunxiVeHwVp9StrideAlignCode(uint32_t width, uint32_t pitch)
{
    static const uint8_t order[4] = { 1u, 0u, 2u, 3u };    /* the vendor's 16 first, where it fits */
    for (uint32_t k = 0u; k < 4u; ++k) {
        const uint32_t a = 8u << order[k];
        if (((width + a - 1u) & ~(a - 1u)) == pitch) return order[k];
    }
    return 0xFFu;
}
#define SUNXI_VE_VP9_STAT_BS_DMA_BUSY     (1u << 19)
#define SUNXI_VE_VP9_CTRL_DDR_CONSISTENCY (1u << 31)
#define SUNXI_VE_VP9_SCALE_ONE            0x4000u   /* 1.0 in Q14 */

/* SRAM (port SUNXI_VE_HEVC_SRAM_OFFSET / _DATA, notes §2.8) */
#define SUNXI_VE_VP9_SRAM_DEQUANT         0x000u    /* luma 8 words, chroma 8 words: [15:0] DC, [31:16] AC */
#define SUNXI_VE_VP9_SRAM_LOOP_FILTER     0x100u    /* 2 words a segment */

/* The composite table buffer (register 0x564, notes §3.1) */
#define SUNXI_VE_VP9_TABLE_TILES          0x0000u   /* tiles 1..N-1, 16 bytes each */
#define SUNXI_VE_VP9_TABLE_PROBS          0x4000u   /* SUNXI_VE_VP9_PROBS_BYTES, engine layout (§3.2) */
#define SUNXI_VE_VP9_TABLE_COUNTS         0x4B00u   /* SUNXI_VE_VP9_COUNTS_BYTES, written by the engine (§3.3) */
#define SUNXI_VE_VP9_TABLE_SEGMENT_IDS    0x8000u   /* 32 bytes a 64x64 superblock */
#define SUNXI_VE_VP9_PROBS_BYTES          0x0AFCu
#define SUNXI_VE_VP9_COUNTS_BYTES         0x3398u
#define SUNXI_VE_VP9_NEIGHBOUR_BYTES      0x1F4000u
#define SUNXI_VE_VP9_ADDR_ALIGN           1024u     /* the address registers take addr >> 8 with [1:0] hard-wired 0 */
#define SUNXI_VE_VP9_BITSTREAM_ALIGN      256u      /* BITS_ADDR holds base >> 8 */
#define SUNXI_VE_VP9_BITSTREAM_TAIL       64u
#define SUNXI_VE_VP9_MAX_WIDTH            8192u
#define SUNXI_VE_VP9_MAX_HEIGHT           4352u

#define SUNXI_VE_VP9_CUR                  0u        /* Frames[] */
#define SUNXI_VE_VP9_LAST                 1u
#define SUNXI_VE_VP9_GOLDEN               2u
#define SUNXI_VE_VP9_ALTREF               3u
#define SUNXI_VE_VP9_FRAMES               4u

typedef struct {
    uint64_t LumaPhys;
    uint64_t ChromaPhys;
} SUNXI_VE_VP9_FRAME;

typedef struct {
    uint16_t Width;                     /* coded size, 8..8192 x 8..4352 */
    uint16_t Height;
    uint16_t RefWidth[3];               /* LAST, GOLDEN, ALTREF (inter frames) */
    uint16_t RefHeight[3];
    uint8_t  Intra;                     /* key frame or intra-only */
    uint8_t  SignBias[3];               /* LAST, GOLDEN, ALTREF */
    uint8_t  AllowHighPrecisionMv;
    uint8_t  InterpFilter;              /* libvpx order: 0 regular, 1 smooth, 2 sharp, 3 bilinear, 4 switchable */
    uint8_t  LoopFilter;                /* loop filter on (filter_level != 0) */
    uint8_t  Sharpness;                 /* 0..7 */
    uint8_t  Lossless;
    uint8_t  SegEnabled;
    uint8_t  SegUpdateMap;
    uint8_t  SegTemporalUpdate;
    uint8_t  TxMode;                    /* 0..4 (compressed header) */
    uint8_t  ReferenceMode;             /* 0 single, 1 compound, 2 select (compressed header) */
    uint8_t  UsePrevFrameMvs;
    uint8_t  Counts;                    /* the engine counts symbols (backward adaptation follows) */
    uint8_t  Log2TileCols;
    uint8_t  Log2TileRows;              /* 0..2 */
    uint8_t  SegRefEnabled;             /* bit s: SEG_LVL_REF_FRAME on in segment s */
    uint8_t  SegSkipEnabled;            /* bit s: SEG_LVL_SKIP */
    uint8_t  SegRefData[8];             /* SEG_LVL_REF_FRAME value, 0..3 */
    uint8_t  Reserved[2];
    uint16_t Dequant[2][8][2];          /* [luma, chroma][segment][DC, AC] */
    uint8_t  LoopFilterLevel[8][4][2];  /* [segment][intra, last, golden, altref][mode 0, 1]: 0..63 */
    SUNXI_VE_VP9_FRAME Frames[SUNXI_VE_VP9_FRAMES];
} SUNXI_VE_VP9_PARAMS;

typedef struct {
    uint64_t BitstreamPhys;             /* the frame (uncompressed header on); 256-byte aligned */
    uint32_t BitstreamBytes;
    uint32_t HeaderBytes;               /* both headers: the first tile-size marker's offset */
    uint32_t Pitch;                     /* NV12 rows of luma and chroma; a multiple of 16 */
    uint32_t Reserved;
    uint64_t TablePhys;                 /* composite table buffer; 1 KiB aligned */
    uint64_t NeighbourPhys;             /* SUNXI_VE_VP9_NEIGHBOUR_BYTES of engine scratch; 1 KiB aligned */
    uint64_t ColMvPhys;                 /* SunxiVeHwVp9ColMvBytes, one per stream (read and written in place) */
    SUNXI_VE_VP9_PARAMS Vp9;
} SUNXI_VE_VP9_DESC;

/* 'V' '9' 1 */
#define SUNXI_VE_VP9_DESC_ABI 0x56390001u

typedef struct {
    uint64_t Bitstream;
    uint64_t Table;
    uint64_t Neighbour;
    uint64_t ColMv;
    struct {
        uint64_t Luma;
        uint64_t Chroma;
    } Frames[SUNXI_VE_VP9_FRAMES];
} SUNXI_VE_VP9_EXTENTS;

/* The col-MV buffer (notes §3.4) and the table buffer (segment ids included) for a frame size. */
uint32_t SunxiVeHwVp9ColMvBytes(uint32_t width, uint32_t height);
uint32_t SunxiVeHwVp9TableBytes(uint32_t width, uint32_t height);
/* Picture rows the engine may write: the height rounded up to 64 (superblocks; board check, notes §9). */
uint32_t SunxiVeHwVp9Rows(uint32_t height);
/* libvpx get_tile_offset: the first MI row / column of tile idx. */
uint32_t SunxiVeHwVp9TileOffset(uint32_t idx, uint32_t mis, uint32_t log2);
/* The log2 tile column range for a width (libvpx vp9_get_tile_n_bits). */
void SunxiVeHwVp9TileColsRange(uint32_t width, uint32_t *minLog2, uint32_t *maxLog2);

SUNXI_VE_SLICE_CHECK SunxiVeHwVp9CheckFrame(const SUNXI_VE_VP9_DESC *desc);
bool SunxiVeHwVp9FrameFits(const SUNXI_VE_VP9_DESC *desc, const SUNXI_VE_VP9_EXTENTS *ext);
/* Programs one checked frame and starts it. false: the bitstream DMA stayed busy (nothing started). */
bool SunxiVeHwVp9StartFrame(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_VP9_DESC *desc);
/* Status, decoded count and quiesce: the HEVC block's (SunxiVeHwHevcAckIrq / _DecodedCtbs / _Quiesce). */

#ifdef __cplusplus
}
#endif

#endif

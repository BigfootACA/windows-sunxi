/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_VE_HW_ENC_H
#define SUNXI_VE_HW_ENC_H

#include "ve_hw.h"

/*
 * Register layer of the A733 (sun60iw2) H.264 encoder ("VE2"). Offsets are
 * from the encoder window (allwinner,sunxi-cedar-ve2). Sources: the vendor
 * libvenc_h264.so / libvenc_common.so (x2 image) and the BSP interrupt
 * handler (ve_plat_sun60iw2.c); notes in out/ref/ve-notes/venc-regs-dwarf.md.
 */

/* ---- blocks --------------------------------------------------------------- */
#define SUNXI_VE_ENC_TOP               0x0800u  /* +0: mode select, bit7 = AVC encoder */
#define SUNXI_VE_ENC_VCU               0x0900u
#define SUNXI_VE_ENC_ISP               0x0A00u  /* "ENCPP": source fetch / pre-processing */
#define SUNXI_VE_ENC_AVC               0x0B00u

#define SUNXI_VE_ENC_TOP_MODE_AVC      (1u << 7)
#define SUNXI_VE_ENC_TOP_MODE_ANY      (3u << 6)

/* ---- ISP (source picture) ------------------------------------------------ */
/*
 * Picture geometry (libvenc_common SetIspRegister 0x3128, filled by the
 * version 2 path's set_isp_info 0x13a08; H264SetIspInfo 0xc448 with 16-pixel
 * units is the version 1 path only): sizes are in 8-pixel units, rounded up.
 */
#define SUNXI_VE_ISP_SIZE              (SUNXI_VE_ENC_ISP + 0x00u)  /* [31:16] ceil(W/8), [15:0] ceil(H/8) */
#define SUNXI_VE_ISP_SCALE             (SUNXI_VE_ENC_ISP + 0x04u)  /* [25:16] stride / 16, [9:0] ceil(W/16) */
#define SUNXI_VE_ISP_CTRL              (SUNXI_VE_ENC_ISP + 0x08u)  /* [31:27] format, [21:20] mode, bit0 int enable */
#define SUNXI_VE_ISP_STRIDE            (SUNXI_VE_ENC_ISP + 0x14u)  /* [11:0] luma stride / 16 (H264SetIspInfo) */
#define SUNXI_VE_ISP_OUTPUT_SIZE       (SUNXI_VE_ENC_ISP + 0x2Cu) /* H:W in 8-pixel units */
#define SUNXI_VE_ISP_CTRL_FORMAT_SHIFT 27u
#define SUNXI_VE_ISP_CTRL_FORMAT_MASK  (0x1Fu << 27)

/*
 * ISP_CTRL[31:27] by VENC_PIXEL_FMT (jump table libvenc_common 0xc180; enum
 * from the Android Q libvenc_codec.so DWARF).
 */
#define SUNXI_VE_ISP_FMT_NV12          0x00u   /* VENC_PIXEL_YUV420SP */
#define SUNXI_VE_ISP_FMT_NV21          0x04u   /* VENC_PIXEL_YVU420SP */
#define SUNXI_VE_ISP_FMT_I420          0x18u   /* VENC_PIXEL_YUV420P */
#define SUNXI_VE_ISP_FMT_YV12          0x1Au   /* VENC_PIXEL_YVU420P */
#define SUNXI_VE_ISP_FMT_NV16          0x02u   /* VENC_PIXEL_YUV422SP */
#define SUNXI_VE_ISP_FMT_NV61          0x06u   /* VENC_PIXEL_YVU422SP */
#define SUNXI_VE_ISP_FMT_YUV422P       0x1Cu
#define SUNXI_VE_ISP_FMT_YVU422P       0x1Eu
#define SUNXI_VE_ISP_FMT_YUYV          0x01u
#define SUNXI_VE_ISP_FMT_UYVY          0x03u
#define SUNXI_VE_ISP_FMT_YVYU          0x05u
#define SUNXI_VE_ISP_FMT_VYUY          0x07u
#define SUNXI_VE_ISP_FMT_ARGB          0x10u
#define SUNXI_VE_ISP_FMT_RGBA          0x12u
#define SUNXI_VE_ISP_FMT_ABGR          0x14u
#define SUNXI_VE_ISP_FMT_BGRA          0x16u
#define SUNXI_VE_ISP_FMT_TILE_32X32    0x0Au
#define SUNXI_VE_ISP_FMT_TILE_128X32   0x0Cu
#define SUNXI_VE_ISP_FMT_AFBC          0x08u
#define SUNXI_VE_ISP_FMT_LBC           0x15u

#define SUNXI_VE_ISP_INT_CTRL          SUNXI_VE_ISP_CTRL           /* bit0 enable */
#define SUNXI_VE_ISP_INT_STATUS        (SUNXI_VE_ENC_ISP + 0x10u)  /* bit0 done */
#define SUNXI_VE_ISP_INT_BIT           0x1u
#define SUNXI_VE_ISP_AUX0_ADDR         (SUNXI_VE_ENC_ISP + 0x70u)  /* internal buffer, ctx+6056 */
#define SUNXI_VE_ISP_AUX1_ADDR         (SUNXI_VE_ENC_ISP + 0x74u)  /* internal buffer, ctx+6072 */
#define SUNXI_VE_ISP_SRC_Y_ADDR        (SUNXI_VE_ENC_ISP + 0x78u)  /* pAddrPhyY (+ crop offset) */
#define SUNXI_VE_ISP_SRC_C_ADDR        (SUNXI_VE_ENC_ISP + 0x7Cu)  /* pAddrPhyC (Cb or CbCr) */
#define SUNXI_VE_ISP_SRC_CR_ADDR       (SUNXI_VE_ENC_ISP + 0x80u)  /* planar 4:2:0 only: C + W*H/4 */

/* ---- AVC encoder ----------------------------------------------------------- */
#define SUNXI_VE_AVC_ME_PARA           (SUNXI_VE_ENC_AVC + 0x10u)
#define SUNXI_VE_AVC_RC_INIT           (SUNXI_VE_ENC_AVC + 0x2cu)
#define SUNXI_VE_AVC_MAD_DISABLE       (1u << 29)
#define SUNXI_VE_AVC_MV_INFO_DISABLE   (1u << 16)
#define SUNXI_VE_AVC_MV_INFO_ADDR      (SUNXI_VE_ENC_AVC + 0x60u)  /* optional MB statistics, address >> 8 */
/* A733 h264InitMemory 0x1a85c. Four macroblocks per aligned group. */
#define SUNXI_VE_AVC_MV_INFO_BYTES(w,h) ((((w)+63u)/64u)*32u*(((h)+15u)/16u))
#define SUNXI_VE_AVC_INT_CTRL          (SUNXI_VE_ENC_AVC + 0x14u)  /* bits 0..2 enable */
#define SUNXI_VE_AVC_TRIGGER           (SUNXI_VE_ENC_AVC + 0x18u)  /* written by _StartSlice */
#define SUNXI_VE_AVC_INT_STATUS        (SUNXI_VE_ENC_AVC + 0x1Cu)  /* bits 0..3 */
#define SUNXI_VE_AVC_INT_ENABLE_MASK   0x7u
#define SUNXI_VE_AVC_INT_STATUS_MASK   0xFu

/*
 * Hardware bit writer (libvenc_h264 0x50ac, used by _InitSPS / _InitPPS /
 * _InitPrefixNAL / software SliceHeader): wait for INT_STATUS bit 9 (vendor
 * polls up to 10000 reads), write the value to PUTBITS_DATA, then trigger
 * with (nbits << 8) | START_PUTBITS. ue(v) is put as (v + 1) in 2 * len + 1
 * bits. Emulation prevention follows Reg_04_para0.eptbDisable.
 */
#define SUNXI_VE_AVC_PUTBITS_DATA      (SUNXI_VE_ENC_AVC + 0x20u)
#define SUNXI_VE_AVC_STATUS_PUTBITS_READY (1u << 9)
#define SUNXI_VE_AVC_START_PUTBITS     0x1u   /* Reg_18_startTrig.startType */
#define SUNXI_VE_AVC_START_ENCODE      0x8u   /* _StartSlice: encode the picture */
#define SUNXI_VE_AVC_TRIGGER_PUTBITS(nbits) ((((uint32_t)(nbits) & 0x3Fu) << 8) | SUNXI_VE_AVC_START_PUTBITS)

/* A733 h264InitMemory 0x1a324..0x1a37c: tiled reconstruction has a
 * 32-pixel pitch, 64/128-line tiles and eight extra luma rows before
 * rounding. h is already macroblock aligned. These sizes also determine
 * the offset of the chroma plane, independently of the NV12 input. */
#define SUNXI_VE_AVC_REC_Y_BYTES(w,h) ((((w) + 31u) & ~31u) * (((h) + 71u) & ~63u))
#define SUNXI_VE_AVC_REC_C_BYTES(w,h) ((((w) + 31u) & ~31u) * (((h) + 127u) & ~127u) / 2u)

/* Reconstruction / reference frame pool: values are physical address >> 8. */
#define SUNXI_VE_AVC_REC_Y             (SUNXI_VE_ENC_AVC + 0x78u)
#define SUNXI_VE_AVC_REC_C             (SUNXI_VE_ENC_AVC + 0x7Cu)
#define SUNXI_VE_AVC_REF0_Y            (SUNXI_VE_ENC_AVC + 0xA0u)
#define SUNXI_VE_AVC_REF0_C            (SUNXI_VE_ENC_AVC + 0xA4u)
#define SUNXI_VE_AVC_REF1_Y            (SUNXI_VE_ENC_AVC + 0xB0u)
#define SUNXI_VE_AVC_REF1_C            (SUNXI_VE_ENC_AVC + 0xB4u)

/*
 * Per-frame side buffer, written with the reconstruction and read back with
 * the reference (co-located data or reference compression; unconfirmed).
 * One per frame-pool entry, size SUNXI_VE_AVC_SIDE_BYTES. Not used by IC ids
 * 0x1639 / 0x1650.
 */
#define SUNXI_VE_AVC_SIDE_B8          (SUNXI_VE_ENC_AVC + 0xB8u)
#define SUNXI_VE_AVC_SIDE_BC          (SUNXI_VE_ENC_AVC + 0xBCu)
#define SUNXI_VE_AVC_SIDE_C8           (SUNXI_VE_ENC_AVC + 0xC8u)
/* A733 h264InitMemory 0x1a680..0x1a704. ctx+4248 holds macroblocks
 * (0x23c08..0x23c1c), while ctx+4228 holds padded pixel rows. */
#define SUNXI_VE_AVC_SIDE_MB_BYTES(mb, h) \
    ((((((mb) + 31u) & ~31u) * 2u) + (((mb) + 47u) / 48u) * 32u) * (((h) + 72u) / 8u))
#define SUNXI_VE_AVC_SIDE_BYTES(w, h) \
    SUNXI_VE_AVC_SIDE_MB_BYTES(((w) + 15u) / 16u, ((h) + 15u) & ~15u)

/*
 * Line buffers and MV state (h264InitMemory 0x1aa08, init_mv_state 0x15804);
 * all values are physical address >> 8. Meaning of the two line buffers
 * (deblocking / intra rows?) is unconfirmed.
 */
#define SUNXI_VE_AVC_LINE0             (SUNXI_VE_ENC_AVC + 0xC0u)  /* ALIGN(W,16) * 8 bytes */
#define SUNXI_VE_AVC_LINE1             (SUNXI_VE_ENC_AVC + 0xC4u)  /* same size; allocated when ALIGN(W,16) > 2047 or IC > 0x2000F */
#define SUNXI_VE_AVC_MV_STATE          (SUNXI_VE_ENC_AVC + 0xF8u)  /* MB count / 2 bytes; only with the MV-state feature */
#define SUNXI_VE_AVC_LINE_BYTES(w)     ((((w) + 15u) & ~15u) * 8u)
#define SUNXI_VE_AVC_MV_STATE_BYTES(mbw, mbh) (((mbw) * (mbh) * 4u) >> 3)

/* Bitstream bounds: first and last 256-byte block, inclusive. */
#define SUNXI_VE_AVC_BS_START          (SUNXI_VE_ENC_AVC + 0x80u)
#define SUNXI_VE_AVC_BS_END            (SUNXI_VE_ENC_AVC + 0x84u)
#define SUNXI_VE_AVC_BS_OFFSET_BITS    (SUNXI_VE_ENC_AVC + 0x88u)  /* byte offset << 3 */
#define SUNXI_VE_AVC_BS_MAX            (SUNXI_VE_ENC_AVC + 0x8Cu)  /* vendor writes 0x0FFF0000 */
#define SUNXI_VE_AVC_BS_LEN_BITS       (SUNXI_VE_ENC_AVC + 0x90u)  /* bits written; >> 3 = bytes */
#define SUNXI_VE_AVC_BS_MAX_DEFAULT    0x0FFF0000u

/* ---- programming layer (ve_hw_enc.c) ------------------------------------- */

/* TOP+0: bits [7:6] select the encoder (bit 7 = AVC); other bits are kept. */
#define SUNXI_VE_ENC_TOP_CTRL          (SUNXI_VE_ENC_TOP + 0x00u)

/*
 * TOP+4: the BSP kernel driver (set_vcu_en_regmode_to1_to0) sets and then
 * clears bits 0 and 4 after enabling the clocks and after every
 * IOCTL_RESET_VE, a reset pulse for the encoder top.
 */
#define SUNXI_VE_ENC_TOP_VCU_CTRL      (SUNXI_VE_ENC_TOP + 0x04u)
#define SUNXI_VE_ENC_TOP_VCU_PULSE     ((1u << 0) | (1u << 4))

#define SUNXI_VE_ENC_MAX_DIM          4096u
#define SUNXI_VE_ENC_PROFILE_BASELINE  66u
#define SUNXI_VE_ENC_PROFILE_MAIN      77u

#define SUNXI_VE_ENC_PROFILE_HIGH      100u

/* Copy pitched NV12 to the ISP's macroblock-padded layout. src == dst is
 * allowed only with the internal layout (pad an existing test pattern). */
bool SunxiVeEncPackNv12(uint8_t *dst, uint32_t capacity, const uint8_t *src, uint32_t bytes,
                        uint32_t width, uint32_t height, uint32_t pitch);

/* LEN_BITS covers the entire access unit, including SPS/PPS. */
bool SunxiVeEncLengthValid(uint32_t bits, uint32_t headers, uint32_t capacity);

bool SunxiVeEncFixPHeader(uint8_t *data, uint32_t size, uint8_t frameNum);

/* Sequence / picture parameter sets put through the hardware bit writer. */
typedef struct {
    uint32_t Width;            /* pixels, even, 16..4096 */
    uint32_t Height;
    uint8_t  ProfileIdc;       /* 66, 77 or 100 */
    uint8_t  LevelIdc;         /* e.g. 40 = level 4.0 */
    uint8_t  InitQp;           /* fixed slice QP, relative to PPS QP 26 */
    bool     Cabac;            /* main profile only */
} SUNXI_VE_ENC_SEQ;

#include "ve_enc_rate.h"
#define VE_ENC_PREFIX_MAX 256u
uint32_t SunxiVeEncWritePrefix(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_SEQ *seq,
                              uint64_t bsStart, uint64_t bsEnd, const uint8_t *prefix, uint32_t length);
uint32_t SunxiVeEncAvcPrefix(uint8_t *dst, uint32_t capacity, const SUNXI_VE_ENC_SEQ *seq,
                             const VE_ENC_RATE *rate, bool predicted);

/* One IDR or single-reference P picture, NV12, fixed QP, one slice. Physical addresses < 4 GiB. */
typedef struct {
    SUNXI_VE_ENC_SEQ Seq;
    uint32_t LumaStride;       /* bytes, multiple of 16, >= Width */
    uint64_t SrcY, SrcC;       /* NV12 planes */
    uint64_t RecY, RecC;       /* reconstruction, 256-byte aligned */
    uint64_t Side;             /* SUNXI_VE_AVC_SIDE_BYTES, 256-byte aligned */
    uint64_t Line0, Line1;     /* SUNXI_VE_AVC_LINE_BYTES each; Line1 0 if Width <= 2032 */
    uint64_t BsStart, BsEnd;   /* bitstream buffer [start, end) */
    uint32_t BsOffset;         /* bytes already in the buffer (headers) */
    uint8_t  FrameNum;         /* modulo 16, including wrap on P pictures */
    uint8_t HevcPoc;          /* full eight-bit picture order count, independent of AVC frame_num */
    bool Timed;               /* CBR access unit with prefix SEI */
    bool KeepReference;       /* GOP entry and every reference P picture */
    bool Predicted, RefIsIntra;
    uint64_t RefY, RefC, RefSide;
    uint64_t MvInfo;           /* AVC only, independent of reference metadata */
} SUNXI_VE_ENC_PICTURE;

/*
 * Write SPS + PPS at the start of [BsStart, BsEnd) through the bit writer and
 * return their length in bytes (0 on a refused descriptor or a bit-writer
 * timeout). The caller copies the bytes out or encodes the picture after them.
 */
uint32_t SunxiVeEncWriteHeaders(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_SEQ *seq,
                                uint64_t bsStart, uint64_t bsEnd);

/* Validate the picture descriptor (no hardware access). */
bool SunxiVeEncIoValid(const SUNXI_VE_ENC_PICTURE *f);
bool SunxiVeEncPictureValid(const SUNXI_VE_ENC_PICTURE *f);

/* Program the ISP and AVC blocks for one picture and start it. */
bool SunxiVeEncStartPicture(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_PICTURE *f);

/* Reset pulse on TOP+4 (as the BSP after enabling the clocks); keeps TOP+0. */
void SunxiVeEncResetTop(const SUNXI_VE_HW_IO *io);

/* Read and clear the AVC interrupt status; returns the bits that were set. */
uint32_t SunxiVeEncAckIrq(const SUNXI_VE_HW_IO *io);

/* Bytes the encoder has written past BS_START (BS_LEN_BITS >> 3). */
uint32_t SunxiVeEncBitstreamBytes(const SUNXI_VE_HW_IO *io);

#endif /* SUNXI_VE_HW_ENC_H */

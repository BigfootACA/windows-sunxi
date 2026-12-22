/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Programming layer of the A733 H.264 encoder (VE2): SPS / PPS through the
 * hardware bit writer and one IDR or P picture (NV12, fixed QP, one slice, the
 * slice header produced by the hardware). Register meanings and the order of
 * the writes follow the vendor x2 libvenc_h264 / libvenc_common (see
 * ve_hw_enc.h and out/ref/ve-notes/venc-regs-dwarf.md).
 */
#include "ve_hw_enc.h"
#include "ve_enc_timing.h"
#include <string.h>

#define ENC_PUTBITS_POLLS   10000u          /* CheckRegValue_h264 */
#define ENC_ADDR_LIMIT      0x100000000ULL

/* Reg_04_para0 */
#define P0_SLICE_TYPE_P     (1u << 4)
#define P0_ENTROPY_CABAC    (1u << 8)
#define P0_DEBLOCK_IDC(x)   (((uint32_t)(x) & 3u) << 12)
#define P0_FRAME_NUM(x)     (((uint32_t)(x) & 0xFu) << 24)
#define P0_HW_SLICE_HEADER  (1u << 29)      /* h264_slice_enable, set by HwSliceHeader */
#define P0_EPTB_DISABLE     (1u << 31)      /* no emulation prevention (headers) */
/* Reg_08_para1 */
#define P1_FIXED_QP(x)      ((uint32_t)(x) & 0x3Fu)
/* h264_init_regInfo 0x1b9a4..0x1b9d4: one length-table unit per
 * 48 macroblocks, using the output width, independent of input pitch. */
#define P1_LEN_STRIDE(mbw)  ((((mbw) + 47u) / 48u) << 10)
#define P1_T8X8_DISABLE     (1u << 27)
/* Reg_0c_para2 */
#define P2_SLICE_HEIGHT(x)  (((uint32_t)(x) & 0xFFu) << 8)
#define P2_NAL_REF_IDC(x)   (((uint32_t)(x) & 3u) << 27)

#define AVC_PARA0           (SUNXI_VE_ENC_AVC + 0x04u)
#define AVC_PARA1           (SUNXI_VE_ENC_AVC + 0x08u)
#define AVC_PARA2           (SUNXI_VE_ENC_AVC + 0x0Cu)
#define AVC_START_FLUSH     0x2u            /* h264InitSpsPps, after the PPS */

typedef struct {
    const SUNXI_VE_HW_IO *Io;
    bool Failed;
    uint32_t Pos;      /* bits put */
    VE_NAL_BITS *Sw;
} BITS;

static uint32_t Rd(const SUNXI_VE_HW_IO *io, uint32_t off) { return io->Read32(io->Context, off); }
static void Wr(const SUNXI_VE_HW_IO *io, uint32_t off, uint32_t v) { io->Write32(io->Context, off, v); }

static uint32_t Ceil8(uint32_t v) { return (v + 7u) >> 3; }
static uint32_t Mbs(uint32_t v) { return (v + 15u) >> 4; }

bool SunxiVeEncPackNv12(uint8_t *dst, uint32_t capacity, const uint8_t *src, uint32_t bytes,
                        uint32_t width, uint32_t height, uint32_t pitch)
{
    if (!src || !dst || width < 16u || height < 16u || ((width | height) & 1u) ||
        width > SUNXI_VE_ENC_MAX_DIM || height > SUNXI_VE_ENC_MAX_DIM || pitch < width) return false;
    const uint32_t stride = Mbs(width) * 16u, rows = Mbs(height) * 16u;
    const uint32_t size = stride * (rows + rows / 2u);
    const bool inPlace = src == dst;
    if (capacity < size) return false;
    if (inPlace) {
        if (pitch != stride || bytes != size) return false;
    } else if ((uint64_t)pitch * (height + height / 2u) != bytes) return false;

    for (uint32_t plane = 0; plane < 2u; ++plane) {
        const uint32_t visible = height >> plane, padded = rows >> plane;
        const uint32_t unit = 1u << plane; /* replicate luma samples or complete UV pairs */
        uint8_t *base = dst + (plane ? stride * rows : 0u);
        if (!inPlace) {
            const uint8_t *input = src + (plane ? pitch * height : 0u);
            if (pitch == width && width == stride) memcpy(base, input, stride * visible);
            else for (uint32_t y = 0; y < visible; ++y)
                memcpy(base + y * stride, input + y * pitch, width);
        }
        if (width != stride) {
            for (uint32_t y = 0; y < visible; ++y) {
                uint8_t *line = base + y * stride;
                for (uint32_t x = width; x < stride; ++x) line[x] = line[x - unit];
            }
        }
        for (uint32_t y = visible; y < padded; ++y)
            memcpy(base + y * stride, base + (visible - 1u) * stride, stride);
    }
    return true;
}

bool SunxiVeEncLengthValid(uint32_t bits, uint32_t headers, uint32_t capacity)
{
    return !(bits & 7u) && (bits >> 3) > headers && (bits >> 3) <= capacity;
}

/* VE2 writes an extra zero before the P-slice entropy fields. Preserve
 * the bit position of the payload (including any emulation prevention):
 * use slice_type 0 instead of 5, and explicitly drop the sole previous
 * reference via MMCO 1, difference_of_pic_nums_minus1 0, then MMCO 0.
 * This replaces 20 bits in place. QP and CABAC data remain untouched. */
bool SunxiVeEncFixPHeader(uint8_t *data, uint32_t size, uint8_t frameNum)
{
    if (!data || size < 8 || frameNum > 15 || data[0] || data[1] || data[2] || data[3]!=1 || data[4]!=0x41)
        return false;
    uint32_t prefix=((uint32_t)data[5]<<16) | ((uint32_t)data[6]<<8) | data[7];
    uint32_t order=((uint32_t)frameNum<<4) | ((2u*frameNum)&15u);
    if ((prefix>>4)!=(0x9a018u | (order<<5))) return false;
    prefix=0xe00000u | (order<<13) | 0x1ab0u | (prefix&15u);
    data[5]=(uint8_t)(prefix>>16);
    data[6]=(uint8_t)(prefix>>8);
    data[7]=(uint8_t)prefix;
    return true;
}

static bool WaitPutBitsReady(const SUNXI_VE_HW_IO *io)
{
    for (uint32_t i = 0; i < ENC_PUTBITS_POLLS; i++)
        if (Rd(io, SUNXI_VE_AVC_INT_STATUS) & SUNXI_VE_AVC_STATUS_PUTBITS_READY) return true;
    return false;
}

/* u(n), n = 1..32. */
static void PutBits(BITS *b, uint32_t value, uint32_t nbits)
{
    if (b->Failed || nbits == 0u || nbits > 32u) { b->Failed = true; return; }
    if (b->Sw) { Put(b->Sw,value,nbits); b->Pos+=nbits; return; }
    if (!WaitPutBitsReady(b->Io)) { b->Failed = true; return; }
    Wr(b->Io, SUNXI_VE_AVC_PUTBITS_DATA, value);
    Wr(b->Io, SUNXI_VE_AVC_TRIGGER, SUNXI_VE_AVC_TRIGGER_PUTBITS(nbits));
    b->Pos += nbits;
}

/* ue(v): value + 1 in 2 * floor(log2(value + 1)) + 1 bits. */
static void PutUe(BITS *b, uint32_t value)
{
    const uint64_t code = (uint64_t)value + 1u;
    uint32_t len = 0;
    while ((code >> (len + 1u)) != 0u) len++;
    if (2u * len + 1u > 32u) { b->Failed = true; return; }
    PutBits(b, (uint32_t)code, 2u * len + 1u);
}

static void PutSe(BITS *b, int32_t value)
{
    PutUe(b, value > 0 ? (uint32_t)value * 2u - 1u : (0u - (uint32_t)value) * 2u);
}

static void PutTrailing(BITS *b)
{
    const uint32_t pad = (8u - ((b->Pos + 1u) & 7u)) & 7u;
    PutBits(b, 1u << pad, pad + 1u);
}

static bool SeqValid(const SUNXI_VE_ENC_SEQ *s)
{
    if (!s) return false;
    if (s->Width < 16u || s->Height < 16u || s->Width > SUNXI_VE_ENC_MAX_DIM || s->Height > SUNXI_VE_ENC_MAX_DIM) return false;
    if ((s->Width | s->Height) & 1u) return false;      /* 4:2:0 cropping is in 2-pixel units */
    if (s->ProfileIdc != SUNXI_VE_ENC_PROFILE_BASELINE && s->ProfileIdc != SUNXI_VE_ENC_PROFILE_MAIN &&
        s->ProfileIdc != SUNXI_VE_ENC_PROFILE_HIGH) return false;
    if (s->Cabac && s->ProfileIdc == SUNXI_VE_ENC_PROFILE_BASELINE) return false;
    if (s->InitQp > 51u || s->LevelIdc == 0u) return false;
    return true;
}

static bool AddrOk(uint64_t a, uint64_t align)
{
    return a != 0u && a < ENC_ADDR_LIMIT && (a & (align - 1u)) == 0u;
}

static bool BsValid(uint64_t start, uint64_t end)
{
    return AddrOk(start, 256u) && end > start && end <= ENC_ADDR_LIMIT &&
           !(end & 255u) && end - start <= (0x0fff0000u >> 3);
}

/* A733 h264InitMemory: both bounds are in 256-byte units. The vendor
 * BitStreamEndPhyAddress points at the last byte, our end is exclusive. */
static void SetBitstream(const SUNXI_VE_HW_IO *io, uint64_t start, uint64_t end, uint32_t offset)
{
    Wr(io, SUNXI_VE_AVC_BS_OFFSET_BITS, offset << 3);
    Wr(io, SUNXI_VE_AVC_BS_START, (uint32_t)(start >> 8));
    Wr(io, SUNXI_VE_AVC_BS_END, (uint32_t)((end - 1u) >> 8));
    Wr(io, SUNXI_VE_AVC_BS_MAX, (uint32_t)((end - start) << 3));
}

/*
 * SPS (profile 66 / 77 / 100, poc type 0, one reference, frame MBs only, cropping
 * to the exact size) and PPS (CAVLC / CABAC, pic_init_qp = 26,
 * deblocking filter control present, matching HwSliceHeader).
 * Start code and NAL header as the vendor _InitSPS: byte by byte.
 */
static void PutSps(BITS *b, const SUNXI_VE_ENC_SEQ *s, const VE_ENC_RATE *rate)
{
    const uint32_t mbw = Mbs(s->Width), mbh = Mbs(s->Height);
    const uint32_t cropR = (mbw * 16u - s->Width) / 2u, cropB = (mbh * 16u - s->Height) / 2u;
    const bool crop = cropR != 0u || cropB != 0u;

    static const uint8_t lead[] = { 0x00, 0x00, 0x00, 0x01, 0x67 };
    if (b->Sw) VeAvcNal(b->Sw,lead[4]);
    else for (uint32_t i = 0; i < sizeof(lead); i++) PutBits(b, lead[i], 8u);

    PutBits(b, s->ProfileIdc, 8u);
    PutBits(b, 0u, 8u); /* constraint flags */
    PutBits(b, s->LevelIdc, 8u);

    PutUe(b, 0u); /* seq_parameter_set_id */
    if (s->ProfileIdc == SUNXI_VE_ENC_PROFILE_HIGH) {
        PutUe(b, 1u); /* chroma_format_idc = 4:2:0 */
        PutUe(b, 0u); /* bit_depth_luma_minus8 */
        PutUe(b, 0u); /* bit_depth_chroma_minus8 */
        PutBits(b, 0u, 2u); /* no transform bypass or sequence scaling matrix */
    }
    PutUe(b, 0u); /* log2_max_frame_num_minus4 */
    PutUe(b, 0u); /* pic_order_cnt_type */
    PutUe(b, 0u); /* log2_max_pic_order_cnt_lsb_minus4 */
    PutUe(b, 1u); /* max_num_ref_frames */
    PutBits(b, 0u, 1u); /* gaps_in_frame_num_value_allowed_flag */
    PutUe(b, mbw - 1u);
    PutUe(b, mbh - 1u);
    PutBits(b, 1u, 1u); /* frame_mbs_only_flag */
    PutBits(b, 1u, 1u); /* direct_8x8_inference_flag */
    PutBits(b, crop ? 1u : 0u, 1u);
    if (crop) { PutUe(b, 0u); PutUe(b, cropR); PutUe(b, 0u); PutUe(b, cropB); }
    PutBits(b, rate != NULL, 1u); /* vui_parameters_present_flag */
    if (rate) {
        VeRateVui(b->Sw,rate,false);
        End(b->Sw);
        return;
    }
    PutTrailing(b);
}

static void PutPps(BITS *b, const SUNXI_VE_ENC_SEQ *s)
{
    static const uint8_t lead[] = { 0x00, 0x00, 0x00, 0x01, 0x68 };
    if (b->Sw) VeAvcNal(b->Sw,lead[4]);
    else for (uint32_t i = 0; i < sizeof(lead); i++) PutBits(b, lead[i], 8u);

    PutUe(b, 0u); /* pic_parameter_set_id */
    PutUe(b, 0u); /* seq_parameter_set_id */
    PutBits(b, s->Cabac ? 1u : 0u, 1u); /* entropy_coding_mode_flag */
    PutBits(b, 0u, 1u); /* bottom_field_pic_order_in_frame_present_flag */
    PutUe(b, 0u); /* num_slice_groups_minus1 */
    PutUe(b, 0u); /* num_ref_idx_l0_default_active_minus1 */
    PutUe(b, 0u); /* num_ref_idx_l1_default_active_minus1 */
    PutBits(b, 0u, 1u); /* weighted_pred_flag */
    PutBits(b, 0u, 2u); /* weighted_bipred_idc */
    /* HwSliceHeader writes slice_qp_delta = fixed_qp - 26. A second
     * offset in PPS would also desynchronise CABAC initialization. */
    PutSe(b, 0); /* pic_init_qp_minus26 */
    PutSe(b, 0); /* pic_init_qs_minus26 */
    PutSe(b, 0); /* chroma_qp_index_offset */
    PutBits(b, 1u, 1u); /* deblocking_filter_control_present_flag */
    PutBits(b, 0u, 1u); /* constrained_intra_pred_flag */
    PutBits(b, 0u, 1u); /* redundant_pic_cnt_present_flag */
    PutTrailing(b);
}

uint32_t SunxiVeEncAvcPrefix(uint8_t *dst, uint32_t capacity, const SUNXI_VE_ENC_SEQ *seq,
                             const VE_ENC_RATE *rate, bool predicted)
{
    if (!dst || !SeqValid(seq) || !rate) return 0;
    VE_NAL_BITS sw={dst,capacity,0,0,0,0};
    if (!predicted) {
        BITS bits={NULL,false,0,&sw};
        PutSps(&bits,seq,rate);
        bits.Pos=0;
        PutPps(&bits,seq);
        if (bits.Failed) return 0;
    }
    if (rate->Bps) VeCbrSei(&sw,rate,false,!predicted);
    return sw.length<=capacity ? sw.length : 0;
}

uint32_t SunxiVeEncWritePrefix(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_SEQ *seq,
                                uint64_t bsStart, uint64_t bsEnd, const uint8_t *prefix, uint32_t length)
{
    if (!io || !io->Read32 || !io->Write32 || !SeqValid(seq)) return 0u;
    if (!BsValid(bsStart, bsEnd) || length>VE_ENC_PREFIX_MAX ||
        (length && (!prefix || length>=bsEnd-bsStart))) return 0u;

    /* The AVC encoder must be the selected engine before its bit writer runs. */
    const uint32_t top = Rd(io, SUNXI_VE_ENC_TOP_CTRL) & ~SUNXI_VE_ENC_TOP_MODE_ANY;
    Wr(io, SUNXI_VE_ENC_TOP_CTRL, top | SUNXI_VE_ENC_TOP_MODE_AVC);

    /* h264InitSpsPps order: clear the trigger, buffer, then para0 with EPTB off. */
    Wr(io, SUNXI_VE_AVC_TRIGGER, 0u);
    SetBitstream(io, bsStart, bsEnd, 0);
    Wr(io, AVC_PARA0, P0_EPTB_DISABLE);

    BITS b = { io, false, 0u, NULL };
    if (length) {
        for (uint32_t i=0; i<length; ++i) PutBits(&b,prefix[i],8);
    } else {
        PutSps(&b,seq,NULL);
        PutPps(&b,seq);
    }
    if (b.Failed || !WaitPutBitsReady(io)) return 0u;
    Wr(io, SUNXI_VE_AVC_TRIGGER, AVC_START_FLUSH);
    return b.Pos >> 3;
}

uint32_t SunxiVeEncWriteHeaders(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_SEQ *seq,
                                uint64_t bsStart, uint64_t bsEnd)
{
    return SunxiVeEncWritePrefix(io,seq,bsStart,bsEnd,NULL,0);
}

/* All engines use NV12 and a bounded stream. Only the video codecs
 * consume reconstruction, reference and metadata surfaces. */
bool SunxiVeEncIoValid(const SUNXI_VE_ENC_PICTURE *f)
{
    if (!f || !SeqValid(&f->Seq)) return false;
    if (f->LumaStride < f->Seq.Width || (f->LumaStride & 15u) || (f->LumaStride >> 4) > 0x3FFu) return false;
    return AddrOk(f->SrcY, 16u) && AddrOk(f->SrcC, 16u) && BsValid(f->BsStart, f->BsEnd);
}

bool SunxiVeEncPictureValid(const SUNXI_VE_ENC_PICTURE *f)
{
    if (!SunxiVeEncIoValid(f) || f->FrameNum > 15u) return false;
    if (f->Predicted) {
        if (!f->KeepReference || (f->BsOffset && (!f->Timed || f->BsOffset>VE_ENC_PREFIX_MAX)) || !AddrOk(f->RefY,256u) || !AddrOk(f->RefC,256u) ||
            !AddrOk(f->RefSide,256u) || f->RecY == f->RefY || f->RecC == f->RefC ||
            f->Side == f->RefSide) return false;
    } else if (f->FrameNum || f->RefIsIntra) return false;
    const uint32_t w = f->Seq.Width;
    if (!AddrOk(f->RecY, 256u) || !AddrOk(f->RecC, 256u) || !AddrOk(f->Side, 256u) || !AddrOk(f->Line0, 256u)) return false;
    if (((w + 15u) & ~15u) > 0x7FFu) { if (!AddrOk(f->Line1, 256u)) return false; }
    else if (f->Line1 != 0u && !AddrOk(f->Line1, 256u)) return false;
    if ((uint64_t)f->BsOffset >= f->BsEnd - f->BsStart || f->BsOffset > (0xFFFFFFFFu >> 3)) return false;
    if (Mbs(f->Seq.Height) > 0xFFu) return false;   /* slice_height is 8 bits */
    return true;
}

bool SunxiVeEncStartPicture(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_PICTURE *f)
{
    if (!io || !io->Read32 || !io->Write32 || !SunxiVeEncPictureValid(f)) return false;
    const SUNXI_VE_ENC_SEQ *s = &f->Seq;
    if (f->MvInfo && (!AddrOk(f->MvInfo, 256u) ||
        f->MvInfo > ENC_ADDR_LIMIT - SUNXI_VE_AVC_MV_INFO_BYTES(s->Width, s->Height))) return false;

    /* Encoder select in the top block. */
    uint32_t top = Rd(io, SUNXI_VE_ENC_TOP_CTRL) & ~SUNXI_VE_ENC_TOP_MODE_ANY;
    Wr(io, SUNXI_VE_ENC_TOP_CTRL, top | SUNXI_VE_ENC_TOP_MODE_AVC);

    /* ISP: geometry, NV12, source planes (SetIspRegister order). */
    Wr(io, SUNXI_VE_ISP_SIZE, (Ceil8(s->Width) << 16) | Ceil8(s->Height));
    Wr(io, SUNXI_VE_ISP_SCALE, ((f->LumaStride >> 4) << 16) | Mbs(s->Width));
    Wr(io, SUNXI_VE_ISP_CTRL, SUNXI_VE_ISP_FMT_NV12 << SUNXI_VE_ISP_CTRL_FORMAT_SHIFT);
    Wr(io, SUNXI_VE_ISP_STRIDE, (f->LumaStride >> 4) & 0xFFFu);
    Wr(io, SUNXI_VE_ISP_OUTPUT_SIZE, (Ceil8(s->Height) << 16) | Ceil8(s->Width));
    Wr(io, SUNXI_VE_ISP_SRC_Y_ADDR, (uint32_t)f->SrcY);
    Wr(io, SUNXI_VE_ISP_SRC_C_ADDR, (uint32_t)f->SrcC);

    /* AVC: interrupts, bitstream, frame and side buffers (h264_config_registers). */
    (void)SunxiVeEncAckIrq(io);
    Wr(io, SUNXI_VE_AVC_INT_CTRL, SUNXI_VE_AVC_INT_STATUS_MASK);
    SetBitstream(io, f->BsStart, f->BsEnd, f->BsOffset);
    /* Fixed QP per picture. No per-MB rate control or MAD output at
     * +0x9c. A733 init_classify_engine_ver2 0x152a0 disables this DMA,
     * h264_config_registers 0x1f570 supplies the minimum bit budget. */
    Wr(io, SUNXI_VE_AVC_RC_INIT, SUNXI_VE_AVC_MAD_DISABLE | 0x1900u);
    /* A733 h264_config_registers, single-reference branch at 0x1f874.
     * Y/C and the corresponding auxiliary surface must rotate together. */
    const uint32_t ry = (uint32_t)(f->RecY >> 8), rc = (uint32_t)(f->RecC >> 8);
    const uint32_t py = f->Predicted ? (uint32_t)(f->RefY >> 8) : ry;
    const uint32_t pc = f->Predicted ? (uint32_t)(f->RefC >> 8) : rc;
    Wr(io, SUNXI_VE_AVC_REC_Y, ry);  Wr(io, SUNXI_VE_AVC_REC_C, rc);
    Wr(io, SUNXI_VE_AVC_REF0_Y, py); Wr(io, SUNXI_VE_AVC_REF0_C, pc);
    Wr(io, SUNXI_VE_AVC_REF1_Y, ry); Wr(io, SUNXI_VE_AVC_REF1_C, rc);
    Wr(io, SUNXI_VE_AVC_SIDE_B8, (uint32_t)((f->Predicted ? f->RefSide : f->Side) >> 8));
    Wr(io, SUNXI_VE_AVC_SIDE_BC, (uint32_t)(f->Side >> 8));
    Wr(io, SUNXI_VE_AVC_SIDE_C8, (uint32_t)(f->Side >> 8));
    Wr(io, SUNXI_VE_AVC_LINE0, (uint32_t)(f->Line0 >> 8));
    Wr(io, SUNXI_VE_AVC_LINE1, (uint32_t)(f->Line1 >> 8));

    /* HwSliceHeader + SetH264RegVer2, one slice per frame. */
    uint32_t p0 = P0_HW_SLICE_HEADER | P0_FRAME_NUM(f->FrameNum) | P0_DEBLOCK_IDC(0);
    if (s->Cabac) p0 |= P0_ENTROPY_CABAC;
    if (f->Predicted) p0 |= P0_SLICE_TYPE_P;
    Wr(io, AVC_PARA0, p0);
    uint32_t p1 = P1_FIXED_QP(s->InitQp) | P1_T8X8_DISABLE;
    if (f->KeepReference) p1 |= P1_LEN_STRIDE(Mbs(s->Width));
    Wr(io, AVC_PARA1, p1);
    uint32_t p2 = P2_SLICE_HEIGHT(Mbs(s->Height)) | P2_NAL_REF_IDC(f->Predicted ? 2u : 3u);
    p2 |= ((2u * f->FrameNum) & 15u) << 16;  /* type 0 POC, four low bits */
    if (f->RefIsIntra) p2 |= 1u << 31;
    Wr(io, AVC_PARA2, p2);
    /* A733 SetH264RegVer2 0x7d90 and h264InitRegInfo 0x1bbfc. */
    Wr(io, SUNXI_VE_AVC_MV_INFO_ADDR, (uint32_t)(f->MvInfo >> 8));
    Wr(io, SUNXI_VE_AVC_ME_PARA, f->MvInfo ? 0u : SUNXI_VE_AVC_MV_INFO_DISABLE);

    Wr(io, SUNXI_VE_AVC_TRIGGER, SUNXI_VE_AVC_START_ENCODE);
    return true;
}

void SunxiVeEncResetTop(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;
    const uint32_t vcu = Rd(io, SUNXI_VE_ENC_TOP_VCU_CTRL);
    Wr(io, SUNXI_VE_ENC_TOP_VCU_CTRL, vcu | SUNXI_VE_ENC_TOP_VCU_PULSE);
    Wr(io, SUNXI_VE_ENC_TOP_VCU_CTRL, vcu & ~SUNXI_VE_ENC_TOP_VCU_PULSE);
}

uint32_t SunxiVeEncAckIrq(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    const uint32_t st = Rd(io, SUNXI_VE_AVC_INT_STATUS) & SUNXI_VE_AVC_INT_STATUS_MASK;
    if (st) Wr(io, SUNXI_VE_AVC_INT_STATUS, st);
    return st;
}

uint32_t SunxiVeEncBitstreamBytes(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return Rd(io, SUNXI_VE_AVC_BS_LEN_BITS) >> 3;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw_enc_hevc.h"

/* HEVC 7.3.2, single layer with no frame reordering. VE2 0x21320
 * uses 32x32 CTUs, QP deltas at 16x16 and one previous reference. */
#include "ve_enc_timing.h"

static void Profile(VE_NAL_BITS *b, uint8_t level)
{
    Put(b, 1u, 8u);             /* Main profile, main tier */
    Put(b, 0x60000000u, 32u);   /* compatible with Main and Main 10 */
    Put(b, 0u, 32u); Put(b, 0u, 16u);
    Put(b, level, 8u);
}

static void Ordering(VE_NAL_BITS *b)
{
    Put(b, 1u, 1u);
    Ue(b, 1u); Ue(b, 0u); Ue(b, 0u);
}

static void Sps(VE_NAL_BITS *b, uint32_t w, uint32_t h, uint8_t level, const VE_ENC_RATE *rate)
{
    const uint32_t cw = (w + 7u) & ~7u, ch = (h + 7u) & ~7u;
    Nal(b, 33);
    Put(b, 1u, 8u);            /* VPS 0, one sublayer, temporal nesting */
    Profile(b, level);
    Ue(b, 0u); Ue(b, 1u);      /* SPS 0, 4:2:0 */
    Ue(b, cw); Ue(b, ch);
    Put(b, cw != w || ch != h, 1u);
    if (cw != w || ch != h) {
        Ue(b, 0u); Ue(b, (cw-w)/2u); Ue(b, 0u); Ue(b, (ch-h)/2u);
    }
    Ue(b, 0u); Ue(b, 0u); Ue(b, 4u); /* 8-bit, eight POC bits */
    Ordering(b);
    Ue(b, 0u); Ue(b, 2u);      /* coding blocks 8..32 */
    Ue(b, 0u); Ue(b, 3u);      /* transforms 4..32 */
    Ue(b, 1u); Ue(b, 1u);
    Put(b, 2u, 4u);            /* scaling lists, AMP, SAO, PCM */
    /* Match the hardware's reference set numbering. The first 16
     * select POC-1, the final set is empty. */
    Ue(b, 17u);
    Ue(b, 1u); Ue(b, 0u); Ue(b, 0u); Put(b, 1u, 1u);
    for (unsigned i = 1; i < 16; ++i) Put(b, 0x39u, 6u);
    Put(b, 0u, 1u); Ue(b, 0u); Ue(b, 0u);
    Put(b, 3u, 3u); /* no LT, temporal MVP, smoothing */
    Put(b, rate != NULL, 1);
    if (rate) VeRateVui(b, rate, true);
    Put(b, 0, 1); /* no SPS extensions */
    End(b);
}

static void Pps(VE_NAL_BITS *b)
{
    Nal(b, 34);
    Ue(b, 0u); Ue(b, 0u);
    Put(b, 1u, 7u);            /* only cabac_init_present_flag */
    Ue(b, 0u); Ue(b, 0u); Ue(b, 0u);
    Put(b, 1u, 3u); Ue(b, 1u); /* CU QP delta enabled, depth 1 */
    Ue(b, 8u); Ue(b, 8u);      /* signed chroma offsets -4 */
    Put(b, 0u, 6u);            /* no weighted prediction, tiles or WPP */
    Put(b, 12u, 4u);           /* across slices, deblock enabled */
    Ue(b, 0u); Ue(b, 0u);
    Put(b, 0u, 2u); Ue(b, 0u); Put(b, 0u, 2u);
    End(b);
}

uint32_t SunxiVeEncHevcPrefix(uint8_t *dst, uint32_t capacity, uint32_t width,
                              uint32_t height, uint8_t levelIdc, const VE_ENC_RATE *rate, bool predicted)
{
    if (!dst || width < 16u || height < 16u || width > 3840u || height > 2160u ||
        ((width | height) & 1u) || (levelIdc != 150u && levelIdc != 186u)) return 0;
    VE_NAL_BITS b = {dst, capacity, 0, 0, 0, 0};
    if (predicted) {
        if (!rate || !rate->Bps) return 0;
        VeCbrSei(&b,rate,true,false);
        return b.length<=capacity ? b.length : 0;
    }
    Nal(&b, 32);
    Put(&b, 0x0c01ffffu, 32u);  /* VPS 0, base layer, one sublayer */
    Profile(&b, levelIdc);
    Ordering(&b);
    Put(&b, 0u, 6u); Ue(&b, 0u); Put(&b, 0u, 2u);
    End(&b);
    Sps(&b, width, height, levelIdc, rate);
    Pps(&b);
    if (rate && rate->Bps) VeCbrSei(&b,rate,true,true);
    return b.length <= capacity ? b.length : 0;
}

uint32_t SunxiVeEncHevcHeaders(uint8_t *dst, uint32_t capacity, uint32_t width,
                              uint32_t height, uint8_t levelIdc)
{
    return SunxiVeEncHevcPrefix(dst,capacity,width,height,levelIdc,NULL,false);
}

/* H265InitRcFrame: lambda = 0.57 * 2^((QP-12)/3), the cost of one bit
 * in the mode decision. In 1/64 units that is 2.28 * 2^(QP/3).
 * The table holds 2.28 * 2^(n/3) in Q16. The field has 18 bits. */
static uint32_t Lambda(uint32_t qp)
{
    static const uint32_t base[3] = {149422u, 188260u, 237193u};
    const uint64_t value = ((uint64_t)base[qp % 3u] << (qp / 3u)) >> 16;
    return value > 0x3ffffu ? 0x3ffffu : (uint32_t)value;
}

/* Square root of the lambda above, in 1/16 units. */
static uint32_t LambdaRoot(uint32_t lambda)
{
    uint32_t root = 0;
    for (uint32_t bit = 1u << 10; bit; bit >>= 1)
        if ((root + bit) * (root + bit) <= 4u * lambda) root += bit;
    return root;
}

/* Table 8-10 for 4:2:0, with the chroma offset of -4 from the PPS. */
static uint32_t ChromaQp(uint32_t qp)
{
    static const uint8_t table[14] = {29,30,31,32,33,33,34,34,35,35,36,36,37,37};
    qp = qp > 4u ? qp - 4u : 0u;
    return qp < 30u ? qp : qp > 43u ? qp - 6u : table[qp - 30u];
}

/* A733 VE2, 0x21320. The first independently decodable Main picture
 * uses the same ISP, DMA address units and interrupt as AVC. Trigger
 * bits [17:16] select the HEVC bit writer and slice engine. */
bool SunxiVeEncHevcWorkSizes(uint32_t width, uint32_t height, uint32_t sizes[3])
{
    if (!sizes || width < 16u || height < 16u || width > 3840u || height > 2160u ||
        ((width | height) & 1u)) return false;
    /* One row per 32x32 CTU row. The two tables have different
     * pitch alignments, independent of the linear NV12 input stride. */
    const uint32_t rows = (height + 31u) / 32u;
    sizes[0] = 500u + 12u * rows;
    sizes[1] = ((width + 511u) & ~511u) * rows;
    sizes[2] = ((width + 31u) & ~31u) * rows;
    return true;
}

static bool Ready(const SUNXI_VE_HW_IO *io)
{
    for (unsigned i = 0; i < 10000u; ++i)
        if (io->Read32(io->Context, SUNXI_VE_AVC_INT_STATUS) & SUNXI_VE_AVC_STATUS_PUTBITS_READY)
            return true;
    return false;
}

bool SunxiVeEncHevcStart(const SUNXI_VE_HW_IO *io, const SUNXI_VE_ENC_PICTURE *f,
                         const uint64_t work[5], const uint8_t *headers, uint32_t length)
{
    if (!io || !io->Read32 || !io->Write32 || !work || !headers || length > (f && f->Timed ? VE_ENC_PREFIX_MAX : 128u) || !SunxiVeEncPictureValid(f) ||
        !f->Line1 || f->LumaStride > 8192u ||
        !f->Seq.Cabac || (f->Timed ? !length : f->Predicted != (length == 0u)) || f->Predicted != (f->HevcPoc != 0u) || f->BsOffset) return false;
    const uint32_t w = f->Seq.Width, h = f->Seq.Height;
    uint32_t sizes[3];
    if (!SunxiVeEncHevcWorkSizes(w,h,sizes)) return false;
    for (unsigned i=0; i<3; ++i)
        if (!work[i] || work[i] > 0x100000000ull-sizes[i] || (work[i]&4095u)) return false;
    const bool pred = f->Predicted;
    if (pred && (!work[3] || !work[4] || ((work[3] | work[4]) & 4095u) ||
                 work[3]==work[1] || work[3] > 0x100000000ull-sizes[1] ||
                 work[4] > 0x100000000ull-SUNXI_VE_HEVC_CONTROL_BYTES(w,h))) return false;
    const uint32_t picture = pred ? 0x110u : 0x100u;
    const uint32_t cols8 = (w+7u)/8u, rows8 = (h+7u)/8u;
    const uint32_t pitch16 = f->LumaStride/16u;
    const uint32_t lengthStride = (w+767u)/768u;

#define REG(off,value) io->Write32(io->Context,SUNXI_VE_ENC_AVC+(off),(uint32_t)(value))
#define DMA(off,addr) REG(off,(addr)>>8)
    uint32_t top = io->Read32(io->Context,SUNXI_VE_ENC_TOP_CTRL);
    io->Write32(io->Context,SUNXI_VE_ENC_TOP_CTRL,(top & ~SUNXI_VE_ENC_TOP_MODE_ANY) | SUNXI_VE_ENC_TOP_MODE_AVC);
    REG(0x18,0x30000u);
    REG(0x14,7u);
    (void)SunxiVeEncAckIrq(io);
    io->Write32(io->Context,SUNXI_VE_ISP_SIZE,(cols8<<16)|rows8);
    io->Write32(io->Context,SUNXI_VE_ISP_SCALE,pitch16<<16);
    io->Write32(io->Context,SUNXI_VE_ISP_STRIDE,pitch16);
    io->Write32(io->Context,SUNXI_VE_ISP_OUTPUT_SIZE,(rows8<<16)|cols8);
    io->Write32(io->Context,SUNXI_VE_ISP_CTRL,SUNXI_VE_ISP_FMT_NV12<<SUNXI_VE_ISP_CTRL_FORMAT_SHIFT);
    io->Write32(io->Context,SUNXI_VE_ISP_SRC_Y_ADDR,(uint32_t)f->SrcY);
    io->Write32(io->Context,SUNXI_VE_ISP_SRC_C_ADDR,(uint32_t)f->SrcC);
    /* h265WriteReg. Fixed QP, one slice, SAO enabled, no ROI or tiles. */
    REG(0x18,0x30000u);
    REG(0x04,picture);
    /* A wide picture adapts its motion search to the CTUs per row. */
    const uint32_t ctus = (w+31u)/32u;
    const bool dynamic = pred && w >= 256u;
    REG(0x08,0x1c0000u | (lengthStride<<10) | (dynamic ? 0x100u : 0u) | f->Seq.InitQp);
    REG(0x10,pred ? (f->RefIsIntra ? 0x08400000u : 0x08000000u) : 0x08c00000u);
    REG(0x28,0); REG(0x2c,0x90066666u); REG(0x30,0); REG(0x34,0); REG(0x38,0);
    /* Cost weights in 1/32: intra 31, 29 and 27, merge 32 (stored less 5), skip and inter. */
    REG(0x74,(31u<<27) | (29u<<22) | (27u<<17) | (27u<<12) | (27u<<6) | 30u);
    REG(0x40,0x18000014u);
    REG(0x48,dynamic ? ctus*6u/10u<<16 | ctus/10u : 0u);
    REG(0x4c,dynamic ? ctus*32u/10u<<16 | ctus*26u/10u : 0u);
    const uint32_t lambda = Lambda(f->Seq.InitQp);
    REG(0x68,lambda); REG(0x6c,0x3cc80000u | LambdaRoot(lambda));
    REG(0x70,0xff000000u | Lambda(ChromaQp(f->Seq.InitQp)));
    REG(0x94,0xcu); REG(0xcc,0); REG(0x98,0);
    for (unsigned i=0; i<4u; ++i) { REG(0xd0+4*i,0); REG(0xe8+4*i,0); }
    REG(0x44,0x0c1e0084u);
    /* h265WriteAddr. The first bank is read. The second receives the reconstruction. */
    REG(0x88,0); DMA(0x80,f->BsStart); DMA(0x84,f->BsEnd-1u);
    REG(0x8c,(f->BsEnd-f->BsStart)<<3);
    DMA(0xa0,pred ? f->RefY : f->RecY);
    DMA(0xa4,pred ? f->RefC : f->RecC);
    DMA(0xb8,pred ? f->RefSide : f->Side);
    DMA(0xb0,f->RecY); DMA(0xb4,f->RecC); DMA(0xbc,f->Side);
    DMA(0x9c,work[0]); DMA(0xc0,f->Line0); DMA(0xc4,f->Line1);
    REG(0xfc,0); DMA(0x3c,pred ? work[4] : 0u);
    DMA(0x60,pred ? work[3] : work[1]); DMA(0x64,work[1]); REG(0xf8,0);
    DMA(0xa8,work[2]); REG(0xfc,0);
    /* IDR_W_RADL, PPS 0, I slice, SAO on both planes. The PPS base
     * is 26. Emit the signed slice_qp_delta used by the CABAC engine. */
    uint8_t slice[16];
    VE_NAL_BITS bits = {slice, sizeof(slice), 0, 0, 0, 0};
    if (pred) {
        Nal(&bits, 1);                  /* TRAIL_R */
        Put(&bits, 0x1au, 5u);          /* first slice, PPS 0, P */
        Put(&bits, f->HevcPoc, 8u);
        Put(&bits, 1u, 1u);             /* use the SPS short-term set */
        Put(&bits, (f->HevcPoc-1u)&15u, 5u);
        Put(&bits, 0x39u, 6u);          /* temporal MVP, SAO, one ref, CABAC, five merges */
    } else {
        Nal(&bits, 19);
        Put(&bits, 0xafu, 8u);
    }
    const uint32_t qp = f->Seq.InitQp;
    Ue(&bits, qp > 26u ? 2u*(qp-26u)-1u : 2u*(26u-qp));
    Put(&bits, 1u, 1u); /* slice_loop_filter_across_slices_enabled_flag */
    End(&bits);         /* byte_alignment() before CABAC */
    if (bits.length > sizeof(slice)) return false;
    REG(0x04,0x80000000u | picture); REG(0x18,0x30000u);
    for (unsigned i=0;i<length+bits.length;++i) {
        if (!Ready(io)) return false;
        REG(0x20,i<length ? headers[i] : slice[i-length]); REG(0x18,0x30801u);
    }
    if (!Ready(io)) return false;
    REG(0x04,picture);
    REG(0x18,0x30008u);
#undef DMA
#undef REG
    return true;
}

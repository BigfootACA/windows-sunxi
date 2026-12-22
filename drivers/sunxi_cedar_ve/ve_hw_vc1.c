/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw.h"

/*
 * VC-1 / WMV9 picture decoding on the VC-1 block of the A733 video engine
 * (VE+0x300, VE_MODE[3:0] = 2; ve_hw.h, section "VC-1"). Register facts from
 * out/ref/ve-notes/vc1-a733-programming.md (the notes), restated in our own
 * code; the order is the vendor's Vc1SetPictureInfoDecode (notes §2.1).
 *
 * The CPU (UMD) parses the picture header and decodes the bitplanes; the
 * engine is started at the macroblock layer. The VLD offset register takes
 * byte positions (the vendor clears its low three bits, notes §2.9), so the
 * window starts at the byte of StartBit and the bit reader consumes the rest.
 * Output and references: linear NV12 through the primary output, as H.264
 * (notes §7: NV12 code 4 from the shared output stage).
 */

#define VE_MAX_BITSTREAM    (16u * 1024u * 1024u)
#define VE_ADDR_LIMIT       0x100000000ULL
#define VE_BITS_POLLS       1000u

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

static uint32_t Vc1Mode(uint32_t quirks)
{
    /* = 0x0013_0402 on the A7Z (notes §1.2, IOCTL_SUNXI_VE_PROBE_VC1); never wider than 2048 */
    uint32_t mode = SUNXI_VE_MODE_ENGINE_VC1 | SUNXI_VE_MODE_DDR_BW_128 | SUNXI_VE_MODE_REC_WR_2MB;
    if (quirks & SUNXI_VE_QUIRK_MODE_BIT10) mode |= SUNXI_VE_MODE_BIT10;
    return mode;
}

static bool FrameOk(const SUNXI_VE_MPEG12_FRAME *f)
{
    return (f->LumaPhys & (SUNXI_VE_MPEG_OUT_ALIGN - 1u)) == 0u && (f->ChromaPhys & (SUNXI_VE_MPEG_OUT_ALIGN - 1u)) == 0u;
}

SUNXI_VE_SLICE_CHECK SunxiVeHwVc1CheckPicture(const SUNXI_VE_VC1_DESC *desc)
{
    if (!desc) return SunxiVeSliceBadArgument;
    const SUNXI_VE_VC1_PARAMS *p = &desc->Vc1;

    if (p->WidthInMbs == 0u || p->WidthInMbs > SUNXI_VE_VC1_MAX_MBS || p->HeightInMbs == 0u ||
        p->HeightInMbs > SUNXI_VE_MPEG_MAX_MBS) {
        return SunxiVeSliceUnsupported;
    }
    const uint32_t width = (uint32_t)p->WidthInMbs * 16u;
    const uint32_t height = (uint32_t)p->HeightInMbs * 16u;
    if (p->Width == 0u || p->Width > width || p->Width + 16u <= width || p->Height == 0u || p->Height > height ||
        p->Height + 16u <= height) {
        return SunxiVeSliceBadValue;
    }
    if ((p->Ephs & ~SUNXI_VE_VC1_EPHS_MASK) != 0u) return SunxiVeSliceBadValue;
    /* picture type: I, P, B, BI, skipped (notes §2.3) */
    if ((p->PicCtrl & 7u) > 4u) return SunxiVeSliceBadValue;

    if (desc->BitstreamPhys == 0ULL || desc->BitstreamBytes < 1u || desc->BitstreamBytes > VE_MAX_BITSTREAM) {
        return SunxiVeSliceBadArgument;
    }
    if (desc->StartBit >= desc->BitstreamBytes * 8u) return SunxiVeSliceBadValue;
    if ((desc->BitstreamPhys & 0xFULL) != 0ULL) return SunxiVeSliceBadAlignment;
    if (!Below(desc->BitstreamPhys, (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL, VE_ADDR_LIMIT)) {
        return SunxiVeSliceAddressAbove4G;
    }
    if ((desc->Pitch & 15u) != 0u || desc->Pitch < width || desc->Pitch > 0xFFF0u) return SunxiVeSliceBadValue;

    for (uint32_t i = 0u; i < SUNXI_VE_VC1_FRAMES; ++i) {
        const SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0ULL) continue;
        if (f->ChromaPhys == 0ULL) return SunxiVeSliceBadFrame;
        if (!FrameOk(f)) return SunxiVeSliceBadAlignment;
        if (!Below(f->LumaPhys, 1u, VE_ADDR_LIMIT) || !Below(f->ChromaPhys, 1u, VE_ADDR_LIMIT)) {
            return SunxiVeSliceAddressAbove4G;
        }
    }
    if (p->Frames[SUNXI_VE_VC1_CUR].LumaPhys == 0ULL) return SunxiVeSliceBadFrame;
    const uint32_t type = p->PicCtrl & 7u;
    if ((type == 1u || type == 4u) && p->Frames[SUNXI_VE_VC1_BWD].LumaPhys == 0ULL) return SunxiVeSliceBadFrame;
    if (type == 2u && (p->Frames[SUNXI_VE_VC1_FWD].LumaPhys == 0ULL || p->Frames[SUNXI_VE_VC1_BWD].LumaPhys == 0ULL)) {
        return SunxiVeSliceBadFrame;
    }

    if (p->AuxPhys == 0ULL) return SunxiVeSliceBadArgument;
    if ((p->AuxPhys & (SUNXI_VE_VC1_AUX_ALIGN - 1u)) != 0u) return SunxiVeSliceBadAlignment;
    if (!Below(p->AuxPhys, SUNXI_VE_VC1_AUX_BYTES, VE_ADDR_LIMIT)) return SunxiVeSliceAddressAbove4G;
    return SunxiVeSliceOk;
}

bool SunxiVeHwVc1PictureFits(const SUNXI_VE_VC1_DESC *desc, const SUNXI_VE_VC1_EXTENTS *ext)
{
    if (!desc || !ext) return false;
    const SUNXI_VE_VC1_PARAMS *p = &desc->Vc1;
    if (ext->Bitstream < (uint64_t)desc->BitstreamBytes + SUNXI_VE_MPEG_BITSTREAM_TAIL) return false;
    const uint64_t luma = (uint64_t)desc->Pitch * p->HeightInMbs * 16u;
    for (uint32_t i = 0u; i < SUNXI_VE_VC1_FRAMES; ++i) {
        if (p->Frames[i].LumaPhys == 0ULL) continue;
        if (ext->Frames[i].Luma < luma || ext->Frames[i].Chroma < luma / 2u) return false;
    }
    return ext->Aux >= SUNXI_VE_VC1_AUX_BYTES;
}

/* The bit reader: get n (1..32) bits, wait until it is idle (notes §2.9, §4: the vendor polls without a bound). */
static bool SkipBits(const SUNXI_VE_HW_IO *io, uint32_t n)
{
    Wr(io, SUNXI_VE_VC1_START_TYPE, (n << 8) | SUNXI_VE_VC1_CMD_GET_BITS);
    for (uint32_t i = 0u; i < VE_BITS_POLLS; ++i) {
        if ((Rd(io, SUNXI_VE_VC1_STATUS) & SUNXI_VE_VC1_STAT_BITS_BUSY) == 0u) return true;
    }
    return false;
}

bool SunxiVeHwVc1StartPicture(const SUNXI_VE_HW_IO *io, uint32_t quirks, const SUNXI_VE_VC1_DESC *desc)
{
    if (!io || !io->Read32 || !io->Write32 || !desc) return false;
    const SUNXI_VE_VC1_PARAMS *p = &desc->Vc1;
    const uint32_t rows = (uint32_t)p->HeightInMbs * 16u;

    /* ---- engine and output: linear NV12, as H.264 (ve_hw.c) ---- */
    Wr(io, SUNXI_VE_MODE, Vc1Mode(quirks));
    Wr(io, SUNXI_VE_PRIMARY_OUT_FMT,
       (Rd(io, SUNXI_VE_PRIMARY_OUT_FMT) & ~SUNXI_VE_PRIMARY_OUT_FMT_MASK) | SUNXI_VE_PRIMARY_OUT_FMT_NV12);
    Wr(io, SUNXI_VE_PRIMARY_CHROMA_LEN, desc->Pitch * rows / 4u);
    Wr(io, SUNXI_VE_PRIMARY_STRIDE, (desc->Pitch & 0xFFFFu) | ((desc->Pitch / 2u) << 16));

    /* ---- header registers in the vendor's order (notes §2.1 step 4) ---- */
    uint32_t ephs = p->Ephs & SUNXI_VE_VC1_EPHS_MASK;
    Wr(io, SUNXI_VE_VC1_EPHS, ephs);
    Wr(io, SUNXI_VE_VC1_PIC_CTRL, p->PicCtrl);
    Wr(io, SUNXI_VE_VC1_PIC_QP, p->PicQp);
    Wr(io, SUNXI_VE_VC1_PIC_MV, p->PicMv);
    Wr(io, SUNXI_VE_VC1_PIC_INTENCOMP, p->IntenComp);
    Wr(io, SUNXI_VE_VC1_ICB0, p->IcB0);
    Wr(io, SUNXI_VE_VC1_ICF0, p->IcF0);
    Wr(io, SUNXI_VE_VC1_PIC_INTERLACE, p->Interlace);
    Wr(io, SUNXI_VE_VC1_PICHDRLEN, 0u);
    Wr(io, SUNXI_VE_VC1_FSIZE, (((uint32_t)p->WidthInMbs & 0xFFu) << 8) | ((uint32_t)p->HeightInMbs & 0xFFu));
    Wr(io, SUNXI_VE_VC1_PICSIZE, (((uint32_t)p->Width & 0xFFFu) << 16) | ((uint32_t)p->Height & 0xFFFu));
    Wr(io, SUNXI_VE_VC1_DEC_CTRL, SUNXI_VE_VC1_CTRL_IRQ_MASK | SUNXI_VE_VC1_CTRL_MCRI_CACHE);

    /* ---- frames: a missing reference is the current picture (notes §2.8) ---- */
    const SUNXI_VE_MPEG12_FRAME *cur = &p->Frames[SUNXI_VE_VC1_CUR];
    const SUNXI_VE_MPEG12_FRAME *fwd = p->Frames[SUNXI_VE_VC1_FWD].LumaPhys ? &p->Frames[SUNXI_VE_VC1_FWD] : cur;
    const SUNXI_VE_MPEG12_FRAME *bwd = p->Frames[SUNXI_VE_VC1_BWD].LumaPhys ? &p->Frames[SUNXI_VE_VC1_BWD] : cur;
    Wr(io, SUNXI_VE_VC1_REC_LUMA, (uint32_t)cur->LumaPhys);
    Wr(io, SUNXI_VE_VC1_REC_CHROMA, (uint32_t)cur->ChromaPhys);
    Wr(io, SUNXI_VE_VC1_FWD_LUMA, (uint32_t)fwd->LumaPhys);
    Wr(io, SUNXI_VE_VC1_FWD_CHROMA, (uint32_t)fwd->ChromaPhys);
    Wr(io, SUNXI_VE_VC1_BWD_LUMA, (uint32_t)bwd->LumaPhys);
    Wr(io, SUNXI_VE_VC1_BWD_CHROMA, (uint32_t)bwd->ChromaPhys);

    /* ---- per-decoder buffers (notes §3.1) ---- */
    const uint32_t aux = (uint32_t)p->AuxPhys;
    Wr(io, SUNXI_VE_VC1_DCAC_ADDR, aux + SUNXI_VE_VC1_AUX_DCAC);
    Wr(io, SUNXI_VE_VC1_BITPLANE_ADDR, aux + SUNXI_VE_VC1_AUX_BITPLANE);
    Wr(io, SUNXI_VE_VC1_MVINFO_ADDR, aux + SUNXI_VE_VC1_AUX_MVINFO);

    /* ---- bitstream window from the byte of StartBit (notes §2.9) ---- */
    const uint32_t bs = (uint32_t)desc->BitstreamPhys;
    const uint32_t byteBits = desc->StartBit & ~7u;
    Wr(io, SUNXI_VE_VC1_VBV_END, bs + desc->BitstreamBytes - 1u);
    Wr(io, SUNXI_VE_VC1_VLD_OFFSET, byteBits);
    Wr(io, SUNXI_VE_VC1_VLD_LEN, desc->BitstreamBytes * 8u - byteBits);
    Wr(io, SUNXI_VE_VC1_VBV_BASE, (bs & 0x0FFFFFF0u) | (bs >> 28) | (7u << 28));    /* valid, last, first */
    Wr(io, SUNXI_VE_VC1_STATUS, SUNXI_VE_VC1_STAT_INT_MASK);
    Wr(io, SUNXI_VE_VC1_START_TYPE, SUNXI_VE_VC1_CMD_INIT_VLD);
    const uint32_t rest = desc->StartBit & 7u;
    if (rest && !SkipBits(io, rest)) return false;

    /* ---- go (notes §4) ---- */
    Wr(io, SUNXI_VE_VC1_START_TYPE, SUNXI_VE_VC1_CMD_DECODE);
    return true;
}

uint32_t SunxiVeHwVc1AckIrq(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    const uint32_t hit = Rd(io, SUNXI_VE_VC1_STATUS) & SUNXI_VE_VC1_STAT_INT_MASK;
    if (hit == 0u) return 0u;
    Wr(io, SUNXI_VE_VC1_DEC_CTRL, Rd(io, SUNXI_VE_VC1_DEC_CTRL) & ~SUNXI_VE_VC1_CTRL_IRQ_MASK);
    Wr(io, SUNXI_VE_VC1_STATUS, hit);
    return hit;
}

void SunxiVeHwVc1Quiesce(const SUNXI_VE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;
    Wr(io, SUNXI_VE_MODE, (Rd(io, SUNXI_VE_MODE) & ~SUNXI_VE_MODE_ENGINE_MASK) | SUNXI_VE_MODE_ENGINE_VC1);
    Wr(io, SUNXI_VE_VC1_DEC_CTRL, Rd(io, SUNXI_VE_VC1_DEC_CTRL) & ~SUNXI_VE_VC1_CTRL_IRQ_MASK);
    Wr(io, SUNXI_VE_VC1_STATUS, SUNXI_VE_VC1_STAT_INT_MASK);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the register layer against a model of the engine's register
 * file: plain registers, the table memory behind SRAM_OFFSET / SRAM_DATA
 * and a log of the trigger commands. It checks what is written where; it
 * cannot tell whether the engine decodes with it.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw.c test_ve_hw.c -o test_ve_hw && ./test_ve_hw
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];           /* 4 KiB of registers */
    uint8_t  sram[0x1000];
    uint32_t sramPtr;
    uint32_t triggers[64];
    uint32_t triggerCount;
    uint32_t busyReads;             /* STATUS reads that still show the bit reader busy */
    uint32_t writes;
    bool     ctrlWasArmedAtDecode;
    bool     statusClearedBeforeDecode;
} MOCK_VE;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_VE *m = (MOCK_VE *)ctx;
    assert((off & 3u) == 0u && off < 0x1000u);
    if (off == SUNXI_VE_H264_STATUS && m->busyReads != 0u) {
        m->busyReads--;
        return m->regs[off / 4u] | SUNXI_VE_H264_STAT_VLD_BUSY;
    }
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_VE *m = (MOCK_VE *)ctx;
    assert((off & 3u) == 0u && off < 0x1000u);
    m->writes++;
    switch (off) {
    case SUNXI_VE_H264_SRAM_OFFSET:
        assert(val < sizeof(m->sram) && (val & 3u) == 0u);
        m->sramPtr = val;
        return;
    case SUNXI_VE_H264_SRAM_DATA:
        assert(m->sramPtr + 4u <= sizeof(m->sram));
        memcpy(&m->sram[m->sramPtr], &val, 4u);
        m->sramPtr += 4u;
        return;
    case SUNXI_VE_H264_STATUS:
        m->regs[off / 4u] &= ~val;      /* write 1 to clear */
        m->statusClearedBeforeDecode = true;
        return;
    case SUNXI_VE_H264_TRIGGER:
        assert(m->triggerCount < 64u);
        m->triggers[m->triggerCount++] = val;
        if (val == SUNXI_VE_H264_TRIG_DECODE) {
            m->ctrlWasArmedAtDecode =
                (m->regs[SUNXI_VE_H264_CTRL / 4u] & SUNXI_VE_H264_CTRL_INT_MASK) == SUNXI_VE_H264_CTRL_INT_MASK;
        }
        return;
    default:
        m->regs[off / 4u] = val;
        return;
    }
}

static uint32_t Reg(const MOCK_VE *m, uint32_t off)
{
    return m->regs[off / 4u];
}

static uint32_t Sram(const MOCK_VE *m, uint32_t byteOffset)
{
    uint32_t v;
    memcpy(&v, &m->sram[byteOffset], 4u);
    return v;
}

/* A 1920x1088 progressive stream; slot 3 is being decoded, slots 0 and 1 are references. */
static void FillSlice(SUNXI_VE_SLICE_DESC *d)
{
    memset(d, 0, sizeof(*d));
    d->Codec = SunxiVeCodecH264;
    d->BitstreamPhys = 0x9ABCDE00ULL;
    d->BitstreamBytes = 1000u;
    d->SliceDataBitOffset = 8u + 70u;
    d->PicInfoPhys = 0x50000000ULL;
    d->NeighborPhys = 0x50100000ULL;

    SUNXI_VE_H264_PARAMS *p = &d->H264;
    p->PicWidthInMbs = 120u;
    p->PicHeightInMapUnits = 68u;
    p->ChromaFormatIdc = 1u;
    p->FrameMbsOnly = 1u;
    p->Direct8x8Inference = 1u;
    p->EntropyCodingMode = 1u;
    p->Transform8x8Mode = 1u;
    p->NumRefIdxL0DefaultActive = 3u;
    p->NumRefIdxL1DefaultActive = 1u;
    p->ChromaQpIndexOffset = -2;
    p->SecondChromaQpIndexOffset = 3;
    p->SliceType = 0u;                  /* P */
    p->NalRefIdc = 1u;
    p->FirstSliceOfPicture = 1u;
    p->CabacInitIdc = 2u;
    p->DisableDeblockingFilterIdc = 1u;
    p->SliceAlphaC0OffsetDiv2 = -1;
    p->SliceBetaOffsetDiv2 = 2;
    p->SliceQp = 30u;
    p->NumRefIdxL0Active = 2u;
    p->FirstMbInSlice = 120u * 5u + 7u;
    p->RefList[0][0] = (uint8_t)(1u << 1);
    p->RefList[0][1] = (uint8_t)(0u << 1);
    p->CurrentFrame = 3u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (i == 2u) continue;          /* an empty slot between filled ones */
        SUNXI_VE_H264_FRAME *f = &p->Frames[i];
        f->LumaPhys = 0x60000000ULL + 0x400000ULL * i;
        f->ChromaPhys = f->LumaPhys + 0x200000ULL;
        f->MvColPhys = 0x70000000ULL + 0x100000ULL * i;
        f->MvColFieldBytes = 0x20000u;
        f->TopFieldOrderCnt = (int32_t)(10u * i);
        f->BottomFieldOrderCnt = (int32_t)(10u * i + 1u);
        f->Structure = SUNXI_VE_H264_PIC_FRAME;
        f->TopIsReference = 1u;
        f->BottomIsReference = 1u;
    }
    p->Frames[3].TopFieldOrderCnt = -4;
}

static void TestVersion(void)
{
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };

    memset(&m, 0, sizeof(m));
    assert(SunxiVeHwReadVersion(&io) == 0ULL);              /* nothing answers */

    m.regs[SUNXI_VE_VERSION / 4u] = 0x16890001u;            /* an old part */
    assert(SunxiVeHwReadVersion(&io) == 0x1689ULL);

    memset(&m, 0, sizeof(m));
    m.regs[SUNXI_VE_VERSION / 4u] = 0x16670040u;            /* the value new parts show there */
    m.regs[SUNXI_VE_DEC_IP_VERSION / 4u] = 0xFFF33310u;     /* only 20 bits count */
    m.regs[SUNXI_VE_ENC_IP_VERSION / 4u] = 0x00021320u;
    assert(SunxiVeHwReadVersion(&io) == 0x0003331000021320ULL);

    memset(&m, 0xFF, sizeof(m.regs));                       /* an unclocked block */
    m.busyReads = 0u;
    assert(SunxiVeHwReadVersion(&io) == 0ULL);
}

static void TestReset(void)
{
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    memset(&m, 0, sizeof(m));
    m.regs[SUNXI_VE_PRIMARY_OUT_FMT / 4u] = 0x80000040u;
    m.regs[SUNXI_VE_BUF_CTRL / 4u] = 0x105u;
    m.regs[SUNXI_VE_H264_STATUS / 4u] = 0x7u;

    m.regs[SUNXI_VE_VCU_CTRL / 4u] = 0x1100u;

    SunxiVeHwReset(&io, SUNXI_VE_QUIRK_CTRL_BIT10, 1920u);
    assert(m.writes != 0u && Reg(&m, SUNXI_VE_VCU_CTRL) == 0x1100u);
    m.regs[SUNXI_VE_VCU_CTRL / 4u] = 0x1111u;               /* the pulse ends with both bits clear */
    SunxiVeHwReset(&io, SUNXI_VE_QUIRKS_DEFAULT, 1920u);
    assert(Reg(&m, SUNXI_VE_VCU_CTRL) == 0x1100u);
    assert(Reg(&m, SUNXI_VE_MODE) == 0x00130001u);
    assert(Reg(&m, SUNXI_VE_RESET) == 0u);
    assert(Reg(&m, SUNXI_VE_PRIMARY_OUT_FMT) == 0x80000000u);
    assert(Reg(&m, SUNXI_VE_BUF_CTRL) == 0x100u);
    assert(Reg(&m, SUNXI_VE_H264_CTRL) == SUNXI_VE_H264_CTRL_BIT10);
    assert(Reg(&m, SUNXI_VE_H264_STATUS) == 0u);

    SunxiVeHwReset(&io, SUNXI_VE_QUIRK_MODE_BIT10, 3840u);
    assert(Reg(&m, SUNXI_VE_MODE) == (0x00130001u | (1u << 21) | (1u << 10)));
    assert(Reg(&m, SUNXI_VE_H264_CTRL) == 0u);
    SunxiVeHwReset(&io, 0u, 4096u);
    assert(Reg(&m, SUNXI_VE_MODE) == (0x00130001u | (1u << 21) | (1u << 22)));

    /* The reset that leaves another block selected: MPEG (0), H.265 (4); OFF or out of range falls back to H.264. */
    SunxiVeHwResetEngine(&io, SUNXI_VE_QUIRK_MODE_BIT10, 352u, 0u);
    assert(Reg(&m, SUNXI_VE_MODE) == 0x00130400u && Reg(&m, SUNXI_VE_RESET) == 0u);
    SunxiVeHwResetEngine(&io, SUNXI_VE_QUIRK_MODE_BIT10, 352u, 4u);
    assert(Reg(&m, SUNXI_VE_MODE) == 0x00130404u);
    SunxiVeHwResetEngine(&io, 0u, 352u, 7u);
    assert(Reg(&m, SUNXI_VE_MODE) == 0x00130001u);
    SunxiVeHwResetEngine(&io, 0u, 352u, 0x10u);
    assert(Reg(&m, SUNXI_VE_MODE) == 0x00130001u);
}

static void TestSizes(void)
{
    SUNXI_VE_H264_BUFFER_SIZES s;
    SunxiVeHwH264BufferSizes(120u, 68u, true, true, &s);
    assert(s.PicInfoBytes >= 68u * 64u + 18u * 4096u && s.PicInfoBytes >= 0x20800u);
    assert(s.NeighborBytes == 0x8000u);
    assert(s.DeblockBytes >= 0x1740u + 120u * 192u);
    assert(s.IntraPredBytes >= 1920u * 10u);
    assert(s.MvColFieldBytes == 0x20000u);                  /* 34 * 120 * 32 = 130560, rounded up to 1 KiB */

    SunxiVeHwH264BufferSizes(240u, 68u, false, false, &s);  /* 3840 wide, interlaced */
    assert(s.PicInfoBytes >= 136u * 128u + 18u * 16384u);
    assert(s.MvColFieldBytes == 68u * 240u * 64u);
    assert((s.MvColFieldBytes & 1023u) == 0u);
}

static void TestCheck(void)
{
    SUNXI_VE_SLICE_DESC d;
    FillSlice(&d);
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    assert(SunxiVeHwCheckSlice(NULL) == SunxiVeSliceBadArgument);

    FillSlice(&d); d.Codec = SunxiVeCodecHevc;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceUnsupported);
    FillSlice(&d); d.H264.ChromaFormatIdc = 2u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceUnsupported);
    FillSlice(&d); d.H264.SliceType = 3u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceUnsupported);
    FillSlice(&d); d.H264.PicWidthInMbs = 257u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceUnsupported);

    /* addresses the engine cannot be given */
    FillSlice(&d); d.BitstreamPhys = 0x100000000ULL;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceAddressAbove4G);
    FillSlice(&d); d.BitstreamPhys = 0xFFFFFF00ULL; d.BitstreamBytes = 0x200u;  /* runs over 4 GiB */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceAddressAbove4G);
    FillSlice(&d); d.PicInfoPhys = 0x13FCF3000ULL;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceAddressAbove4G);
    FillSlice(&d); d.H264.Frames[1].ChromaPhys = 0x200000000ULL;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceAddressAbove4G);
    FillSlice(&d); d.H264.Frames[0].MvColPhys = 0xFFFFF000ULL; d.H264.Frames[0].MvColFieldBytes = 0x1000u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceAddressAbove4G);

    FillSlice(&d); d.BitstreamPhys += 8u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadAlignment);
    FillSlice(&d); d.NeighborPhys += 0x1000u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadAlignment);

    FillSlice(&d); d.BitstreamBytes = 0u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadArgument);
    FillSlice(&d); d.NeighborPhys = 0ULL;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadArgument);
    FillSlice(&d); d.H264.PicWidthInMbs = 240u;             /* 3840 wide needs the two line buffers */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadArgument);
    d.DeblockPhys = 0x51000000ULL; d.IntraPredPhys = 0x51100000ULL;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);

    /* syntax elements out of range */
    FillSlice(&d); d.SliceDataBitOffset = d.BitstreamBytes * 8u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.SliceDataBitOffset = 7u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.SliceQp = 52u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.ChromaQpIndexOffset = 13;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.SliceBetaOffsetDiv2 = -7;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.FieldPic = 1u;                    /* in a stream of frames only */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.FirstMbInSlice = 120u * 68u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.NumRefIdxL0Active = 0u;           /* a P slice without references */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.NumRefIdxL0Active = 33u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.H264.NumRefIdxL1DefaultActive = 0u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);

    /* frames */
    FillSlice(&d); d.H264.CurrentFrame = 2u;                /* the empty slot */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadFrame);
    FillSlice(&d); d.H264.CurrentFrame = 18u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadFrame);
    FillSlice(&d); d.H264.RefList[0][1] = (uint8_t)(2u << 1);
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadFrame);
    FillSlice(&d); d.H264.RefList[0][0] = (uint8_t)(18u << 1);
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadFrame);
    FillSlice(&d); d.H264.Frames[0].MvColPhys = 0ULL;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadFrame);
    FillSlice(&d); d.H264.RefList[0][5] = 0xFFu;            /* past the active count: not looked at */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);

    /* an I slice needs no lists, whatever the counts say */
    FillSlice(&d); d.H264.SliceType = 2u; d.H264.NumRefIdxL0Active = 0u; d.H264.RefList[0][0] = 0xFFu;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
}

/* Extents that are exactly enough for FillSlice's 1920x1088 stream. */
static void FillExtents(const SUNXI_VE_SLICE_DESC *d, SUNXI_VE_SLICE_EXTENTS *e)
{
    SUNXI_VE_H264_BUFFER_SIZES sz;
    SunxiVeHwH264BufferSizes(d->H264.PicWidthInMbs, d->H264.PicHeightInMapUnits, d->H264.FrameMbsOnly != 0u,
                             d->H264.Direct8x8Inference != 0u, &sz);
    memset(e, 0, sizeof(*e));
    e->Bitstream = d->BitstreamBytes + 64u;
    e->PicInfo = sz.PicInfoBytes;
    e->Neighbor = sz.NeighborBytes;
    e->Deblock = sz.DeblockBytes;
    e->IntraPred = sz.IntraPredBytes;
    for (uint32_t i = 0u; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        if (d->H264.Frames[i].LumaPhys == 0ULL) continue;
        e->Frames[i].Luma = 1920u * 1088u;
        e->Frames[i].Chroma = 1920u * 1088u / 2u;
        e->Frames[i].MvCol = (uint64_t)d->H264.Frames[i].MvColFieldBytes + sz.MvColFieldBytes;
    }
}

static void TestFits(void)
{
    SUNXI_VE_SLICE_DESC d;
    SUNXI_VE_SLICE_EXTENTS e;
    FillSlice(&d);
    FillExtents(&d, &e);
    assert(SunxiVeHwSliceFits(&d, &e));
    assert(!SunxiVeHwSliceFits(NULL, &e));
    assert(!SunxiVeHwSliceFits(&d, NULL));

    /* one byte short, each buffer in turn */
    FillExtents(&d, &e); e.Bitstream -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillExtents(&d, &e); e.PicInfo -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillExtents(&d, &e); e.Neighbor -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillExtents(&d, &e); e.Frames[0].Luma -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillExtents(&d, &e); e.Frames[1].Chroma -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillExtents(&d, &e); e.Frames[3].MvCol -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));

    /* an empty slot is not looked at; a filled one always is, referenced or not */
    FillExtents(&d, &e); e.Frames[2].Luma = 0u;
    assert(SunxiVeHwSliceFits(&d, &e));
    FillSlice(&d); d.H264.SliceType = 2u; d.H264.NumRefIdxL0Active = 0u;
    FillExtents(&d, &e); e.Frames[0].Luma = 16u;
    assert(!SunxiVeHwSliceFits(&d, &e));

    /* the work buffers that may be left out are checked only when given */
    FillSlice(&d);
    FillExtents(&d, &e); e.Deblock = 0u; e.IntraPred = 0u;
    assert(SunxiVeHwSliceFits(&d, &e));         /* DeblockPhys and IntraPredPhys are 0 */
    d.DeblockPhys = 0x50200000ULL;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillExtents(&d, &e);
    assert(SunxiVeHwSliceFits(&d, &e));
    d.IntraPredPhys = 0x50300000ULL; e.IntraPred -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));

    /* the second field of motion data starts MvColFieldBytes after the first: too close is refused */
    FillSlice(&d); d.H264.Frames[1].MvColFieldBytes = 0x1000u;
    FillExtents(&d, &e); e.Frames[1].MvCol = 0x100000u;
    assert(!SunxiVeHwSliceFits(&d, &e));

    /* a field stream has twice the rows, and wants motion data without direct_8x8_inference twice as large */
    FillSlice(&d); d.H264.FrameMbsOnly = 0u; d.H264.PicHeightInMapUnits = 34u;
    FillExtents(&d, &e);
    assert(SunxiVeHwSliceFits(&d, &e));
    d.H264.PicHeightInMapUnits = 35u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    FillSlice(&d); d.H264.Direct8x8Inference = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) d.H264.Frames[i].MvColFieldBytes = 0x40000u;
    FillExtents(&d, &e);
    assert(SunxiVeHwSliceFits(&d, &e));
    d.H264.Frames[0].MvColFieldBytes = 0x20000u;    /* 34 * 120 * 64 = 0x3FC00 a field */
    assert(!SunxiVeHwSliceFits(&d, &e));
}

/* ABI 2: rows of desc->Pitch bytes (0 = PicWidthInMbs * 16), checked, sized and programmed. */
static void TestPitch(void)
{
    SUNXI_VE_SLICE_DESC d;
    SUNXI_VE_SLICE_EXTENTS e;
    FillSlice(&d);
    assert(d.Pitch == 0u && SunxiVeHwSlicePitch(&d) == 1920u);
    assert(SunxiVeHwSlicePitch(NULL) == 0u);
    d.Pitch = 1920u; assert(SunxiVeHwSlicePitch(&d) == 1920u && SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    d.Pitch = 2048u; assert(SunxiVeHwSlicePitch(&d) == 2048u && SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    d.Pitch = 0xFFF0u; assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    d.Pitch = 1904u; assert(SunxiVeHwSlicePitch(&d) == 0u && SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    d.Pitch = 1928u; assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);    /* not a multiple of 16 */
    d.Pitch = 0x10000u; assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadValue);
    FillSlice(&d); d.Reserved = 1u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceBadArgument);

    /* the frames must hold Pitch * rows of luma and half of that of chroma */
    FillSlice(&d); d.Pitch = 2048u;
    FillExtents(&d, &e);
    assert(!SunxiVeHwSliceFits(&d, &e));
    for (uint32_t i = 0u; i < 4u; ++i) {
        e.Frames[i].Luma = 2048u * 1088u;
        e.Frames[i].Chroma = 2048u * 1088u / 2u;
    }
    assert(SunxiVeHwSliceFits(&d, &e));
    e.Frames[1].Chroma -= 1u;
    assert(!SunxiVeHwSliceFits(&d, &e));
    d.Pitch = 1904u;                                /* refused, also here */
    FillExtents(&d, &e);
    assert(!SunxiVeHwSliceFits(&d, &e));

    /* a 720-wide stream at a 768 pitch: the stride register and chroma length follow the pitch */
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    memset(&m, 0, sizeof(m));
    memset(m.sram, 0xEE, sizeof(m.sram));
    FillSlice(&d);
    d.H264.PicWidthInMbs = 45u;
    d.H264.PicHeightInMapUnits = 30u;
    d.H264.FirstMbInSlice = 0u;
    d.Pitch = 768u;
    SunxiVeHwReset(&io, SUNXI_VE_QUIRKS_DEFAULT, 0u);
    m.statusClearedBeforeDecode = false;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    assert(SunxiVeHwStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d));
    assert(Reg(&m, SUNXI_VE_PRIMARY_STRIDE) == (768u | (384u << 16)));
    assert(Reg(&m, SUNXI_VE_PRIMARY_CHROMA_LEN) == 768u * 480u / 4u);
    assert((Reg(&m, SUNXI_VE_H264_SPS) >> 8 & 0xFFu) == 44u);      /* the width in macroblocks stays 45 */
}

static void TestPSlice(void)
{
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    SUNXI_VE_SLICE_DESC d;
    memset(&m, 0, sizeof(m));
    memset(m.sram, 0xEE, sizeof(m.sram));
    FillSlice(&d);
    SunxiVeHwReset(&io, SUNXI_VE_QUIRKS_DEFAULT, 0u);
    m.statusClearedBeforeDecode = false;
    m.busyReads = 5u;                                       /* the bit reader takes a moment */
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    assert(SunxiVeHwStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d));

    assert(Reg(&m, SUNXI_VE_MODE) == 0x00130001u);
    assert(Reg(&m, SUNXI_VE_H264_PIC_INFO_BUF) == 0x50000000u);
    assert(Reg(&m, SUNXI_VE_H264_NEIGHBOR_BUF) == 0x50100000u);
    assert((Reg(&m, SUNXI_VE_BUF_CTRL) & 0xFu) == 0u);      /* 1920 wide: line buffers stay inside */

    /* untiled NV12, 1920x1088 */
    assert(Reg(&m, SUNXI_VE_PRIMARY_OUT_FMT) == (4u << 4));
    assert(Reg(&m, SUNXI_VE_PRIMARY_STRIDE) == (1920u | (960u << 16)));
    assert(Reg(&m, SUNXI_VE_PRIMARY_CHROMA_LEN) == 1920u * 1088u / 4u);
    assert(Reg(&m, SUNXI_VE_H264_OUTPUT_FRAME_IDX) == 3u);

    /* bitstream: address bits 31:28 move to the low nibble, flags on top */
    assert(Reg(&m, SUNXI_VE_H264_VLD_ADDR) == (0x0ABCDE00u | 0x9u | (7u << 28)));
    assert(Reg(&m, SUNXI_VE_H264_VLD_LEN) == 8000u);
    assert(Reg(&m, SUNXI_VE_H264_VLD_OFFSET) == 0u);
    assert(Reg(&m, SUNXI_VE_H264_VLD_END) == 0x9ABCDE00u + 1000u);

    /* load, skip 78 bits in steps of at most 32, decode */
    assert(m.triggerCount == 5u);
    assert(m.triggers[0] == SUNXI_VE_H264_TRIG_INIT_VLD);
    assert(m.triggers[1] == (SUNXI_VE_H264_TRIG_FLUSH_BITS | (32u << 8)));
    assert(m.triggers[2] == (SUNXI_VE_H264_TRIG_FLUSH_BITS | (32u << 8)));
    assert(m.triggers[3] == (SUNXI_VE_H264_TRIG_FLUSH_BITS | (14u << 8)));
    assert(m.triggers[4] == SUNXI_VE_H264_TRIG_DECODE);
    assert(m.ctrlWasArmedAtDecode && m.statusClearedBeforeDecode);
    assert(Reg(&m, SUNXI_VE_H264_CTRL) == (SUNXI_VE_H264_CTRL_BIT10 | 7u));

    /* parameter set and slice header fields */
    assert(Reg(&m, SUNXI_VE_H264_SPS) == ((1u << 19) | (1u << 18) | (1u << 16) | (119u << 8) | 67u));
    assert(Reg(&m, SUNXI_VE_H264_PPS) == ((1u << 15) | (2u << 10) | (0u << 5) | 1u));
    assert(Reg(&m, SUNXI_VE_H264_SHS) ==
           ((7u << 24) | (5u << 16) | (1u << 12) | (0u << 8) | (1u << 5) | 2u));
    assert(Reg(&m, SUNXI_VE_H264_SHS2) ==
           ((1u << 24) | (1u << 12) | (1u << 8) | (0xFu << 4) | 2u));
    assert(Reg(&m, SUNXI_VE_H264_SHS_QP) ==
           ((1u << 24) | (3u << 16) | (0x3Eu << 8) | 30u));

    /* frame list: slot 1 */
    const uint32_t s1 = SUNXI_VE_H264_SRAM_FRAMES + 32u;
    assert(Sram(&m, s1 + 0u) == 10u && Sram(&m, s1 + 4u) == 11u);
    assert(Sram(&m, s1 + 8u) == 0u);
    assert(Sram(&m, s1 + 12u) == 0x60400000u && Sram(&m, s1 + 16u) == 0x60600000u);
    assert(Sram(&m, s1 + 20u) == 0x70100000u && Sram(&m, s1 + 24u) == 0x70120000u);
    assert(Sram(&m, s1 + 28u) == 0u);
    /* the current picture's order count is negative; the empty slot and the unused ones are zeros */
    assert(Sram(&m, SUNXI_VE_H264_SRAM_FRAMES + 3u * 32u) == 0xFFFFFFFCu);
    for (uint32_t b = 0u; b < 32u; b += 4u) {
        assert(Sram(&m, SUNXI_VE_H264_SRAM_FRAMES + 2u * 32u + b) == 0u);
        assert(Sram(&m, SUNXI_VE_H264_SRAM_FRAMES + 17u * 32u + b) == 0u);
    }
    /* the frame list ends where list 0 begins */
    assert(SUNXI_VE_H264_SRAM_FRAMES + 18u * 32u == SUNXI_VE_H264_SRAM_REF_LIST0);

    /* list 0: slot 1, then slot 0; list 1 and the tables a P slice does not use are untouched */
    assert(Sram(&m, SUNXI_VE_H264_SRAM_REF_LIST0) == 0x00000002u);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_REF_LIST0 + 28u) == 0u);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_REF_LIST1 + 4u) == 0xEEEEEEEEu);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_WEIGHTS) == 0xEEEEEEEEu);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_SCALING_8X8_0) == 0xEEEEEEEEu);
}

static void TestBSliceWithTables(void)
{
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    SUNXI_VE_SLICE_DESC d;
    memset(&m, 0, sizeof(m));
    FillSlice(&d);
    SUNXI_VE_H264_PARAMS *p = &d.H264;

    /* interlaced MBAFF stream, B slice, explicit weights, scaling lists, 3840 wide */
    p->PicWidthInMbs = 240u;
    p->PicHeightInMapUnits = 68u;
    p->FrameMbsOnly = 0u;
    p->MbAdaptiveFrameField = 1u;
    d.DeblockPhys = 0x51000000ULL;
    d.IntraPredPhys = 0x51100000ULL;
    p->SliceType = 1u;
    p->FirstSliceOfPicture = 0u;
    p->DirectSpatialMvPred = 1u;
    p->WeightedBipredIdc = 1u;
    p->NumRefIdxL0Active = 1u;
    p->NumRefIdxL1Active = 2u;
    p->RefList[0][0] = (uint8_t)((0u << 1) | 1u);
    p->RefList[1][0] = (uint8_t)(1u << 1);
    p->RefList[1][1] = (uint8_t)((3u << 1) | 1u);
    p->FirstMbInSlice = 240u * 3u + 9u;
    p->UseWeightTable = 1u;
    p->LumaLog2WeightDenom = 5u;
    p->ChromaLog2WeightDenom = 2u;
    p->Weights[0][0].LumaWeight = -3;
    p->Weights[0][0].LumaOffset = 7;
    p->Weights[1][1].ChromaWeight[1] = 100;
    p->Weights[1][1].ChromaOffset[1] = -128;
    p->UseScalingLists = 1u;
    for (uint32_t i = 0u; i < 64u; ++i) {
        p->Scaling8x8[0][i] = (uint8_t)(i + 1u);
        p->Scaling8x8[1][i] = (uint8_t)(200u - i);
    }
    for (uint32_t k = 0u; k < 6u; ++k) {
        for (uint32_t i = 0u; i < 16u; ++i) p->Scaling4x4[k][i] = (uint8_t)(16u * k + i);
    }
    p->Frames[1].Structure = SUNXI_VE_H264_PIC_MBAFF;
    p->Frames[1].BottomIsReference = 0u;

    const uint32_t quirks = SUNXI_VE_QUIRK_FRAME_FIELD_FLAGS | SUNXI_VE_QUIRK_VLD_END_LAST_BYTE |
                            SUNXI_VE_QUIRK_MODE_BIT10 | SUNXI_VE_QUIRK_KEEP_SDROT;
    m.regs[SUNXI_VE_H264_SDROT_CTRL / 4u] = 0x1234u;
    m.regs[SUNXI_VE_H264_CUR_MB_NUM / 4u] = 99u;
    assert(SunxiVeHwCheckSlice(&d) == SunxiVeSliceOk);
    assert(SunxiVeHwStartSlice(&io, quirks, &d));

    assert(Reg(&m, SUNXI_VE_MODE) == (0x00130001u | (1u << 21) | (1u << 10)));
    assert(Reg(&m, SUNXI_VE_H264_SDROT_CTRL) == 0x1234u);   /* left alone */
    assert(Reg(&m, SUNXI_VE_H264_CUR_MB_NUM) == 99u);       /* not the first slice */
    assert((Reg(&m, SUNXI_VE_BUF_CTRL) & 0xFu) == 0x5u);
    assert(Reg(&m, SUNXI_VE_DBLK_BUF) == 0x51000000u && Reg(&m, SUNXI_VE_INTRAPRED_BUF) == 0x51100000u);
    assert(Reg(&m, SUNXI_VE_PRIMARY_STRIDE) == (3840u | (1920u << 16)));
    assert(Reg(&m, SUNXI_VE_PRIMARY_CHROMA_LEN) == 3840u * 2176u / 4u);
    assert(Reg(&m, SUNXI_VE_H264_VLD_END) == 0x9ABCDE00u + 999u);

    assert(Reg(&m, SUNXI_VE_H264_SPS) == ((1u << 19) | (1u << 17) | (1u << 16) | (239u << 8) | 67u));
    /* MBAFF: row 3 of pairs is row 6 of macroblocks */
    assert(Reg(&m, SUNXI_VE_H264_SHS) == ((9u << 24) | (6u << 16) | (1u << 12) | (1u << 8) | (1u << 2) | 2u));
    assert(Reg(&m, SUNXI_VE_H264_SHS2) == ((0u << 24) | (1u << 16) | (1u << 12) | (1u << 8) | (0xFu << 4) | 2u));
    assert((Reg(&m, SUNXI_VE_H264_SHS_QP) & (1u << 24)) == 0u);
    assert(Reg(&m, SUNXI_VE_H264_SHS_WP) == ((2u << 4) | 5u));

    /* weights: list 0 entry 0 as given, entry 1 (past the count) the default 1 << 5 */
    assert(Sram(&m, SUNXI_VE_H264_SRAM_WEIGHTS) == ((7u << 16) | 0x1FDu));
    assert(Sram(&m, SUNXI_VE_H264_SRAM_WEIGHTS + 4u) == 32u);
    /* chroma of list 0 starts after 32 luma words; default 1 << 2 */
    assert(Sram(&m, SUNXI_VE_H264_SRAM_WEIGHTS + 0x80u + 8u) == 4u);
    /* list 1, entry 1, second chroma component */
    const uint32_t l1 = SUNXI_VE_H264_SRAM_WEIGHTS + SUNXI_VE_H264_SRAM_WEIGHT_LIST;
    assert(Sram(&m, l1 + 0x80u + 8u * 1u + 4u) == ((0x180u << 16) | 100u));
    /* two lists end where nothing else begins yet */
    assert(l1 + SUNXI_VE_H264_SRAM_WEIGHT_LIST <= SUNXI_VE_H264_SRAM_FRAMES);

    assert(Sram(&m, SUNXI_VE_H264_SRAM_REF_LIST0) == 0x00000001u);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_REF_LIST1) == 0x00000702u);

    assert(Sram(&m, SUNXI_VE_H264_SRAM_SCALING_8X8_0) == 0x04030201u);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_SCALING_8X8_0 + 60u) == 0x403F3E3Du);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_SCALING_8X8_1) == 0xC5C6C7C8u);
    assert(Sram(&m, SUNXI_VE_H264_SRAM_SCALING_4X4 + 16u * 5u + 12u) == 0x5F5E5D5Cu);

    /* frame information with the vendor's field flags: slot 1 is MBAFF, its bottom field no reference */
    assert(Sram(&m, SUNXI_VE_H264_SRAM_FRAMES + 32u + 8u) == ((2u << 8) | (2u << 4)));
    assert(Sram(&m, SUNXI_VE_H264_SRAM_FRAMES + 8u) == 0u);
}

static void TestBitReaderStuck(void)
{
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    SUNXI_VE_SLICE_DESC d;
    memset(&m, 0, sizeof(m));
    FillSlice(&d);
    m.busyReads = 0xFFFFFFFFu;
    assert(!SunxiVeHwStartSlice(&io, 0u, &d));
    /* nothing was started */
    for (uint32_t i = 0u; i < m.triggerCount; ++i) assert(m.triggers[i] != SUNXI_VE_H264_TRIG_DECODE);
}

static void TestIrq(void)
{
    MOCK_VE m;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    memset(&m, 0, sizeof(m));
    m.regs[SUNXI_VE_H264_CTRL / 4u] = SUNXI_VE_H264_CTRL_BIT10 | 7u;

    assert(SunxiVeHwAckIrq(&io) == 0u);                     /* somebody else's interrupt */
    assert(Reg(&m, SUNXI_VE_H264_CTRL) == (SUNXI_VE_H264_CTRL_BIT10 | 7u));

    m.regs[SUNXI_VE_H264_STATUS / 4u] = SUNXI_VE_H264_STAT_SLICE_DONE | (1u << 12);
    assert(SunxiVeHwAckIrq(&io) == SUNXI_VE_H264_STAT_SLICE_DONE);
    assert(Reg(&m, SUNXI_VE_H264_CTRL) == SUNXI_VE_H264_CTRL_BIT10);    /* interrupts off, the rest kept */
    assert(Reg(&m, SUNXI_VE_H264_STATUS) == (1u << 12));

    m.regs[SUNXI_VE_H264_STATUS / 4u] = SUNXI_VE_H264_STAT_ERROR | SUNXI_VE_H264_STAT_DATA_REQ;
    assert(SunxiVeHwAckIrq(&io) == (SUNXI_VE_H264_STAT_ERROR | SUNXI_VE_H264_STAT_DATA_REQ));

    m.regs[SUNXI_VE_H264_CUR_MB_NUM / 4u] = 8160u;
    assert(SunxiVeHwDecodedMbs(&io) == 8160u);
}

int main(void)
{
    TestVersion();
    TestReset();
    TestSizes();
    TestCheck();
    TestFits();
    TestPitch();
    TestPSlice();
    TestBSliceWithTables();
    TestBitReaderStuck();
    TestIrq();
    printf("test_ve_hw PASS\n");
    return 0;
}

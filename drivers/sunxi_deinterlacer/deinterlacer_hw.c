/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A733 DI 3.x register programming. Plain C: the driver and the host tests
 * (test_deinterlacer_hw.c) build it. Register facts: deinterlacer_hw.h, cited [R]/[C]/[L]/[A]
 * with line numbers of radxa/allwinner-bsp 65cfe558 drivers/di/drv_div3x.
 */
#include "deinterlacer_hw.h"

static uint32_t R(const SUNXI_DEINTERLACER_HW_IO *io, uint32_t off)
{
    return io->Read32(io->Ctx, off);
}

static void W(const SUNXI_DEINTERLACER_HW_IO *io, uint32_t off, uint32_t val)
{
    io->Write32(io->Ctx, off, val);
}

uint32_t SunxiDeinterlacerHwMdPitch(uint32_t width)
{
    /* 2 bits of motion flag per pixel, the line padded to 32 bytes [L:56-66]. */
    const uint32_t bits = width * 2u;
    return ((bits + 255u) & ~255u) / 8u;
}

uint64_t SunxiDeinterlacerHwMdBytes(uint32_t width, uint32_t height, uint32_t mode)
{
    if (mode != SunxiDeinterlacerHwMotion1 && mode != SunxiDeinterlacerHwMotion2 &&
        mode != SunxiDeinterlacerHwTnrOnly) return 0;
    /* Two bits per pixel for DIT. Only TNR-only uses the BSP's larger
     * one-byte-per-pixel reserve [L:56-75]. Keep the line padding. */
    uint32_t pitch = SunxiDeinterlacerHwMdPitch(width);
    if (mode == SunxiDeinterlacerHwTnrOnly && pitch < width) pitch = width;
    return (uint64_t)pitch * height;
}

uint32_t SunxiDeinterlacerHwHwFormat(uint32_t format)
{
    /* [C:68-89] */
    switch (format) {
    case SunxiDeinterlacerFmtNv12:
    case SunxiDeinterlacerFmtNv21:
        return SUNXI_DEINTERLACER_HWFMT_YUV420SP;
    case SunxiDeinterlacerFmtYuv422p:
        return SUNXI_DEINTERLACER_HWFMT_YUV422P;
    case SunxiDeinterlacerFmtYuv420p:
    default:
        return SUNXI_DEINTERLACER_HWFMT_YUV420P;
    }
}

uint32_t SunxiDeinterlacerHwPlanes(uint32_t format)
{
    switch (format) {
    case SunxiDeinterlacerFmtNv12:
    case SunxiDeinterlacerFmtNv21:
        return 2u;
    case SunxiDeinterlacerFmtYuv420p:
    case SunxiDeinterlacerFmtYuv422p:
        return 3u;
    default:
        return 0u;
    }
}

void SunxiDeinterlacerHwReset(const SUNXI_DEINTERLACER_HW_IO *io)
{
    /* Reset bit set, 1 us, cleared [C:1219-1228]. */
    W(io, SUNXI_DEINTERLACER_RESET, SUNXI_DEINTERLACER_RESET_BIT);
    if (io->StallUs) io->StallUs(io->Ctx, 1u);
    W(io, SUNXI_DEINTERLACER_RESET, 0u);
}

uint32_t SunxiDeinterlacerHwReadVersion(const SUNXI_DEINTERLACER_HW_IO *io)
{
    return R(io, SUNXI_DEINTERLACER_IP_VERSION);
}

uint32_t SunxiDeinterlacerHwReadFunctions(const SUNXI_DEINTERLACER_HW_IO *io)
{
    return R(io, SUNXI_DEINTERLACER_FUNC_VSN);
}

static bool UsesMd(uint32_t mode)
{
    return mode == SunxiDeinterlacerHwMotion1 || mode == SunxiDeinterlacerHwMotion2 || mode == SunxiDeinterlacerHwTnrOnly;
}

static uint32_t Window(uint32_t size)
{
    /* first | (last << 16); the window is the whole picture [C:506-507]. */
    return (size - 1u) << 16;
}

void SunxiDeinterlacerHwApplyFixed(const SUNXI_DEINTERLACER_HW_IO *io, const SUNXI_DEINTERLACER_HW_JOB *job)
{
    const bool md = UsesMd(job->Mode);
    uint32_t v;

    /* Functions [C:985-994]. */
    v = 0u;
    if (job->Mode != SunxiDeinterlacerHwTnrOnly) v |= SUNXI_DEINTERLACER_FUNC_DIT;
    if (md) v |= SUNXI_DEINTERLACER_FUNC_MD;
    if (job->Tnr) v |= SUNXI_DEINTERLACER_FUNC_TNR;
    if (job->Fmd) v |= SUNXI_DEINTERLACER_FUNC_FMD;
    W(io, SUNXI_DEINTERLACER_FUNC_EN, v);

    /* Size, minus one, 11 bits each [C:996-998]. */
    W(io, SUNXI_DEINTERLACER_SIZE, ((job->Width - 1u) & 0x7FFu) | (((job->Height - 1u) & 0x7FFu) << 16));

    /* Motion flag pitch and the DMA channels in use [C:1000-1022]. */
    W(io, SUNXI_DEINTERLACER_FLAG_PITCH, md ? job->MdPitch : 0u);
    v = SUNXI_DEINTERLACER_DMA_MCLK_GATE;
    if (md) v |= SUNXI_DEINTERLACER_DMA_FR | SUNXI_DEINTERLACER_DMA_FW;
    if (job->In[SUNXI_DEINTERLACER_SLOT_C].Addr[0]) v |= SUNXI_DEINTERLACER_DMA_C;
    if (job->In[SUNXI_DEINTERLACER_SLOT_P].Addr[0]) v |= SUNXI_DEINTERLACER_DMA_P;
    if (job->In[SUNXI_DEINTERLACER_SLOT_DI].Addr[0]) v |= SUNXI_DEINTERLACER_DMA_DI;
    if (job->Out[0].Addr[0]) v |= SUNXI_DEINTERLACER_DMA_W0;
    if (job->Out[1].Addr[0]) v |= SUNXI_DEINTERLACER_DMA_W1;
    /*
     * The BSP opens the TNR write channel whenever its mode has a TNR slot,
     * TNR on or not; here only with TNR on (an address is then set).
     */
    if (job->Tnr && job->TnrOut.Addr[0]) v |= SUNXI_DEINTERLACER_DMA_TNRW;
    W(io, SUNXI_DEINTERLACER_DMA_CTL, v);

    /* Motion detection parameters (MD 3.2 default) [C:1025-1028]. */
    W(io, SUNXI_DEINTERLACER_MD_PARA, 0x21360C04u);

    /* Interpolation [C:1031-1060]. */
    v = R(io, SUNXI_DEINTERLACER_DIT_SETTING) & 0x700u;
    v |= SUNXI_DEINTERLACER_DIT_DIAG_INTP;
    switch (job->Mode) {
    case SunxiDeinterlacerHwMotion1:
    case SunxiDeinterlacerHwMotion2:
        v |= SUNXI_DEINTERLACER_DIT_LUMA_MOTION | SUNXI_DEINTERLACER_DIT_LUMA_BLEND | SUNXI_DEINTERLACER_DIT_CHROMA_MOTION;
        if (job->Mode == SunxiDeinterlacerHwMotion2) v |= SUNXI_DEINTERLACER_DIT_CHROMA_BLEND;
        break;
    case SunxiDeinterlacerHwBob:
        /* Motion adaptive without motion flags: every pixel moves, the field is interpolated. */
        v |= SUNXI_DEINTERLACER_DIT_LUMA_MOTION | SUNXI_DEINTERLACER_DIT_CHROMA_MOTION;
        break;
    default:
        break;
    }
    if (job->Mode == SunxiDeinterlacerHwMotion2) {
        v &= ~SUNXI_DEINTERLACER_DIT_ONE_FRAME;
    } else {
        v &= ~SUNXI_DEINTERLACER_DIT_CHROMA_BLEND;
        v |= SUNXI_DEINTERLACER_DIT_ONE_FRAME;
    }
    v |= SUNXI_DEINTERLACER_DIT_DEMO_WINDOWS;
    W(io, SUNXI_DEINTERLACER_DIT_SETTING, v);
    W(io, SUNXI_DEINTERLACER_DIT_CHR_PARA0, 0x30058000u);
    W(io, SUNXI_DEINTERLACER_DIT_CHR_PARA1, 0x04300000u);
    W(io, SUNXI_DEINTERLACER_DIT_INTRA_PARA, 0x514240ACu);
    W(io, SUNXI_DEINTERLACER_DIT_INTER_PARA, 0x22000000u);

    /* Film mode detection, 8x8 VOF blocks; VOF only in the two-output mode [C:1072-1102]. */
    W(io, SUNXI_DEINTERLACER_FMD_GLB, job->Mode == SunxiDeinterlacerHwMotion2 ? SUNXI_DEINTERLACER_FMD_GLB_VOF_EN : 0u);
    W(io, SUNXI_DEINTERLACER_FMD_DIFF_TH0, 0xFF03FF00u);
    W(io, SUNXI_DEINTERLACER_FMD_DIFF_TH1, 0x0003FF00u);
    W(io, SUNXI_DEINTERLACER_FMD_DIFF_TH2, 0x0220FF00u);
    W(io, SUNXI_DEINTERLACER_FMD_FEAT_TH0, 0x05200405u);
    W(io, SUNXI_DEINTERLACER_FMD_FEAT_TH1, 0x030100C0u);
    W(io, SUNXI_DEINTERLACER_FMD_FEAT_TH2, 0x00020609u);
    W(io, SUNXI_DEINTERLACER_FMD_MOT_TH, 0x02090010u);
    W(io, SUNXI_DEINTERLACER_FMD_TEXT_TH, 0x000000C0u);
    W(io, SUNXI_DEINTERLACER_FMD_BLK_TH, 0x00151508u);
    {
        /* Row thresholds scale with the picture against 720 x 480 [C:1096-1102]. */
        const uint64_t area = (uint64_t)job->Width * job->Height;
        const uint32_t video = (uint32_t)(3u * area / (720u * 480u)) & 0xFFu;
        const uint32_t text = (uint32_t)(2u * area / (720u * 480u)) & 0xFFu;
        W(io, SUNXI_DEINTERLACER_FMD_ROW_TH, video | (text << 8) | (60u << 16));
    }

    /* Temporal noise reduction [C:1104-1128]. */
    W(io, SUNXI_DEINTERLACER_TNR_STRENGTH, 0x003A3A3Au);
    W(io, SUNXI_DEINTERLACER_TNR_DARK_TH, 0x00010101u);
    W(io, SUNXI_DEINTERLACER_TNR_DARK_PROTECT, 0x00030303u);
    W(io, SUNXI_DEINTERLACER_TNR_DARK_PARA_Y, 0x01000100u);
    W(io, SUNXI_DEINTERLACER_TNR_DARK_PARA_U, 0x01000100u);
    W(io, SUNXI_DEINTERLACER_TNR_DARK_PARA_V, 0x01000100u);
    W(io, SUNXI_DEINTERLACER_TNR_FTH_DETECT, 0x00640101u);
    W(io, SUNXI_DEINTERLACER_TNR_DT_FILTER, 0x0040000Fu);
    W(io, SUNXI_DEINTERLACER_TNR_WEIGHT_LBOUND, 0x3F201610u);
    W(io, SUNXI_DEINTERLACER_TNR_ABN_DETECT, 0x00780101u);
    W(io, SUNXI_DEINTERLACER_TNR_TH_SUM, 0u);
    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_TNR_SUM_COUNT; ++i) W(io, SUNXI_DEINTERLACER_TNR_SUM_FIRST + 4u * i, 0u);
    W(io, SUNXI_DEINTERLACER_TNR_TH_DARK_DTH, 0x00000202u);
    W(io, SUNXI_DEINTERLACER_TNR_RANDOM_CFG, 0x02031C01u);
    W(io, SUNXI_DEINTERLACER_TNR_RANDOM_GEN, 0u);
    W(io, SUNXI_DEINTERLACER_TNR_MD_RESULT, 0u);
}

/* Low 32 bits in laddr[0..2], bits 39:32 in haddr bytes 0..2 [C:91-116]. */
static void WriteAddr(const SUNXI_DEINTERLACER_HW_IO *io, uint32_t base, const uint64_t a[3])
{
    W(io, base + 0u, (uint32_t)a[0]);
    W(io, base + 4u, (uint32_t)a[1]);
    W(io, base + 8u, (uint32_t)a[2]);
    W(io, base + 12u, (uint32_t)((a[0] >> 32) & 0xFFu) | ((uint32_t)((a[1] >> 32) & 0xFFu) << 8) |
                      ((uint32_t)((a[2] >> 32) & 0xFFu) << 16));
}

static void ChromaAddrs(const SUNXI_DEINTERLACER_HW_SURFACE *s, uint64_t a[3])
{
    a[0] = s->Addr[0];
    /* DI301 uses Y, Cr, Cb register order for planar 4:2:0. Keep
     * the public Y, Cb, Cr layout on both sides of the engine. */
    const bool yv12 = s->Format == SunxiDeinterlacerFmtYuv420p;
    a[1] = s->Addr[yv12 ? 2 : 1];
    a[2] = SunxiDeinterlacerHwPlanes(s->Format) == 3u ? s->Addr[yv12 ? 1 : 2] : 0u;
}

/*
 * An input frame is read as two fields: the top field from the plane
 * addresses, the bottom one a line further, both with twice the line
 * pitch [C:201-233, 351-385].
 */
static void WriteInput(const SUNXI_DEINTERLACER_HW_IO *io, uint32_t slot,
                       const SUNXI_DEINTERLACER_HW_SURFACE *even,
                       const SUNXI_DEINTERLACER_HW_SURFACE *odd)
{
    uint64_t top[3], bot[3];
    ChromaAddrs(even, top);
    ChromaAddrs(odd, bot);
    bot[0] += odd->Pitch[0];
    if (bot[1]) bot[1] += odd->Pitch[1];
    if (bot[2]) bot[2] += odd->Pitch[1];
    WriteAddr(io, SUNXI_DEINTERLACER_IN_ADDR(slot, 0u), top);
    WriteAddr(io, SUNXI_DEINTERLACER_IN_ADDR(slot, 1u), bot);
}

void SunxiDeinterlacerHwApplyJob(const SUNXI_DEINTERLACER_HW_IO *io, const SUNXI_DEINTERLACER_HW_JOB *job)
{
    uint32_t fmt = 0u, f01[3] = { 0u, 0u, 0u };
    bool uv = false, anySemi = false;

    /* DI301 produces the second field of slot DI then the first field
     * of slot P. Advance the three-slot window by one field to put
     * both outputs on Current. Repeat the final lookahead field at
     * the far edge. TNR keeps its own unshifted frame history. */
    const bool center = job->Mode == SunxiDeinterlacerHwMotion2 && !job->Tnr;
    /* Field order; in bob mode the base field flips it [C:467-474]. */
    {
        uint32_t tff = job->TopFieldFirst ? 1u : 0u;
        if (center) tff ^= 1u;
        if (job->Mode == SunxiDeinterlacerHwBob) tff ^= (job->BaseField ? 1u : 0u);
        W(io, SUNXI_DEINTERLACER_FIELD_ORDER, tff ? 0u : 1u);
    }

    /* Motion flags of the previous job in, of this one out [C:417-432]. */
    if (UsesMd(job->Mode)) {
        W(io, SUNXI_DEINTERLACER_IN_FLAG_LADDR, (uint32_t)job->MdIn);
        W(io, SUNXI_DEINTERLACER_OUT_FLAG_LADDR, (uint32_t)job->MdOut);
        W(io, SUNXI_DEINTERLACER_FLAG_HADDR, (uint32_t)((job->MdIn >> 32) & 0xFFu) | ((uint32_t)((job->MdOut >> 32) & 0xFFu) << 8));
    }

    /* Inputs: format, field pitches, addresses [C:346-385]. */
    for (uint32_t slot = 0u; slot < 3u; ++slot) {
        const SUNXI_DEINTERLACER_HW_SURFACE *s = &job->In[slot];
        if (!s->Addr[0]) continue;
        fmt |= SunxiDeinterlacerHwHwFormat(s->Format) << SUNXI_DEINTERLACER_FMT_IN_SHIFT(slot);
        if (s->Format == SunxiDeinterlacerFmtNv12 || s->Format == SunxiDeinterlacerFmtNv21) {
            anySemi = true;
            uv = (s->Format == SunxiDeinterlacerFmtNv12);
        }
        const uint32_t p[3] = { s->Pitch[0] * 2u, s->Pitch[1] * 2u, s->Pitch[1] * 2u };
        for (uint32_t i = 0u; i < 3u; ++i) {
            if (slot == SUNXI_DEINTERLACER_SLOT_DI) f01[i] |= p[i] & 0xFFFFu;
            else if (slot == SUNXI_DEINTERLACER_SLOT_P) f01[i] |= (p[i] & 0xFFFFu) << 16;
            else W(io, SUNXI_DEINTERLACER_IN_F2_PITCH(i), p[i] & 0xFFFFu);
        }
        const SUNXI_DEINTERLACER_HW_SURFACE *next = center && slot < 2u ? &job->In[slot + 1u] : s;
        WriteInput(io, slot, job->TopFieldFirst ? next : s, job->TopFieldFirst ? s : next);
    }
    for (uint32_t i = 0u; i < 3u; ++i) W(io, SUNXI_DEINTERLACER_IN_F01_PITCH(i), f01[i]);

    /*
     * DIT outputs: one format and one set of pitches for both [C:387-403],
     * so the two outputs must share them (deinterlacer_validate.c checks).
     */
    for (uint32_t n = 0u; n < 2u; ++n) {
        const SUNXI_DEINTERLACER_HW_SURFACE *s = &job->Out[n];
        uint64_t a[3];
        if (!s->Addr[0]) continue;
        fmt &= ~(3u << SUNXI_DEINTERLACER_FMT_DIT_SHIFT);
        fmt |= SunxiDeinterlacerHwHwFormat(s->Format) << SUNXI_DEINTERLACER_FMT_DIT_SHIFT;
        if (s->Format == SunxiDeinterlacerFmtNv12 || s->Format == SunxiDeinterlacerFmtNv21) {
            anySemi = true;
            uv = (s->Format == SunxiDeinterlacerFmtNv12);
        }
        W(io, SUNXI_DEINTERLACER_OUT_DIT_PITCH(0), s->Pitch[0] & 0xFFFFu);
        W(io, SUNXI_DEINTERLACER_OUT_DIT_PITCH(1), s->Pitch[1] & 0xFFFFu);
        W(io, SUNXI_DEINTERLACER_OUT_DIT_PITCH(2), s->Pitch[1] & 0xFFFFu);
        ChromaAddrs(s, a);
        WriteAddr(io, SUNXI_DEINTERLACER_OUT_DIT_ADDR(n), a);
    }

    /* TNR output, planar only [C:405-412, L:562-591]. */
    if (job->Tnr && job->TnrOut.Addr[0]) {
        const SUNXI_DEINTERLACER_HW_SURFACE *s = &job->TnrOut;
        uint64_t a[3];
        fmt |= SunxiDeinterlacerHwHwFormat(s->Format) << SUNXI_DEINTERLACER_FMT_TNR_SHIFT;
        W(io, SUNXI_DEINTERLACER_OUT_TNR_PITCH(0), s->Pitch[0] & 0xFFFFu);
        W(io, SUNXI_DEINTERLACER_OUT_TNR_PITCH(1), s->Pitch[1] & 0xFFFFu);
        W(io, SUNXI_DEINTERLACER_OUT_TNR_PITCH(2), s->Pitch[1] & 0xFFFFu);
        ChromaAddrs(s, a);
        WriteAddr(io, SUNXI_DEINTERLACER_OUT_TNR_ADDR, a);
    }

    /* One chroma order for every semi-planar surface [R:159]. */
    if (anySemi && uv) fmt |= SUNXI_DEINTERLACER_FMT_UVSEQ_UV;
    W(io, SUNXI_DEINTERLACER_FMT, fmt);

    /* Processing and demo windows: the whole picture [C:488-509, 515-575, 637-745]. */
    {
        const uint32_t h = Window(job->Width), v = Window(job->Height);
        W(io, SUNXI_DEINTERLACER_MD_CROPH, h);
        W(io, SUNXI_DEINTERLACER_MD_CROPV, v);
        W(io, SUNXI_DEINTERLACER_DIT_CROPH, h);
        W(io, SUNXI_DEINTERLACER_DIT_CROPV, v);
        W(io, SUNXI_DEINTERLACER_DIT_DEMOH, h);
        W(io, SUNXI_DEINTERLACER_DIT_DEMOV, v);
        W(io, SUNXI_DEINTERLACER_FMD_CROPH, h);
        W(io, SUNXI_DEINTERLACER_FMD_CROPV, v);
        W(io, SUNXI_DEINTERLACER_TNR_CROPH, h);
        W(io, SUNXI_DEINTERLACER_TNR_CROPV, v);
        W(io, SUNXI_DEINTERLACER_TNR_DEMOH, h);
        W(io, SUNXI_DEINTERLACER_TNR_DEMOV, v);
    }

    /* Field weave (film mode): off unless the job asks; phase 1 when off [C:580-629]. */
    if (job->Mode == SunxiDeinterlacerHwMotion1 || job->Mode == SunxiDeinterlacerHwMotion2) {
        uint32_t v = 0x22000000u | (1u << SUNXI_DEINTERLACER_INTER_PHASE_F1_SHIFT) | (1u << SUNXI_DEINTERLACER_INTER_PHASE_F2_SHIFT);
        if (job->InterPara & SUNXI_DEINTERLACER_INTER_WEAVE_F1) {
            v &= ~(SUNXI_DEINTERLACER_INTER_PHASE_MASK << SUNXI_DEINTERLACER_INTER_PHASE_F1_SHIFT);
            v |= job->InterPara & (SUNXI_DEINTERLACER_INTER_WEAVE_F1 | (SUNXI_DEINTERLACER_INTER_PHASE_MASK << SUNXI_DEINTERLACER_INTER_PHASE_F1_SHIFT));
        }
        if (job->InterPara & SUNXI_DEINTERLACER_INTER_WEAVE_F2) {
            v &= ~(SUNXI_DEINTERLACER_INTER_PHASE_MASK << SUNXI_DEINTERLACER_INTER_PHASE_F2_SHIFT);
            v |= job->InterPara & (SUNXI_DEINTERLACER_INTER_WEAVE_F2 | (SUNXI_DEINTERLACER_INTER_PHASE_MASK << SUNXI_DEINTERLACER_INTER_PHASE_F2_SHIFT));
        }
        v |= job->InterPara & (SUNXI_DEINTERLACER_INTER_VIDEO_F1 | SUNXI_DEINTERLACER_INTER_VIDEO_F2);
        W(io, SUNXI_DEINTERLACER_DIT_INTER_PARA, v);
    }

    /* VOF line buffer flips every job of a two-output stream with FMD [C:644-649]. */
    if (job->Fmd && job->Mode == SunxiDeinterlacerHwMotion2) {
        uint32_t g = R(io, SUNXI_DEINTERLACER_FMD_GLB);
        g ^= 1u << SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_SHIFT;
        W(io, SUNXI_DEINTERLACER_FMD_GLB, g);
    }

    /* TNR: accumulators cleared, strength [C:768-785]. */
    if (job->Tnr) {
        const uint32_t s = job->TnrStrength & 0xFFu;
        W(io, SUNXI_DEINTERLACER_TNR_MD_RESULT, 0u);
        for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_TNR_SUM_COUNT; ++i) W(io, SUNXI_DEINTERLACER_TNR_SUM_FIRST + 4u * i, 0u);
        W(io, SUNXI_DEINTERLACER_TNR_STRENGTH, s | (s << 8) | (s << 16));
    }
}

void SunxiDeinterlacerHwStart(const SUNXI_DEINTERLACER_HW_IO *io)
{
    W(io, SUNXI_DEINTERLACER_STATUS, SUNXI_DEINTERLACER_STATUS_FINISH);
    W(io, SUNXI_DEINTERLACER_INT_CTL, 1u);
    W(io, SUNXI_DEINTERLACER_START, 1u);      /* [C:1212-1217] */
}

uint32_t SunxiDeinterlacerHwAckIrq(const SUNXI_DEINTERLACER_HW_IO *io)
{
    const uint32_t st = R(io, SUNXI_DEINTERLACER_STATUS) & SUNXI_DEINTERLACER_STATUS_FINISH;
    if (st) W(io, SUNXI_DEINTERLACER_STATUS, st);     /* W1C [C:1198-1210] */
    return st;
}

bool SunxiDeinterlacerHwBusy(const SUNXI_DEINTERLACER_HW_IO *io)
{
    return (R(io, SUNXI_DEINTERLACER_STATUS) & SUNXI_DEINTERLACER_STATUS_BUSY) != 0u;
}

void SunxiDeinterlacerHwQuiesce(const SUNXI_DEINTERLACER_HW_IO *io)
{
    W(io, SUNXI_DEINTERLACER_INT_CTL, 0u);
    W(io, SUNXI_DEINTERLACER_STATUS, SUNXI_DEINTERLACER_STATUS_FINISH);
    SunxiDeinterlacerHwReset(io);
}

void SunxiDeinterlacerHwReadStats(const SUNXI_DEINTERLACER_HW_IO *io, SUNXI_DEINTERLACER_HW_STATS *s)
{
    /* [C:794-856] */
    s->Fid12 = R(io, SUNXI_DEINTERLACER_FMD_FID12) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->Fid23 = R(io, SUNXI_DEINTERLACER_FMD_FID23) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->FodFid30 = R(io, SUNXI_DEINTERLACER_FOD_FID30) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->FodFid32 = R(io, SUNXI_DEINTERLACER_FOD_FID32) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->FodFid10 = R(io, SUNXI_DEINTERLACER_FOD_FID10) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->FodFid12 = R(io, SUNXI_DEINTERLACER_FOD_FID12) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->Frd02 = R(io, SUNXI_DEINTERLACER_FMD_FRD02) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->Frd13 = R(io, SUNXI_DEINTERLACER_FMD_FRD13) & SUNXI_DEINTERLACER_FMD_HIST_MASK;
    s->FieldHist0 = R(io, SUNXI_DEINTERLACER_FMD_FIELD_HIST0);
    s->FieldHist1 = R(io, SUNXI_DEINTERLACER_FMD_FIELD_HIST1);
    s->Field03 = R(io, SUNXI_DEINTERLACER_FMD_FIELD03_CUMUL);
    s->Field30 = R(io, SUNXI_DEINTERLACER_FMD_FIELD30_CUMUL);
    s->Field12 = R(io, SUNXI_DEINTERLACER_FMD_FIELD12_CUMUL);
    s->Field21 = R(io, SUNXI_DEINTERLACER_FMD_FIELD21_CUMUL);
    s->IntraFrame = R(io, SUNXI_DEINTERLACER_FMD_INTRAFRM_CUMUL);
    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_TNR_SUM_COUNT; ++i) s->TnrSum[i] = R(io, SUNXI_DEINTERLACER_TNR_SUM_FIRST + 4u * i);
}

void SunxiDeinterlacerHwSaveVof(const SUNXI_DEINTERLACER_HW_IO *io, uint32_t *buf, uint32_t *sel)
{
    /* BIST mode maps the line buffers into the register space [C:1154-1159]. */
    const uint32_t bist = R(io, SUNXI_DEINTERLACER_BIST_CTL);
    W(io, SUNXI_DEINTERLACER_BIST_CTL, bist | SUNXI_DEINTERLACER_BIST_MODE_EN);
    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u; ++i) buf[i] = R(io, SUNXI_DEINTERLACER_VOF_BUF + 4u * i);
    W(io, SUNXI_DEINTERLACER_BIST_CTL, bist & ~SUNXI_DEINTERLACER_BIST_MODE_EN);
    *sel = (R(io, SUNXI_DEINTERLACER_FMD_GLB) & SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_MASK) >> SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_SHIFT;
}

void SunxiDeinterlacerHwRestoreVof(const SUNXI_DEINTERLACER_HW_IO *io, const uint32_t *buf, uint32_t sel)
{
    /* [C:1164-1182]; called after SunxiDeinterlacerHwApplyFixed, which clears the buffer select. */
    const uint32_t bist = R(io, SUNXI_DEINTERLACER_BIST_CTL);
    W(io, SUNXI_DEINTERLACER_BIST_CTL, bist | SUNXI_DEINTERLACER_BIST_MODE_EN);
    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u; ++i) W(io, SUNXI_DEINTERLACER_VOF_BUF + 4u * i, buf[i]);
    W(io, SUNXI_DEINTERLACER_BIST_CTL, bist & ~SUNXI_DEINTERLACER_BIST_MODE_EN);
    const uint32_t g = R(io, SUNXI_DEINTERLACER_FMD_GLB) & ~SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_MASK;
    W(io, SUNXI_DEINTERLACER_FMD_GLB, g | ((sel << SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_SHIFT) & SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_MASK));
}

void SunxiDeinterlacerHwTnrBounds(uint32_t level, uint32_t *low, uint32_t *high)
{
    /* [A:2025-2035] */
    switch (level) {
    case SunxiDeinterlacerTnrLow:    *low = 16u; *high = 38u; break;
    case SunxiDeinterlacerTnrMiddle: *low = 28u; *high = 48u; break;
    default:               *low = 52u; *high = 62u; break;
    }
}

uint32_t SunxiDeinterlacerHwTnrNextGain(const SUNXI_DEINTERLACER_HW_STATS *s, uint32_t gain,
                              uint32_t width, uint32_t height, uint32_t level)
{
    /*
     * BSP constants [A:2037-2040]: noise relative to 2/1 x gain x 64/63,
     * still share relative to 5/2. Computed here as two Q16 ratios (each
     * capped so that their product fits 64 bits) instead of one large
     * fraction.
     */
    const uint64_t cap = 1ull << 24;
    const uint64_t gainSum = s->TnrSum[3];          /* SUM_GAIN_Y */
    const uint64_t still = s->TnrSum[6];            /* SUM_STILL_OUT */
    const uint64_t count = s->TnrSum[8];            /* SUM_GAIN_Y_CNT */
    const uint64_t area = (uint64_t)width * height;
    uint32_t low, high;
    uint64_t noise = 0u, stillShare = 0u, weight;

    SunxiDeinterlacerHwTnrBounds(level, &low, &high);
    if (count != 0u && gain != 0u) {
        noise = ((gainSum * 63u) << 16) / (count * gain * 2u * 64u);
        if (noise > cap) noise = cap;
    }
    if (area != 0u) {
        stillShare = ((still * 2u) << 16) / (area * 5u);
        if (stillShare > cap) stillShare = cap;
    }
    weight = (noise * stillShare) >> 32;
    if (weight > 0xFFFFu) weight = 0xFFFFu;

    uint32_t next = (uint32_t)((weight + 31u * (uint64_t)gain) / 32u);
    if (next < low) next = low;
    if (next > high) next = high;
    return next;
}

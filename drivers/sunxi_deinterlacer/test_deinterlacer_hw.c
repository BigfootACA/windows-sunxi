/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of deinterlacer_hw.c against a register-array model of the DI block
 * (status W1C, BIST-gated VOF line buffers).
 *
 *   cc -std=c11 -Wall -Wextra -Werror -I. deinterlacer_hw.c deinterlacer_validate.c test_deinterlacer_hw.c -o t && ./t
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "deinterlacer_hw.h"
#include "deinterlacer_validate.h"

#define REG_BYTES 0x40000u
#define REG_WORDS (REG_BYTES / 4u)

typedef struct {
    uint32_t r[REG_WORDS];
    uint32_t log[64];       /* offsets of the last writes */
    uint32_t logVal[64];
    uint32_t nlog;
    uint32_t stalls;
    uint32_t vofWithoutBist;
} MOCK_DI;

#define REG(m, off) ((m)->r[(off) / 4u])

static bool InVof(uint32_t off)
{
    return off >= SUNXI_DEINTERLACER_VOF_BUF && off < SUNXI_DEINTERLACER_VOF_BUF + SUNXI_DEINTERLACER_VOF_BUF_BYTES;
}

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_DI *m = (MOCK_DI *)ctx;
    assert((off & 3u) == 0u && off < REG_BYTES);
    if (InVof(off) && !(REG(m, SUNXI_DEINTERLACER_BIST_CTL) & SUNXI_DEINTERLACER_BIST_MODE_EN)) m->vofWithoutBist++;
    return m->r[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_DI *m = (MOCK_DI *)ctx;
    assert((off & 3u) == 0u && off < REG_BYTES);
    if (InVof(off) && !(REG(m, SUNXI_DEINTERLACER_BIST_CTL) & SUNXI_DEINTERLACER_BIST_MODE_EN)) m->vofWithoutBist++;
    if (off == SUNXI_DEINTERLACER_STATUS) {
        m->r[off / 4u] &= ~(val & SUNXI_DEINTERLACER_STATUS_FINISH);  /* W1C */
    } else {
        m->r[off / 4u] = val;
    }
    m->log[m->nlog % 64u] = off;
    m->logVal[m->nlog % 64u] = val;
    m->nlog++;
}

static void MockStall(void *ctx, uint32_t us)
{
    MOCK_DI *m = (MOCK_DI *)ctx;
    m->stalls += us;
}

static MOCK_DI *NewMock(SUNXI_DEINTERLACER_HW_IO *io)
{
    MOCK_DI *m = (MOCK_DI *)calloc(1, sizeof(*m));
    assert(m);
    io->Ctx = m;
    io->Read32 = MockRead;
    io->Write32 = MockWrite;
    io->StallUs = MockStall;
    return m;
}

static SUNXI_DEINTERLACER_SURFACE Nv12(uint64_t base, uint32_t pitch, uint32_t h)
{
    SUNXI_DEINTERLACER_SURFACE s;
    memset(&s, 0, sizeof(s));
    s.Format = SunxiDeinterlacerFmtNv12;
    s.Plane[0].Addr = base;
    s.Plane[0].Pitch = pitch;
    s.Plane[0].Bytes = (uint64_t)pitch * h;
    s.Plane[1].Addr = base + (uint64_t)pitch * h;
    s.Plane[1].Pitch = pitch;
    s.Plane[1].Bytes = (uint64_t)pitch * h / 2u;
    return s;
}

static SUNXI_DEINTERLACER_SURFACE Yuv420p(uint64_t base, uint32_t pitch, uint32_t h)
{
    SUNXI_DEINTERLACER_SURFACE s;
    memset(&s, 0, sizeof(s));
    s.Format = SunxiDeinterlacerFmtYuv420p;
    s.Plane[0].Addr = base;
    s.Plane[0].Pitch = pitch;
    s.Plane[0].Bytes = (uint64_t)pitch * h;
    s.Plane[1].Addr = base + (uint64_t)pitch * h;
    s.Plane[1].Pitch = pitch / 2u;
    s.Plane[1].Bytes = (uint64_t)pitch / 2u * h / 2u;
    s.Plane[2].Addr = s.Plane[1].Addr + s.Plane[1].Bytes;
    s.Plane[2].Pitch = pitch / 2u;
    s.Plane[2].Bytes = s.Plane[1].Bytes;
    return s;
}

static void TestMdSize(void)
{
    assert(SunxiDeinterlacerHwMdPitch(720u) == 192u);
    assert(SunxiDeinterlacerHwMdPitch(1920u) == 480u);
    assert(SunxiDeinterlacerHwMdPitch(2048u) == 512u);
    assert(SunxiDeinterlacerHwMdPitch(32u) == 32u);
    assert(SunxiDeinterlacerHwMdBytes(1920u, 1080u, SunxiDeinterlacerHwTnrOnly) == 1920ull * 1080u);
    assert(SunxiDeinterlacerHwMdBytes(2048u, 1280u, SunxiDeinterlacerHwMotion1) == 655360u);
    assert(SunxiDeinterlacerHwMdBytes(2048u, 1280u, SunxiDeinterlacerHwMotion2) == 655360u);
    assert(SunxiDeinterlacerHwMdBytes(720u, 480u, SunxiDeinterlacerHwMotion2) == 192u * 480u);
    assert(SunxiDeinterlacerHwMdBytes(32u, 32u, SunxiDeinterlacerHwMotion1) == 32u * 32u);
    assert(SunxiDeinterlacerHwMdBytes(2048u, 1280u, SunxiDeinterlacerHwBob) == 0);
    assert(SunxiDeinterlacerHwMdBytes(2048u, 1280u, SunxiDeinterlacerHwWeave) == 0);
}

static void TestReset(void)
{
    SUNXI_DEINTERLACER_HW_IO io;
    MOCK_DI *m = NewMock(&io);
    SunxiDeinterlacerHwReset(&io);
    assert(m->nlog == 2u && m->log[0] == SUNXI_DEINTERLACER_RESET && m->logVal[0] == SUNXI_DEINTERLACER_RESET_BIT);
    assert(m->log[1] == SUNXI_DEINTERLACER_RESET && m->logVal[1] == 0u && m->stalls == 1u);
    REG(m, SUNXI_DEINTERLACER_IP_VERSION) = 0x0301u;
    REG(m, SUNXI_DEINTERLACER_FUNC_VSN) = 0x5555u;
    assert(SunxiDeinterlacerHwReadVersion(&io) == 0x0301u && SunxiDeinterlacerHwReadFunctions(&io) == 0x5555u);
    free(m);
}

static void TestFixed(void)
{
    SUNXI_DEINTERLACER_HW_IO io;
    MOCK_DI *m = NewMock(&io);
    SUNXI_DEINTERLACER_HW_JOB j;
    memset(&j, 0, sizeof(j));
    j.Mode = SunxiDeinterlacerHwMotion2;
    j.Width = 720u;
    j.Height = 480u;
    j.Tnr = j.Fmd = true;
    j.MdPitch = 192u;
    j.In[0].Addr[0] = j.In[1].Addr[0] = j.In[2].Addr[0] = 0x50000000u;
    j.Out[0].Addr[0] = j.Out[1].Addr[0] = j.TnrOut.Addr[0] = 0x60000000u;
    REG(m, SUNXI_DEINTERLACER_DIT_SETTING) = 0xFFFFFFFFu;     /* only bits 10:8 survive */
    REG(m, SUNXI_DEINTERLACER_TNR_SUM_GAIN_Y) = 77u;
    SunxiDeinterlacerHwApplyFixed(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FUNC_EN) == 0xFu);
    assert(REG(m, SUNXI_DEINTERLACER_SIZE) == (719u | (479u << 16)));
    assert(REG(m, SUNXI_DEINTERLACER_FLAG_PITCH) == 192u);
    assert(REG(m, SUNXI_DEINTERLACER_DMA_CTL) == 0x91111111u);
    assert(REG(m, SUNXI_DEINTERLACER_MD_PARA) == 0x21360C04u);
    assert(REG(m, SUNXI_DEINTERLACER_DIT_SETTING) == 0x00110731u);
    assert(REG(m, SUNXI_DEINTERLACER_DIT_INTRA_PARA) == 0x514240ACu);
    assert(REG(m, SUNXI_DEINTERLACER_FMD_GLB) == SUNXI_DEINTERLACER_FMD_GLB_VOF_EN);
    assert(REG(m, SUNXI_DEINTERLACER_FMD_ROW_TH) == (3u | (2u << 8) | (60u << 16)));
    assert(REG(m, SUNXI_DEINTERLACER_TNR_STRENGTH) == 0x003A3A3Au && REG(m, SUNXI_DEINTERLACER_TNR_SUM_GAIN_Y) == 0u);

    /* One output, no TNR: no TNR channel, DIT 1 only, one-frame interpolation. */
    memset(&j.Out[0], 0, sizeof(j.Out[0]));
    memset(&j.In[0], 0, sizeof(j.In[0]));
    j.Mode = SunxiDeinterlacerHwMotion1;
    j.Tnr = j.Fmd = false;
    SunxiDeinterlacerHwApplyFixed(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FUNC_EN) == (SUNXI_DEINTERLACER_FUNC_DIT | SUNXI_DEINTERLACER_FUNC_MD));
    assert(REG(m, SUNXI_DEINTERLACER_DMA_CTL) == (SUNXI_DEINTERLACER_DMA_MCLK_GATE | SUNXI_DEINTERLACER_DMA_FR | SUNXI_DEINTERLACER_DMA_FW |
                                        SUNXI_DEINTERLACER_DMA_C | SUNXI_DEINTERLACER_DMA_P | SUNXI_DEINTERLACER_DMA_W1));
    assert(REG(m, SUNXI_DEINTERLACER_DIT_SETTING) == 0x01010731u);
    assert(REG(m, SUNXI_DEINTERLACER_FMD_GLB) == 0u);

    j.Mode = SunxiDeinterlacerHwBob;
    memset(&j.In[2], 0, sizeof(j.In[2]));
    SunxiDeinterlacerHwApplyFixed(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FUNC_EN) == SUNXI_DEINTERLACER_FUNC_DIT && REG(m, SUNXI_DEINTERLACER_FLAG_PITCH) == 0u);
    assert(REG(m, SUNXI_DEINTERLACER_DMA_CTL) == (SUNXI_DEINTERLACER_DMA_MCLK_GATE | SUNXI_DEINTERLACER_DMA_P | SUNXI_DEINTERLACER_DMA_W1));
    assert(REG(m, SUNXI_DEINTERLACER_DIT_SETTING) == 0x01010721u);

    j.Mode = SunxiDeinterlacerHwWeave;
    SunxiDeinterlacerHwApplyFixed(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_DIT_SETTING) == 0x01000720u);

    j.Mode = SunxiDeinterlacerHwTnrOnly;
    j.Tnr = true;
    SunxiDeinterlacerHwApplyFixed(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FUNC_EN) == (SUNXI_DEINTERLACER_FUNC_MD | SUNXI_DEINTERLACER_FUNC_TNR));
    free(m);
}

static void TestJobMotion2(void)
{
    SUNXI_DEINTERLACER_HW_IO io;
    MOCK_DI *m = NewMock(&io);
    SUNXI_DEINTERLACER_PROCESS_DESC d;
    SUNXI_DEINTERLACER_HW_JOB j;
    memset(&d, 0, sizeof(d));
    d.Size = sizeof(d);
    d.Mode = SunxiDeinterlacerModeMotion;
    d.Flags = SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST | SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS | SUNXI_DEINTERLACER_FLAG_FILM_MODE |
              SUNXI_DEINTERLACER_FLAG_WEAVE_F1;
    d.WeavePhase[0] = SUNXI_DEINTERLACER_WEAVE_NEXT;
    d.Width = 720u;
    d.Height = 480u;
    d.Previous = Nv12(0x123456700ull, 768u, 480u);   /* above 4 GiB: high address byte 1 */
    d.Current = Nv12(0x51000000ull, 768u, 480u);
    d.Next = Nv12(0x52000000ull, 768u, 480u);
    d.Output[0] = Nv12(0x53000000ull, 736u, 480u);
    d.Output[1] = Nv12(0x54000000ull, 736u, 480u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 0x41000000ull, 0x241100000ull, 192u, 0u, &j);

    REG(m, SUNXI_DEINTERLACER_FMD_GLB) = SUNXI_DEINTERLACER_FMD_GLB_VOF_EN;
    SunxiDeinterlacerHwApplyJob(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FIELD_ORDER) == 1u);
    assert(REG(m, SUNXI_DEINTERLACER_IN_FLAG_LADDR) == 0x41000000u && REG(m, SUNXI_DEINTERLACER_OUT_FLAG_LADDR) == 0x41100000u);
    assert(REG(m, SUNXI_DEINTERLACER_FLAG_HADDR) == (2u << 8));
    /* Top-first: current even field and previous odd field in slot DI. */
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 0) + 0u) == 0x51000000u);
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 0) + 4u) == (uint32_t)(0x51000000ull + 768u * 480u));
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 0) + 8u) == 0u);
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 0) + 12u) == 0u);
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 1) + 12u) == (1u | (1u << 8)));
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 1) + 0u) == 0x23456700u + 768u);
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(0, 1) + 4u) == (uint32_t)(0x123456700ull + 768u * 480u + 768u));
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(1, 0)) == 0x52000000u && REG(m, SUNXI_DEINTERLACER_IN_ADDR(2, 0)) == 0x52000000u);
    assert(REG(m, SUNXI_DEINTERLACER_IN_ADDR(2, 1)) == 0x52000000u + 768u);
    /* Field pitches: twice the line pitch; slots 0 and 1 share a register. */
    assert(REG(m, SUNXI_DEINTERLACER_IN_F01_PITCH(0)) == (1536u | (1536u << 16)));
    assert(REG(m, SUNXI_DEINTERLACER_IN_F01_PITCH(1)) == (1536u | (1536u << 16)));
    assert(REG(m, SUNXI_DEINTERLACER_IN_F2_PITCH(0)) == 1536u && REG(m, SUNXI_DEINTERLACER_IN_F2_PITCH(1)) == 1536u);
    assert(REG(m, SUNXI_DEINTERLACER_OUT_DIT_PITCH(0)) == 736u && REG(m, SUNXI_DEINTERLACER_OUT_DIT_PITCH(1)) == 736u);
    assert(REG(m, SUNXI_DEINTERLACER_OUT_DIT_ADDR(0)) == 0x53000000u && REG(m, SUNXI_DEINTERLACER_OUT_DIT_ADDR(1)) == 0x54000000u);
    assert(REG(m, SUNXI_DEINTERLACER_OUT_DIT_ADDR(1) + 4u) == 0x54000000u + 736u * 480u);
    assert(REG(m, SUNXI_DEINTERLACER_FMT) == (1u | (1u << 4) | (1u << 8) | (1u << 16) | SUNXI_DEINTERLACER_FMT_UVSEQ_UV));
    assert(REG(m, SUNXI_DEINTERLACER_DIT_CROPH) == (719u << 16) && REG(m, SUNXI_DEINTERLACER_DIT_CROPV) == (479u << 16));
    assert(REG(m, SUNXI_DEINTERLACER_MD_CROPH) == (719u << 16) && REG(m, SUNXI_DEINTERLACER_TNR_DEMOV) == (479u << 16));
    assert(REG(m, SUNXI_DEINTERLACER_DIT_INTER_PARA) == (0x22000000u | SUNXI_DEINTERLACER_INTER_WEAVE_F1 | (2u << 4) | (1u << 20)));
    /* The VOF buffer select flips every job. */
    assert(REG(m, SUNXI_DEINTERLACER_FMD_GLB) == (SUNXI_DEINTERLACER_FMD_GLB_VOF_EN | (1u << 4)));
    SunxiDeinterlacerHwApplyJob(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FMD_GLB) == SUNXI_DEINTERLACER_FMD_GLB_VOF_EN);
    free(m);
}

static void TestJobBobTnr(void)
{
    SUNXI_DEINTERLACER_HW_IO io;
    MOCK_DI *m = NewMock(&io);
    SUNXI_DEINTERLACER_PROCESS_DESC d;
    SUNXI_DEINTERLACER_HW_JOB j;

    memset(&d, 0, sizeof(d));
    d.Size = sizeof(d);
    d.Mode = SunxiDeinterlacerModeBob;
    d.Flags = SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST | SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD;
    d.Width = 720u;
    d.Height = 480u;
    d.Current = Nv12(0x51000000ull, 720u, 480u);
    d.Output[0] = Nv12(0x53000000ull, 720u, 480u);
    d.Output[0].Format = SunxiDeinterlacerFmtNv12;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 0u, 0u, 0u, 0u, &j);
    REG(m, SUNXI_DEINTERLACER_DIT_INTER_PARA) = 0xABCDu;
    SunxiDeinterlacerHwApplyJob(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FIELD_ORDER) == 1u);          /* top first, bottom kept: flipped */
    assert(REG(m, SUNXI_DEINTERLACER_IN_F01_PITCH(0)) == (1440u << 16));
    assert(REG(m, SUNXI_DEINTERLACER_IN_FLAG_LADDR) == 0u);
    assert(REG(m, SUNXI_DEINTERLACER_DIT_INTER_PARA) == 0xABCDu);  /* untouched outside the motion modes */
    assert(REG(m, SUNXI_DEINTERLACER_FMT) == ((1u << 4) | (1u << 16) | SUNXI_DEINTERLACER_FMT_UVSEQ_UV));

    /* NV21 in: chroma order bit clear. */
    d.Current.Format = SunxiDeinterlacerFmtNv21;
    d.Output[0].Format = SunxiDeinterlacerFmtNv21;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 0u, 0u, 0u, 0u, &j);
    SunxiDeinterlacerHwApplyJob(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FMT) == ((1u << 4) | (1u << 16)));

    /* TNR only: planar TNR output, strength in Y/U/V, accumulators cleared. */
    memset(&d, 0, sizeof(d));
    d.Size = sizeof(d);
    d.Mode = SunxiDeinterlacerModeTnrOnly;
    d.Width = 720u;
    d.Height = 480u;
    d.Previous = Nv12(0x50000000ull, 720u, 480u);
    d.Current = Nv12(0x51000000ull, 720u, 480u);
    d.TnrOutput = Yuv420p(0x52000000ull, 720u, 480u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 0x41000000ull, 0x41100000ull, 192u, 0x30u, &j);
    REG(m, SUNXI_DEINTERLACER_TNR_SUM_STILL_OUT) = 5u;
    SunxiDeinterlacerHwApplyJob(&io, &j);
    assert(REG(m, SUNXI_DEINTERLACER_FIELD_ORDER) == 1u);
    assert(REG(m, SUNXI_DEINTERLACER_TNR_STRENGTH) == 0x00303030u && REG(m, SUNXI_DEINTERLACER_TNR_SUM_STILL_OUT) == 0u);
    assert(REG(m, SUNXI_DEINTERLACER_OUT_TNR_PITCH(0)) == 720u && REG(m, SUNXI_DEINTERLACER_OUT_TNR_PITCH(2)) == 360u);
    assert(REG(m, SUNXI_DEINTERLACER_OUT_TNR_ADDR + 4u) == (uint32_t)d.TnrOutput.Plane[2].Addr);
    assert(REG(m, SUNXI_DEINTERLACER_OUT_TNR_ADDR + 8u) == (uint32_t)d.TnrOutput.Plane[1].Addr);
    assert(REG(m, SUNXI_DEINTERLACER_FMT) == ((1u << 4) | (1u << 8) | (0u << 12) | SUNXI_DEINTERLACER_FMT_UVSEQ_UV));
    free(m);
}

static void TestIrqAndVof(void)
{
    SUNXI_DEINTERLACER_HW_IO io;
    MOCK_DI *m = NewMock(&io);
    uint32_t buf[SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u], back[SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u], sel = 9u;

    assert(SunxiDeinterlacerHwAckIrq(&io) == 0u);
    REG(m, SUNXI_DEINTERLACER_STATUS) = SUNXI_DEINTERLACER_STATUS_FINISH | SUNXI_DEINTERLACER_STATUS_BUSY;
    assert(SunxiDeinterlacerHwBusy(&io));
    assert(SunxiDeinterlacerHwAckIrq(&io) == SUNXI_DEINTERLACER_STATUS_FINISH);
    assert(REG(m, SUNXI_DEINTERLACER_STATUS) == SUNXI_DEINTERLACER_STATUS_BUSY);
    SunxiDeinterlacerHwStart(&io);
    assert(REG(m, SUNXI_DEINTERLACER_INT_CTL) == 1u && REG(m, SUNXI_DEINTERLACER_START) == 1u);
    SunxiDeinterlacerHwQuiesce(&io);
    assert(REG(m, SUNXI_DEINTERLACER_INT_CTL) == 0u && REG(m, SUNXI_DEINTERLACER_RESET) == 0u);

    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u; ++i) REG(m, SUNXI_DEINTERLACER_VOF_BUF + 4u * i) = 0x1000u + i;
    REG(m, SUNXI_DEINTERLACER_FMD_GLB) = SUNXI_DEINTERLACER_FMD_GLB_VOF_EN | (1u << 4);
    REG(m, SUNXI_DEINTERLACER_BIST_CTL) = 0x2u;
    m->vofWithoutBist = 0u;
    SunxiDeinterlacerHwSaveVof(&io, buf, &sel);
    assert(sel == 1u && buf[0] == 0x1000u && buf[SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u - 1u] == 0x1000u + 0x13Fu);
    assert(REG(m, SUNXI_DEINTERLACER_BIST_CTL) == 0x2u && m->vofWithoutBist == 0u);
    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u; ++i) REG(m, SUNXI_DEINTERLACER_VOF_BUF + 4u * i) = 0u;
    REG(m, SUNXI_DEINTERLACER_FMD_GLB) = SUNXI_DEINTERLACER_FMD_GLB_VOF_EN;
    SunxiDeinterlacerHwRestoreVof(&io, buf, sel);
    for (uint32_t i = 0u; i < SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u; ++i) back[i] = REG(m, SUNXI_DEINTERLACER_VOF_BUF + 4u * i);
    assert(memcmp(buf, back, sizeof(buf)) == 0);
    assert(REG(m, SUNXI_DEINTERLACER_FMD_GLB) == (SUNXI_DEINTERLACER_FMD_GLB_VOF_EN | (1u << 4)) && m->vofWithoutBist == 0u);
    free(m);
}

static void TestStatsAndGain(void)
{
    SUNXI_DEINTERLACER_HW_IO io;
    MOCK_DI *m = NewMock(&io);
    SUNXI_DEINTERLACER_HW_STATS s;
    uint32_t lo, hi;

    REG(m, SUNXI_DEINTERLACER_FMD_FID12) = 0xC0000005u;   /* top two bits are not part of the counter */
    REG(m, SUNXI_DEINTERLACER_FMD_FRD13) = 77u;
    REG(m, SUNXI_DEINTERLACER_FMD_INTRAFRM_CUMUL) = 0xFFFFFFFFu;
    REG(m, SUNXI_DEINTERLACER_TNR_SUM_GAIN_Y_CNT) = 1234u;
    SunxiDeinterlacerHwReadStats(&io, &s);
    assert(s.Fid12 == 5u && s.Frd13 == 77u && s.IntraFrame == 0xFFFFFFFFu && s.TnrSum[8] == 1234u);

    SunxiDeinterlacerHwTnrBounds(SunxiDeinterlacerTnrHigh, &lo, &hi);
    assert(lo == 52u && hi == 62u);
    SunxiDeinterlacerHwTnrBounds(SunxiDeinterlacerTnrLow, &lo, &hi);
    assert(lo == 16u && hi == 38u);

    memset(&s, 0, sizeof(s));
    assert(SunxiDeinterlacerHwTnrNextGain(&s, 62u, 720u, 480u, SunxiDeinterlacerTnrHigh) == 60u);   /* no noise: decays */
    assert(SunxiDeinterlacerHwTnrNextGain(&s, 53u, 720u, 480u, SunxiDeinterlacerTnrHigh) == 52u);   /* to the lower bound */
    assert(SunxiDeinterlacerHwTnrNextGain(&s, 38u, 720u, 480u, SunxiDeinterlacerTnrLow) == 36u);
    /* Noise and still ratios of exactly 1: weight 1. */
    s.TnrSum[8] = 1000u;
    s.TnrSum[3] = 128000u;          /* 1000 x 63 x 128 / 63 */
    s.TnrSum[6] = 720u * 480u * 5u / 2u;
    assert(SunxiDeinterlacerHwTnrNextGain(&s, 63u, 720u, 480u, SunxiDeinterlacerTnrHigh) == (1u + 31u * 63u) / 32u);
    /* Huge sums: no overflow, capped, then clamped. */
    s.TnrSum[3] = 0xFFFFFFFFu;
    s.TnrSum[6] = 0xFFFFFFFFu;
    s.TnrSum[8] = 1u;
    assert(SunxiDeinterlacerHwTnrNextGain(&s, 62u, 720u, 480u, SunxiDeinterlacerTnrHigh) == 62u);
    free(m);
}

int main(void)
{
    TestMdSize();
    TestReset();
    TestFixed();
    TestJobMotion2();
    TestJobBobTnr();
    TestIrqAndVof();
    TestStatsAndGain();
    printf("test_deinterlacer_hw: all passed\n");
    return 0;
}

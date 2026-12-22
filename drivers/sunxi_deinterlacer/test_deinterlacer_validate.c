/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of deinterlacer_validate.c: every mode's surface set, plane extents,
 * pitches, alignment, overlap, chroma order, output pair, TNR and film
 * mode rules, and the slot map of SunxiDeinterlacerBuildJob.
 *
 *   cc -std=c11 -Wall -Wextra -Werror -I. deinterlacer_hw.c deinterlacer_validate.c test_deinterlacer_validate.c -o t && ./t
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "deinterlacer_validate.h"

#define W 720u
#define H 480u
#define MiB (1024ull * 1024ull)

static SUNXI_DEINTERLACER_SURFACE Nv12(uint64_t base, uint32_t pitch)
{
    SUNXI_DEINTERLACER_SURFACE s;
    memset(&s, 0, sizeof(s));
    s.Format = SunxiDeinterlacerFmtNv12;
    s.Plane[0].Addr = base;
    s.Plane[0].Pitch = pitch;
    s.Plane[0].Bytes = (uint64_t)pitch * H;
    s.Plane[1].Addr = base + (uint64_t)pitch * H;
    s.Plane[1].Pitch = pitch;
    s.Plane[1].Bytes = (uint64_t)pitch * H / 2u;
    return s;
}

static SUNXI_DEINTERLACER_SURFACE Yuv420p(uint64_t base, uint32_t pitch)
{
    SUNXI_DEINTERLACER_SURFACE s;
    memset(&s, 0, sizeof(s));
    s.Format = SunxiDeinterlacerFmtYuv420p;
    s.Plane[0].Addr = base;
    s.Plane[0].Pitch = pitch;
    s.Plane[0].Bytes = (uint64_t)pitch * H;
    s.Plane[1].Addr = base + (uint64_t)pitch * H;
    s.Plane[1].Pitch = pitch / 2u;
    s.Plane[1].Bytes = (uint64_t)pitch / 2u * H / 2u;
    s.Plane[2].Addr = s.Plane[1].Addr + s.Plane[1].Bytes;
    s.Plane[2].Pitch = pitch / 2u;
    s.Plane[2].Bytes = s.Plane[1].Bytes;
    return s;
}

static SUNXI_DEINTERLACER_PROCESS_DESC Base(uint32_t mode, uint32_t flags)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d;
    memset(&d, 0, sizeof(d));
    d.Size = sizeof(d);
    d.Mode = mode;
    d.Flags = flags;
    d.Width = W;
    d.Height = H;
    return d;
}

static SUNXI_DEINTERLACER_PROCESS_DESC Motion2(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Base(SunxiDeinterlacerModeMotion, SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST | SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS);
    d.Previous = Nv12(0x50000000ull, 768u);
    d.Current = Nv12(0x51000000ull, 768u);
    d.Next = Nv12(0x52000000ull, 768u);
    d.Output[0] = Nv12(0x53000000ull, 768u);
    d.Output[1] = Nv12(0x54000000ull, 768u);
    return d;
}

static void TestModes(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Base(SunxiDeinterlacerModeWeave, SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST);
    d.Current = Nv12(0x50000000ull, 720u);
    d.Output[0] = Nv12(0x51000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.Previous = Nv12(0x52000000ull, 720u);               /* weave reads one frame */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSurfaceSet);
    memset(&d.Previous, 0, sizeof(d.Previous));
    d.Flags |= SUNXI_DEINTERLACER_FLAG_TNR;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckMode);
    d.Flags &= ~SUNXI_DEINTERLACER_FLAG_TNR;
    d.Flags |= SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD;                   /* only bob */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckMode);
    d.Mode = SunxiDeinterlacerModeBob;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);

    d = Motion2();
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    memset(&d.Next, 0, sizeof(d.Next));
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSurfaceSet);
    d.Flags &= ~SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS;                   /* one output: Output[1] must go */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSurfaceSet);
    memset(&d.Output[1], 0, sizeof(d.Output[1]));
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);

    d = Base(SunxiDeinterlacerModeTnrOnly, 0u);
    d.Previous = Nv12(0x50000000ull, 720u);
    d.Current = Nv12(0x51000000ull, 720u);
    d.TnrOutput = Nv12(0x52000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckTnr);          /* TNR writes planar only */
    d.TnrOutput = Yuv420p(0x52000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.Output[0] = Yuv420p(0x53000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSurfaceSet);

    d = Base(7u, 0u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckMode);
    d = Motion2();
    d.Size--;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSize);
    d = Motion2();
    d.Flags |= 0x80000000u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSize);
}

static void TestDimensions(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Motion2();
    d.Width = 722u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckDimensions);
    d.Width = 28u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckDimensions);
    d.Width = 2052u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckDimensions);
    d.Width = W;
    d.Height = 1284u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckDimensions);
    d.Height = 482u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckDimensions);
}

static void TestPlanes(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Motion2();
    d.Current.Plane[0].Bytes = 768ull * (H - 1u) + W - 1u;   /* one byte short */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckExtent);
    d = Motion2();
    d.Current.Plane[0].Bytes = 768ull * (H - 1u) + W;        /* last line needs only Width bytes */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d = Motion2();
    d.Output[0].Plane[0].Pitch = 716u;                       /* below the row */
    d.Output[1].Plane[0].Pitch = 716u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckPitch);
    d = Motion2();
    d.Current.Plane[0].Pitch = 33000u;                       /* field pitch 66000 > 16 bits */
    d.Current.Plane[0].Bytes = 33000ull * H;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckPitch);
    d = Motion2();
    d.Current.Plane[1].Addr += 4u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckAlignment);
    d = Motion2();
    d.Current.Plane[2].Addr = 0x60000000ull;                 /* NV12 has two planes */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckPlanes);
    d = Motion2();
    d.Current.Plane[1].Addr = 0;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckPlanes);
    d = Motion2();
    d.Current.Plane[0].Addr = (1ull << 40) - 0x1000u;        /* beyond 40 address bits */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckAddress);
    d = Motion2();
    d.Previous = Yuv420p(0x50000000ull, 768u);
    d.Current = Yuv420p(0x51000000ull, 768u);
    d.Next = Yuv420p(0x52000000ull, 768u);
    d.Current.Plane[2].Pitch = 400u;                         /* chroma planes share one pitch register */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckPitch);
}

static void TestFormats(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Motion2();
    d.Next = Yuv420p(0x52000000ull, 768u);                   /* inputs share one format */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckFormat);
    d = Motion2();
    d.Output[0].Format = SunxiDeinterlacerFmtNv21;
    d.Output[1].Format = SunxiDeinterlacerFmtNv21;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckChromaOrder);  /* NV12 in, NV21 out: one order bit */
    d = Motion2();
    d.Output[1] = Yuv420p(0x54000000ull, 768u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOutputPair);
    d = Motion2();
    d.Output[1].Plane[0].Pitch = 1024u;
    d.Output[1].Plane[0].Bytes = 1024ull * H;
    d.Output[1].Plane[1].Addr = 0x54000000ull + 1024ull * H;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOutputPair);
    d = Motion2();
    d.Output[0] = Yuv420p(0x53000000ull, 768u);              /* semi-planar in, planar out */
    d.Output[1] = Yuv420p(0x54000000ull, 768u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.Output[0].Format = SunxiDeinterlacerFmtYuv422p;                  /* subsampling must follow the input */
    d.Output[1].Format = SunxiDeinterlacerFmtYuv422p;
    assert(SunxiDeinterlacerValidate(&d) != SunxiDeinterlacerCheckOk);
    d = Motion2();
    d.Current.Format = 9u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckFormat);
}

static void TestOverlapAndTnr(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Motion2();
    d.Output[1] = Nv12(0x53000000ull + 768u * 100u, 768u);   /* inside output 0 */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOverlap);
    d = Motion2();
    d.Output[0] = Nv12(0x51000000ull, 768u);                 /* writes over the current frame */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOverlap);
    d = Motion2();
    d.Next = d.Current;                                      /* inputs may repeat (end of stream) */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d = Motion2();
    d.Current.Plane[1].Addr = d.Current.Plane[0].Addr + 768u * 10u;   /* UV inside Y */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOverlap);

    d = Motion2();
    d.Flags |= SUNXI_DEINTERLACER_FLAG_TNR;
    d.TnrOutput = Yuv420p(0x55000000ull, 768u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckTnr);          /* DIT outputs must be planar with TNR */
    d.Output[0] = Yuv420p(0x53000000ull, 768u);
    d.Output[1] = Yuv420p(0x54000000ull, 768u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.Flags |= SUNXI_DEINTERLACER_FLAG_TNR_FIXED;
    d.TnrLevel = SunxiDeinterlacerTnrLow;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.TnrLevel = 3u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckMode);
    d.TnrLevel = 0u;
    memset(&d.TnrOutput, 0, sizeof(d.TnrOutput));
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckSurfaceSet);
}

static void TestFilm(void)
{
    SUNXI_DEINTERLACER_PROCESS_DESC d = Motion2();
    d.Flags |= SUNXI_DEINTERLACER_FLAG_FILM_MODE;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.Flags |= SUNXI_DEINTERLACER_FLAG_WEAVE_F1;
    d.WeavePhase[0] = SUNXI_DEINTERLACER_WEAVE_NEXT;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    d.WeavePhase[0] = 3u;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckFilm);
    d.WeavePhase[0] = 0u;
    d.WeavePhase[1] = 2u;                                    /* phase without its flag */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckFilm);
    d.WeavePhase[1] = 0u;
    d.Flags &= ~SUNXI_DEINTERLACER_FLAG_FILM_MODE;                     /* weave needs film mode */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckFilm);

    d = Motion2();
    d.Flags &= ~SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS;
    memset(&d.Next, 0, sizeof(d.Next));
    memset(&d.Output[1], 0, sizeof(d.Output[1]));
    d.Flags |= SUNXI_DEINTERLACER_FLAG_FILM_MODE;                      /* one-output mode: no film mode */
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckFilm);
}

static void TestBuildJob(void)
{
    SUNXI_DEINTERLACER_HW_JOB j;
    SUNXI_DEINTERLACER_PROCESS_DESC d = Motion2();
    d.Flags |= SUNXI_DEINTERLACER_FLAG_FILM_MODE | SUNXI_DEINTERLACER_FLAG_WEAVE_F2 | SUNXI_DEINTERLACER_FLAG_VIDEO_F1;
    d.WeavePhase[1] = SUNXI_DEINTERLACER_WEAVE_PREVIOUS;
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 0x41000000ull, 0x41100000ull, 192u, 40u, &j);
    assert(j.Mode == SunxiDeinterlacerHwMotion2 && j.TopFieldFirst && j.Fmd && !j.Tnr);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_DI].Addr[0] == 0x50000000ull);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_P].Addr[0] == 0x51000000ull);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_C].Addr[0] == 0x52000000ull);
    assert(j.Out[0].Addr[0] == 0x53000000ull && j.Out[1].Addr[0] == 0x54000000ull);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_P].Addr[1] == 0x51000000ull + 768ull * H && j.In[SUNXI_DEINTERLACER_SLOT_P].Pitch[1] == 768u);
    assert(j.MdIn == 0x41000000ull && j.MdOut == 0x41100000ull && j.MdPitch == 192u);
    assert(j.InterPara == (SUNXI_DEINTERLACER_INTER_WEAVE_F2 | SUNXI_DEINTERLACER_INTER_VIDEO_F1));

    d = Base(SunxiDeinterlacerModeMotion, 0u);
    d.Previous = Nv12(0x50000000ull, 720u);
    d.Current = Nv12(0x51000000ull, 720u);
    d.Output[0] = Nv12(0x53000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 1u, 2u, 3u, 0u, &j);
    assert(j.Mode == SunxiDeinterlacerHwMotion1 && !j.TopFieldFirst);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_DI].Addr[0] == 0u);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_P].Addr[0] == 0x50000000ull && j.In[SUNXI_DEINTERLACER_SLOT_C].Addr[0] == 0x51000000ull);
    assert(j.Out[0].Addr[0] == 0u && j.Out[1].Addr[0] == 0x53000000ull);

    d = Base(SunxiDeinterlacerModeBob, SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD);
    d.Current = Nv12(0x51000000ull, 720u);
    d.Output[0] = Nv12(0x53000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 1u, 2u, 3u, 0u, &j);
    assert(j.Mode == SunxiDeinterlacerHwBob && j.BaseField == 1u && j.MdIn == 0u && j.MdPitch == 0u);
    assert(j.In[SUNXI_DEINTERLACER_SLOT_P].Addr[0] == 0x51000000ull && j.Out[1].Addr[0] == 0x53000000ull);

    d = Base(SunxiDeinterlacerModeTnrOnly, SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST);
    d.Previous = Nv12(0x50000000ull, 720u);
    d.Current = Nv12(0x51000000ull, 720u);
    d.TnrOutput = Yuv420p(0x52000000ull, 720u);
    assert(SunxiDeinterlacerValidate(&d) == SunxiDeinterlacerCheckOk);
    SunxiDeinterlacerBuildJob(&d, 1u, 2u, 3u, 58u, &j);
    assert(j.Tnr && j.TnrStrength == 58u && j.TnrOut.Addr[2] == d.TnrOutput.Plane[2].Addr && j.TnrOut.Pitch[1] == 360u);
    assert(j.Out[0].Addr[0] == 0u && j.Out[1].Addr[0] == 0u);
}

int main(void)
{
    TestModes();
    TestDimensions();
    TestPlanes();
    TestFormats();
    TestOverlapAndTnr();
    TestFilm();
    TestBuildJob();
    (void)MiB;
    printf("test_deinterlacer_validate: all passed\n");
    return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Checks of a DI request against its buffers, before anything reaches the
 * engine. Plain C (driver and host tests).
 */
#include "deinterlacer_validate.h"

#ifndef _KERNEL_MODE
#include <string.h>
#define DiZero(p, n) memset((p), 0, (n))
#else
#define DiZero(p, n) RtlZeroMemory((p), (n))
#endif

static bool Present(const SUNXI_DEINTERLACER_SURFACE *s)
{
    return s->Format != SunxiDeinterlacerFmtNone;
}

static bool Empty(const SUNXI_DEINTERLACER_SURFACE *s)
{
    if (s->Format != SunxiDeinterlacerFmtNone || s->Reserved) return false;
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (s->Plane[i].Addr || s->Plane[i].Bytes || s->Plane[i].Pitch || s->Plane[i].Reserved) return false;
    }
    return true;
}

static bool SemiPlanar(uint32_t f)
{
    return f == SunxiDeinterlacerFmtNv12 || f == SunxiDeinterlacerFmtNv21;
}

static bool Planar(uint32_t f)
{
    return f == SunxiDeinterlacerFmtYuv420p || f == SunxiDeinterlacerFmtYuv422p;
}

static bool Is422(uint32_t f)
{
    return f == SunxiDeinterlacerFmtYuv422p;
}

/* Rows and bytes per row of plane i. */
static void PlaneShape(uint32_t format, uint32_t i, uint32_t width, uint32_t height, uint32_t *rows, uint32_t *rowBytes)
{
    if (i == 0u) {
        *rows = height;
        *rowBytes = width;
        return;
    }
    *rows = Is422(format) ? height : height / 2u;
    *rowBytes = SemiPlanar(format) ? width : width / 2u;
}

uint32_t SunxiDeinterlacerSurfaceRanges(const SUNXI_DEINTERLACER_SURFACE *s, uint32_t width, uint32_t height, SUNXI_DEINTERLACER_RANGE out[3])
{
    const uint32_t n = SunxiDeinterlacerHwPlanes(s->Format);
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t rows, rowBytes;
        PlaneShape(s->Format, i, width, height, &rows, &rowBytes);
        out[i].Start = s->Plane[i].Addr;
        out[i].Bytes = (uint64_t)(rows - 1u) * s->Plane[i].Pitch + rowBytes;
    }
    return n;
}

/* One surface on its own: format, planes, pitches, alignment, extents, address range. */
static uint32_t CheckSurface(const SUNXI_DEINTERLACER_SURFACE *s, uint32_t width, uint32_t height, bool input)
{
    const uint32_t n = SunxiDeinterlacerHwPlanes(s->Format);
    if (n == 0u) return SunxiDeinterlacerCheckFormat;
    if (s->Reserved) return SunxiDeinterlacerCheckSize;
    for (uint32_t i = 0u; i < 3u; ++i) {
        const SUNXI_DEINTERLACER_PLANE *p = &s->Plane[i];
        if (p->Reserved) return SunxiDeinterlacerCheckSize;
        if (i >= n) {
            if (p->Addr || p->Bytes || p->Pitch) return SunxiDeinterlacerCheckPlanes;
            continue;
        }
        if (!p->Addr || !p->Bytes) return SunxiDeinterlacerCheckPlanes;
    }
    /* One chroma pitch register per surface: both chroma planes share it [R:798-807]. */
    if (n == 3u && s->Plane[1].Pitch != s->Plane[2].Pitch) return SunxiDeinterlacerCheckPitch;
    for (uint32_t i = 0u; i < n; ++i) {
        const SUNXI_DEINTERLACER_PLANE *p = &s->Plane[i];
        uint32_t rows, rowBytes;
        PlaneShape(s->Format, i, width, height, &rows, &rowBytes);
        if (p->Pitch < rowBytes) return SunxiDeinterlacerCheckPitch;
        /* Inputs are read field by field with twice the line pitch [C:359-383]. */
        if ((uint64_t)p->Pitch * (input ? 2u : 1u) > SUNXI_DEINTERLACER_PITCH_MAX) return SunxiDeinterlacerCheckPitch;
        if ((p->Pitch % SUNXI_DEINTERLACER_ADDR_ALIGN) || (p->Addr % SUNXI_DEINTERLACER_ADDR_ALIGN)) return SunxiDeinterlacerCheckAlignment;
        const uint64_t need = (uint64_t)(rows - 1u) * p->Pitch + rowBytes;
        if (need > p->Bytes) return SunxiDeinterlacerCheckExtent;
        if (p->Addr > SUNXI_DEINTERLACER_ADDR_LIMIT || p->Bytes > SUNXI_DEINTERLACER_ADDR_LIMIT - p->Addr) return SunxiDeinterlacerCheckAddress;
    }
    return SunxiDeinterlacerCheckOk;
}

static bool Overlap(const SUNXI_DEINTERLACER_RANGE *a, const SUNXI_DEINTERLACER_RANGE *b)
{
    return a->Bytes && b->Bytes && a->Start < b->Start + b->Bytes && b->Start < a->Start + a->Bytes;
}

static bool SurfacesOverlap(const SUNXI_DEINTERLACER_SURFACE *a, const SUNXI_DEINTERLACER_SURFACE *b, uint32_t w, uint32_t h)
{
    SUNXI_DEINTERLACER_RANGE ra[3], rb[3];
    const uint32_t na = SunxiDeinterlacerSurfaceRanges(a, w, h, ra);
    const uint32_t nb = SunxiDeinterlacerSurfaceRanges(b, w, h, rb);
    for (uint32_t i = 0u; i < na; ++i) {
        for (uint32_t j = 0u; j < nb; ++j) {
            if (Overlap(&ra[i], &rb[j])) return true;
        }
    }
    return false;
}

static bool PlanesOverlapEachOther(const SUNXI_DEINTERLACER_SURFACE *s, uint32_t w, uint32_t h)
{
    SUNXI_DEINTERLACER_RANGE r[3];
    const uint32_t n = SunxiDeinterlacerSurfaceRanges(s, w, h, r);
    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t j = i + 1u; j < n; ++j) {
            if (Overlap(&r[i], &r[j])) return true;
        }
    }
    return false;
}

uint32_t SunxiDeinterlacerHwModeOf(const SUNXI_DEINTERLACER_PROCESS_DESC *d)
{
    switch (d->Mode) {
    case SunxiDeinterlacerModeWeave: return SunxiDeinterlacerHwWeave;
    case SunxiDeinterlacerModeBob: return SunxiDeinterlacerHwBob;
    case SunxiDeinterlacerModeMotion: return (d->Flags & SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS) ? SunxiDeinterlacerHwMotion2 : SunxiDeinterlacerHwMotion1;
    case SunxiDeinterlacerModeTnrOnly: return SunxiDeinterlacerHwTnrOnly;
    default: return 0u;
    }
}

uint32_t SunxiDeinterlacerValidate(const SUNXI_DEINTERLACER_PROCESS_DESC *d)
{
    if (!d || d->Size != sizeof(*d) || (d->Flags & ~SUNXI_DEINTERLACER_FLAGS_KNOWN) || d->Reserved || d->Reserved2) {
        return SunxiDeinterlacerCheckSize;
    }
    const uint32_t mode = SunxiDeinterlacerHwModeOf(d);
    if (mode == 0u) return SunxiDeinterlacerCheckMode;
    if (d->TnrLevel > SunxiDeinterlacerTnrLow) return SunxiDeinterlacerCheckMode;

    const uint32_t w = d->Width, h = d->Height;
    if (w < SUNXI_DEINTERLACER_MIN_WIDTH || w > SUNXI_DEINTERLACER_MAX_WIDTH || h < SUNXI_DEINTERLACER_MIN_HEIGHT || h > SUNXI_DEINTERLACER_MAX_HEIGHT ||
        (w % SUNXI_DEINTERLACER_SIZE_ALIGN) || (h % SUNXI_DEINTERLACER_SIZE_ALIGN)) {
        return SunxiDeinterlacerCheckDimensions;
    }

    const uint32_t f = d->Flags;
    const bool two = (f & SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS) != 0u;
    const bool tnr = (f & SUNXI_DEINTERLACER_FLAG_TNR) != 0u || mode == SunxiDeinterlacerHwTnrOnly;
    const uint32_t weaveFlags = SUNXI_DEINTERLACER_FLAG_WEAVE_F1 | SUNXI_DEINTERLACER_FLAG_WEAVE_F2 |
                                SUNXI_DEINTERLACER_FLAG_VIDEO_F1 | SUNXI_DEINTERLACER_FLAG_VIDEO_F2;

    /* Which surfaces the mode reads and writes. */
    bool wantPrev = false, wantNext = false, wantOut0 = false, wantOut1 = false;
    switch (mode) {
    case SunxiDeinterlacerHwWeave:
    case SunxiDeinterlacerHwBob:
        wantOut0 = true;
        break;
    case SunxiDeinterlacerHwMotion1:
        wantPrev = wantOut0 = true;
        break;
    case SunxiDeinterlacerHwMotion2:
        wantPrev = wantNext = wantOut0 = wantOut1 = true;
        break;
    default: /* TNR only */
        wantPrev = true;
        break;
    }
    if (mode != SunxiDeinterlacerHwMotion1 && mode != SunxiDeinterlacerHwMotion2 && (f & (SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS | SUNXI_DEINTERLACER_FLAG_TNR))) {
        return SunxiDeinterlacerCheckMode;
    }
    if (mode != SunxiDeinterlacerHwBob && (f & SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD)) return SunxiDeinterlacerCheckMode;
    if ((f & SUNXI_DEINTERLACER_FLAG_TNR_FIXED) && !tnr) return SunxiDeinterlacerCheckTnr;

    /* Film mode: the BSP detects it only in its two-output ("60 Hz") mode [A:1918-1928]. */
    if ((f & (SUNXI_DEINTERLACER_FLAG_FILM_MODE | weaveFlags)) && mode != SunxiDeinterlacerHwMotion2) return SunxiDeinterlacerCheckFilm;
    if ((f & weaveFlags) && !(f & SUNXI_DEINTERLACER_FLAG_FILM_MODE)) return SunxiDeinterlacerCheckFilm;
    if (((f & SUNXI_DEINTERLACER_FLAG_WEAVE_F1) && d->WeavePhase[0] > SUNXI_DEINTERLACER_WEAVE_NEXT) ||
        ((f & SUNXI_DEINTERLACER_FLAG_WEAVE_F2) && d->WeavePhase[1] > SUNXI_DEINTERLACER_WEAVE_NEXT)) {
        return SunxiDeinterlacerCheckFilm;
    }
    if ((!(f & SUNXI_DEINTERLACER_FLAG_WEAVE_F1) && d->WeavePhase[0]) || (!(f & SUNXI_DEINTERLACER_FLAG_WEAVE_F2) && d->WeavePhase[1])) {
        return SunxiDeinterlacerCheckFilm;
    }

    if (!Present(&d->Current) ||
        (wantPrev ? !Present(&d->Previous) : !Empty(&d->Previous)) ||
        (wantNext ? !Present(&d->Next) : !Empty(&d->Next)) ||
        (wantOut0 ? !Present(&d->Output[0]) : !Empty(&d->Output[0])) ||
        (wantOut1 ? !Present(&d->Output[1]) : !Empty(&d->Output[1])) ||
        (tnr ? !Present(&d->TnrOutput) : !Empty(&d->TnrOutput))) {
        return SunxiDeinterlacerCheckSurfaceSet;
    }
    if (two != wantNext) return SunxiDeinterlacerCheckSurfaceSet;

    const SUNXI_DEINTERLACER_SURFACE *in[3] = { &d->Previous, &d->Current, &d->Next };
    const SUNXI_DEINTERLACER_SURFACE *out[3] = { &d->Output[0], &d->Output[1], &d->TnrOutput };
    uint32_t st;

    /* Inputs: one format for all (one chroma order, same subsampling). */
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (!Present(in[i])) continue;
        if (in[i]->Format != d->Current.Format) return SunxiDeinterlacerCheckFormat;
        if ((st = CheckSurface(in[i], w, h, true)) != SunxiDeinterlacerCheckOk) return st;
        if (PlanesOverlapEachOther(in[i], w, h)) return SunxiDeinterlacerCheckOverlap;
    }
    /* Both fields of a DMA slot share one pitch even when they come
     * from adjacent pictures. */
    if (two && !tnr) {
        for (uint32_t slot = 0; slot < 2; ++slot)
            for (uint32_t plane = 0; plane < 2; ++plane)
                if (in[slot]->Plane[plane].Pitch != in[slot+1]->Plane[plane].Pitch)
                    return SunxiDeinterlacerCheckPitch;
    }
    const uint32_t inFmt = d->Current.Format;

    /*
     * Outputs. DIT: NV12 / NV21 / YUV420 planar / YUV422 planar (user
     * manual 14.4), same chroma subsampling as the input. TNR: planar only,
     * and with TNR the DIT outputs must be planar too [L:562-591].
     */
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (!Present(out[i])) continue;
        if ((st = CheckSurface(out[i], w, h, false)) != SunxiDeinterlacerCheckOk) return st;
        if (Is422(out[i]->Format) != Is422(inFmt)) return SunxiDeinterlacerCheckFormat;
        /* A733 DI301 hangs on planar 420 -> NV12/NV21 weave. Refuse
         * this conversion before programming the engine. */
        if (mode == SunxiDeinterlacerHwWeave && inFmt == SunxiDeinterlacerFmtYuv420p &&
            SemiPlanar(out[i]->Format)) return SunxiDeinterlacerCheckFormat;
        if (tnr && !Planar(out[i]->Format)) return SunxiDeinterlacerCheckTnr;
        if (PlanesOverlapEachOther(out[i], w, h)) return SunxiDeinterlacerCheckOverlap;
    }

    /* The engine has one output format and one set of output pitches for both DIT outputs [C:387-403]. */
    if (wantOut1) {
        const SUNXI_DEINTERLACER_SURFACE *a = &d->Output[0], *b = &d->Output[1];
        if (a->Format != b->Format || a->Plane[0].Pitch != b->Plane[0].Pitch || a->Plane[1].Pitch != b->Plane[1].Pitch) {
            return SunxiDeinterlacerCheckOutputPair;
        }
    }

    /* One chroma order (FMT bit 28) for every semi-planar surface [R:159]. */
    {
        uint32_t semi = SunxiDeinterlacerFmtNone;
        const SUNXI_DEINTERLACER_SURFACE *all[6] = { in[0], in[1], in[2], out[0], out[1], out[2] };
        for (uint32_t i = 0u; i < 6u; ++i) {
            if (!Present(all[i]) || !SemiPlanar(all[i]->Format)) continue;
            if (semi == SunxiDeinterlacerFmtNone) semi = all[i]->Format;
            else if (semi != all[i]->Format) return SunxiDeinterlacerCheckChromaOrder;
        }
    }

    /* Outputs overlap neither each other nor an input (inputs may repeat). */
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (!Present(out[i])) continue;
        for (uint32_t j = 0u; j < 3u; ++j) {
            if (Present(in[j]) && SurfacesOverlap(out[i], in[j], w, h)) return SunxiDeinterlacerCheckOverlap;
        }
        for (uint32_t j = i + 1u; j < 3u; ++j) {
            if (Present(out[j]) && SurfacesOverlap(out[i], out[j], w, h)) return SunxiDeinterlacerCheckOverlap;
        }
    }
    return SunxiDeinterlacerCheckOk;
}

static void ToHw(const SUNXI_DEINTERLACER_SURFACE *s, SUNXI_DEINTERLACER_HW_SURFACE *o)
{
    o->Format = s->Format;
    o->Addr[0] = s->Plane[0].Addr;
    o->Addr[1] = s->Plane[1].Addr;
    o->Addr[2] = s->Plane[2].Addr;
    o->Pitch[0] = s->Plane[0].Pitch;
    o->Pitch[1] = s->Plane[1].Pitch;
}

void SunxiDeinterlacerBuildJob(const SUNXI_DEINTERLACER_PROCESS_DESC *d, uint64_t mdIn, uint64_t mdOut, uint32_t mdPitch,
                     uint32_t tnrStrength, SUNXI_DEINTERLACER_HW_JOB *job)
{
    DiZero(job, sizeof(*job));
    job->Mode = SunxiDeinterlacerHwModeOf(d);
    job->Width = d->Width;
    job->Height = d->Height;
    job->TopFieldFirst = (d->Flags & SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST) != 0u;
    job->BaseField = (d->Flags & SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD) ? 1u : 0u;
    job->Tnr = (d->Flags & SUNXI_DEINTERLACER_FLAG_TNR) != 0u || job->Mode == SunxiDeinterlacerHwTnrOnly;
    job->Fmd = (d->Flags & SUNXI_DEINTERLACER_FLAG_FILM_MODE) != 0u;
    job->TnrStrength = tnrStrength;

    switch (job->Mode) {
    case SunxiDeinterlacerHwWeave:
    case SunxiDeinterlacerHwBob:
        ToHw(&d->Current, &job->In[SUNXI_DEINTERLACER_SLOT_P]);
        ToHw(&d->Output[0], &job->Out[1]);
        break;
    case SunxiDeinterlacerHwMotion1:
        ToHw(&d->Previous, &job->In[SUNXI_DEINTERLACER_SLOT_P]);
        ToHw(&d->Current, &job->In[SUNXI_DEINTERLACER_SLOT_C]);
        ToHw(&d->Output[0], &job->Out[1]);
        break;
    case SunxiDeinterlacerHwMotion2:
        ToHw(&d->Previous, &job->In[SUNXI_DEINTERLACER_SLOT_DI]);
        ToHw(&d->Current, &job->In[SUNXI_DEINTERLACER_SLOT_P]);
        ToHw(&d->Next, &job->In[SUNXI_DEINTERLACER_SLOT_C]);
        ToHw(&d->Output[0], &job->Out[0]);
        ToHw(&d->Output[1], &job->Out[1]);
        break;
    default:
        ToHw(&d->Previous, &job->In[SUNXI_DEINTERLACER_SLOT_P]);
        ToHw(&d->Current, &job->In[SUNXI_DEINTERLACER_SLOT_C]);
        break;
    }
    if (job->Tnr) ToHw(&d->TnrOutput, &job->TnrOut);

    if (job->Mode == SunxiDeinterlacerHwMotion1 || job->Mode == SunxiDeinterlacerHwMotion2 || job->Mode == SunxiDeinterlacerHwTnrOnly) {
        job->MdIn = mdIn;
        job->MdOut = mdOut;
        job->MdPitch = mdPitch;
    }

    if (d->Flags & SUNXI_DEINTERLACER_FLAG_WEAVE_F1) {
        job->InterPara |= SUNXI_DEINTERLACER_INTER_WEAVE_F1 |
                          ((uint32_t)(d->WeavePhase[0] & SUNXI_DEINTERLACER_INTER_PHASE_MASK) << SUNXI_DEINTERLACER_INTER_PHASE_F1_SHIFT);
    }
    if (d->Flags & SUNXI_DEINTERLACER_FLAG_WEAVE_F2) {
        job->InterPara |= SUNXI_DEINTERLACER_INTER_WEAVE_F2 |
                          ((uint32_t)(d->WeavePhase[1] & SUNXI_DEINTERLACER_INTER_PHASE_MASK) << SUNXI_DEINTERLACER_INTER_PHASE_F2_SHIFT);
    }
    if (d->Flags & SUNXI_DEINTERLACER_FLAG_VIDEO_F1) job->InterPara |= SUNXI_DEINTERLACER_INTER_VIDEO_F1;
    if (d->Flags & SUNXI_DEINTERLACER_FLAG_VIDEO_F2) job->InterPara |= SUNXI_DEINTERLACER_INTER_VIDEO_F2;
}

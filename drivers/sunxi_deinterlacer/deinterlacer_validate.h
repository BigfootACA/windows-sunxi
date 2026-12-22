/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_DEINTERLACER_VALIDATE_H
#define SUNXI_DEINTERLACER_VALIDATE_H

#include "deinterlacer_hw.h"

/*
 * Request descriptors of the DI kernel interface (sunxi_deinterlacer_interface.h)
 * and their checks. Plain C, host-tested (test_deinterlacer_validate.c).
 *
 * A request names every plane by device address (physical DRAM address,
 * or an IOVA below SUNXI_IOMMU_IDENTITY_BASE when sunxi_iommu translates
 * for the DI), its line pitch and the number of bytes the caller owns
 * behind that address. Nothing is started until every plane of every
 * surface fits its bytes, the outputs overlap neither each other nor an
 * input, and the mode has exactly the surfaces it uses.
 */

typedef struct _SUNXI_DEINTERLACER_PLANE {
    uint64_t Addr;          /* 0: no plane */
    uint64_t Bytes;         /* bytes the caller owns from Addr on */
    uint32_t Pitch;         /* line pitch in bytes */
    uint32_t Reserved;
} SUNXI_DEINTERLACER_PLANE;

typedef struct _SUNXI_DEINTERLACER_SURFACE {
    uint32_t Format;        /* SUNXI_DEINTERLACER_FORMAT; SunxiDeinterlacerFmtNone: no surface */
    uint32_t Reserved;
    SUNXI_DEINTERLACER_PLANE Plane[3];/* Y, then UV (NV12/NV21) or Cb, Cr (planar) */
} SUNXI_DEINTERLACER_SURFACE;

typedef enum _SUNXI_DEINTERLACER_MODE {
    SunxiDeinterlacerModeWeave = 1,   /* Current -> Output[0]: both fields woven */
    SunxiDeinterlacerModeBob = 2,     /* Current -> Output[0]: one field, the other line interpolated */
    SunxiDeinterlacerModeMotion = 3,  /* motion adaptive: Previous + Current (+ Next) -> Output[0] (+ [1]) */
    SunxiDeinterlacerModeTnrOnly = 4, /* Previous + Current -> TnrOutput */
} SUNXI_DEINTERLACER_MODE;

#define SUNXI_DEINTERLACER_FLAG_TOP_FIELD_FIRST   0x0001u /* field order of the input frames */
#define SUNXI_DEINTERLACER_FLAG_BOTTOM_FIELD      0x0002u /* bob: keep the bottom field (else the top one) */
#define SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS       0x0004u /* motion: Next given, one output per field */
#define SUNXI_DEINTERLACER_FLAG_TNR               0x0008u /* motion: also write the denoised frame to TnrOutput */
#define SUNXI_DEINTERLACER_FLAG_TNR_FIXED         0x0010u /* TNR strength fixed at the level's upper bound (else adaptive) */
#define SUNXI_DEINTERLACER_FLAG_FILM_MODE         0x0020u /* two outputs: film mode detection on, statistics returned */
#define SUNXI_DEINTERLACER_FLAG_WEAVE_F1          0x0100u /* film mode: weave output 0's field with WeavePhase[0] */
#define SUNXI_DEINTERLACER_FLAG_WEAVE_F2          0x0200u /* film mode: weave output 1's field with WeavePhase[1] */
#define SUNXI_DEINTERLACER_FLAG_VIDEO_F1          0x0400u /* film mode: video (not film) blocks in output 0's field */
#define SUNXI_DEINTERLACER_FLAG_VIDEO_F2          0x0800u
#define SUNXI_DEINTERLACER_FLAG_RESET_HISTORY     0x1000u /* forget the stream's motion / TNR history (seek, discontinuity) */
#define SUNXI_DEINTERLACER_FLAGS_KNOWN            0x1F3Fu

/* Weave partner of a field in film mode (BSP fw_ph tables: 0, 1, 2). */
#define SUNXI_DEINTERLACER_WEAVE_PREVIOUS         0u
#define SUNXI_DEINTERLACER_WEAVE_BOTH             1u
#define SUNXI_DEINTERLACER_WEAVE_NEXT             2u

typedef struct _SUNXI_DEINTERLACER_PROCESS_DESC {
    uint32_t Size;          /* sizeof(SUNXI_DEINTERLACER_PROCESS_DESC) */
    uint32_t Mode;          /* SUNXI_DEINTERLACER_MODE */
    uint32_t Flags;         /* SUNXI_DEINTERLACER_FLAG_* */
    uint32_t Width;         /* of every surface, 32..2048, multiple of 4 */
    uint32_t Height;        /* 32..1280, multiple of 4 */
    uint32_t TnrLevel;      /* SUNXI_DEINTERLACER_TNR_LEVEL */
    uint8_t WeavePhase[2];  /* SUNXI_DEINTERLACER_WEAVE_* for SUNXI_DEINTERLACER_FLAG_WEAVE_F1 / F2 */
    uint16_t Reserved;
    uint32_t Reserved2;
    SUNXI_DEINTERLACER_SURFACE Previous;
    SUNXI_DEINTERLACER_SURFACE Current;
    SUNXI_DEINTERLACER_SURFACE Next;
    SUNXI_DEINTERLACER_SURFACE Output[2];
    SUNXI_DEINTERLACER_SURFACE TnrOutput;
} SUNXI_DEINTERLACER_PROCESS_DESC;

/* Why a request was refused (0 = accepted). */
typedef enum _SUNXI_DEINTERLACER_CHECK {
    SunxiDeinterlacerCheckOk = 0,
    SunxiDeinterlacerCheckSize,        /* Size field, unknown flags, reserved fields */
    SunxiDeinterlacerCheckMode,
    SunxiDeinterlacerCheckDimensions,
    SunxiDeinterlacerCheckSurfaceSet,  /* a surface the mode uses is missing, or one it does not use is given */
    SunxiDeinterlacerCheckFormat,
    SunxiDeinterlacerCheckPlanes,      /* plane count of the format */
    SunxiDeinterlacerCheckPitch,
    SunxiDeinterlacerCheckAlignment,
    SunxiDeinterlacerCheckExtent,      /* a plane does not fit the bytes behind its address */
    SunxiDeinterlacerCheckAddress,     /* beyond the 40 address bits, or wraps */
    SunxiDeinterlacerCheckOverlap,     /* an output overlaps another output or an input */
    SunxiDeinterlacerCheckChromaOrder, /* NV12 and NV21 mixed: the engine has one chroma order */
    SunxiDeinterlacerCheckOutputPair,  /* the two outputs differ in format or pitch: the engine has one set */
    SunxiDeinterlacerCheckTnr,         /* TNR needs planar outputs and a planar TnrOutput */
    SunxiDeinterlacerCheckFilm,        /* film mode / weave flags outside the two-output motion mode, bad phase */
} SUNXI_DEINTERLACER_CHECK;

#define SUNXI_DEINTERLACER_ADDR_ALIGN     8u  /* plane address and pitch alignment (assumed; see PLAN.md) */

/* Checks a request; SunxiDeinterlacerCheckOk or the first reason found. */
uint32_t SunxiDeinterlacerValidate(const SUNXI_DEINTERLACER_PROCESS_DESC *d);

/* The hardware mode of an accepted request. */
uint32_t SunxiDeinterlacerHwModeOf(const SUNXI_DEINTERLACER_PROCESS_DESC *d);

/*
 * Maps an accepted request onto the engine's slots [L:276-380]:
 *   weave, bob:          Current -> P;                         Output[0] -> DIT 1
 *   motion, one output:  Previous -> P, Current -> C;          Output[0] -> DIT 1
 *   motion, two outputs: Previous -> DI, Current -> P, Next -> C; Output[0] -> DIT 0, [1] -> DIT 1
 *   TNR only:            Previous -> P, Current -> C;          TnrOutput
 * MdIn / MdOut / MdPitch: the stream's motion-flag buffers; TnrStrength 0..255.
 */
void SunxiDeinterlacerBuildJob(const SUNXI_DEINTERLACER_PROCESS_DESC *d, uint64_t mdIn, uint64_t mdOut, uint32_t mdPitch,
                     uint32_t tnrStrength, SUNXI_DEINTERLACER_HW_JOB *job);

/* Byte ranges of a surface's planes as [start, start + bytes needed); returns the count. */
typedef struct _SUNXI_DEINTERLACER_RANGE {
    uint64_t Start;
    uint64_t Bytes;
} SUNXI_DEINTERLACER_RANGE;
uint32_t SunxiDeinterlacerSurfaceRanges(const SUNXI_DEINTERLACER_SURFACE *s, uint32_t width, uint32_t height, SUNXI_DEINTERLACER_RANGE out[3]);

#endif

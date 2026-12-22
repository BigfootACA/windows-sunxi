/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_CEDAR_CORE_H
#define SUNXI_CEDAR_CORE_H

#include "cedar_validation.h"

/* The caller resolves and authorizes a claimant's allocation handle before
   populating this from the live binding, including its actual capacity.
   AllocationId is an opaque, nonzero identity issued by the binding owner.
   It is never an address or derived from one. */
typedef struct {
    uint64_t AllocationId;
    uint64_t AllocationBytes;
} SUNXI_CEDAR_ALLOCATION_BINDING;

typedef struct {
    uint32_t Width;
    uint32_t Height;
    uint32_t Format;
    uint32_t PlaneCount;
    uint64_t PlaneOffset[3];
    uint64_t PlanePitch[3];
} SUNXI_CEDAR_FRAME_LAYOUT;

/* Use a private caller-owned copy of the sample. Hold its contents stable
   through validation and consumption and retain backing storage until done. */
typedef struct {
    const uint8_t *Bytes;
    uint32_t Length;
} SUNXI_CEDAR_STAGED_SAMPLE;

/* Trusted caller policy selected for the exact linear format and use.
   Active alignments are nonzero byte or pixel multiples. An alignment of 1
   imposes no restriction. Offsets are relative to the allocation. */
typedef struct {
    uint32_t Format;
    uint32_t WidthAlignment;
    uint32_t HeightAlignment;
    uint64_t OffsetAlignment[3];
    uint64_t PitchAlignment[3];
} SUNXI_CEDAR_LINEAR_PROFILE;

typedef enum {
    SunxiCedarGenericLayout = 0,
    SunxiCedarProfileLayout
} SUNXI_CEDAR_LAYOUT_VALIDATION;

typedef struct {
    SUNXI_CEDAR_SURFACE Output;
    SUNXI_CEDAR_SURFACE_LAYOUT OutputLayout;
    SUNXI_CEDAR_BITSTREAM_INDEX Bitstream;
    SUNXI_CEDAR_LAYOUT_VALIDATION LayoutValidation;
} SUNXI_CEDAR_FRAME_SNAPSHOT;

/* The caller holds all inputs stable during this call. Keep the same sample
   backing and allocation binding alive for consumers of the read-only snapshot.
   A null profile selects generic validation. Profile validation covers only
   supplied linear layout rules. Hardware eligibility requires a separate
   authority for the format/modifier, allocation base, DMA, and resource lease.
   InvalidStorage leaves the snapshot untouched to preserve aliased input.
   Other failures clear a provided snapshot. */
SUNXI_CEDAR_RESULT SunxiCedarBuildFrameSnapshot(
    const SUNXI_CEDAR_ALLOCATION_BINDING *binding,
    const SUNXI_CEDAR_FRAME_LAYOUT *requested,
    const SUNXI_CEDAR_STAGED_SAMPLE *stagedSample,
    uint32_t sampleBudget, const SUNXI_CEDAR_LINEAR_PROFILE *profile,
    SUNXI_CEDAR_FRAME_SNAPSHOT *snapshot);

#endif

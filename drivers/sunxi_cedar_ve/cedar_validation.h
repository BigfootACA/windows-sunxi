/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_CEDAR_VALIDATION_H
#define SUNXI_CEDAR_VALIDATION_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef ULONG_PTR uintptr_t;
#ifndef UINTPTR_MAX
#define UINTPTR_MAX ((uintptr_t)~(uintptr_t)0)
#endif
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
#else
#include <stdint.h>
#endif

#define SUNXI_CEDAR_MAX_DIMENSION 8192u
#define SUNXI_CEDAR_MAX_SAMPLE_BYTES (16u * 1024u * 1024u)
#define SUNXI_CEDAR_MAX_UNITS 128u

typedef enum {
    SunxiCedarFormatNv12 = 1,
    SunxiCedarFormatI420 = 2
} SUNXI_CEDAR_FORMAT;

typedef enum {
    SunxiCedarValid = 0,
    SunxiCedarInvalidArgument,
    SunxiCedarUnsupportedFormat,
    SunxiCedarOutOfBounds,
    SunxiCedarOverlap,
    SunxiCedarMalformedBitstream,
    SunxiCedarTooManyUnits,
    SunxiCedarInvalidStorage,
    SunxiCedarLayoutAlignment
} SUNXI_CEDAR_RESULT;

/* AllocationId is opaque and owned by the caller. This API accepts no DMA address. */
typedef struct {
    uint64_t AllocationId;
    uint64_t AllocationBytes;
    uint32_t Width;
    uint32_t Height;
    uint32_t Format;
    uint32_t PlaneCount;
    uint64_t PlaneOffset[3];
    uint64_t PlanePitch[3];
} SUNXI_CEDAR_SURFACE;

typedef struct {
    uint64_t EndOffset[3];
    uint32_t PlaneRows[3];
    uint32_t PlaneRowBytes[3];
} SUNXI_CEDAR_SURFACE_LAYOUT;

typedef struct {
    uint32_t UnitCount;
    uint32_t TotalBytes;
} SUNXI_CEDAR_BITSTREAM_LAYOUT;

typedef struct {
    uint32_t PayloadOffset;
    uint32_t PayloadBytes;
} SUNXI_CEDAR_UNIT_SPAN;

typedef struct {
    SUNXI_CEDAR_BITSTREAM_LAYOUT Layout;
    SUNXI_CEDAR_UNIT_SPAN Units[SUNXI_CEDAR_MAX_UNITS];
} SUNXI_CEDAR_BITSTREAM_INDEX;

SUNXI_CEDAR_RESULT SunxiCedarValidateSurface(
    const SUNXI_CEDAR_SURFACE *surface,
    SUNXI_CEDAR_SURFACE_LAYOUT *layout);
/* Geometry and bounds for the linear layouts. The legacy wrapper also
   applies its four-byte offset and pitch rule. */
SUNXI_CEDAR_RESULT SunxiCedarValidateLinearSurface(
    const SUNXI_CEDAR_SURFACE *surface,
    SUNXI_CEDAR_SURFACE_LAYOUT *layout);
SUNXI_CEDAR_RESULT SunxiCedarValidateLengthPrefixedSample(
    const uint8_t *sample, uint32_t sampleBytes, uint32_t budget,
    SUNXI_CEDAR_BITSTREAM_LAYOUT *layout);

/* Payload offsets are relative to sample. Index storage must be disjoint
   from the input bytes. Failure clears the index if provided. */
SUNXI_CEDAR_RESULT SunxiCedarIndexLengthPrefixedSample(
    const uint8_t *sample, uint32_t sampleBytes, uint32_t budget,
    SUNXI_CEDAR_BITSTREAM_INDEX *index);

#endif

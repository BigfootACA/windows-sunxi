/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cedar_validation.h"
#include <string.h>

static SUNXI_CEDAR_RESULT ValidateLinearSurface(
    const SUNXI_CEDAR_SURFACE *s, SUNXI_CEDAR_SURFACE_LAYOUT *out,
    uint64_t alignmentMask)
{
    uint32_t planes;
    uint64_t previousEnd = 0;
    if (!s || !out || !s->AllocationId || !s->AllocationBytes)
        return SunxiCedarInvalidArgument;
    memset(out, 0, sizeof(*out));
    if (s->Format != SunxiCedarFormatNv12 && s->Format != SunxiCedarFormatI420)
        return SunxiCedarUnsupportedFormat;
    if (s->Width < 2 || s->Height < 2 ||
        s->Width > SUNXI_CEDAR_MAX_DIMENSION ||
        s->Height > SUNXI_CEDAR_MAX_DIMENSION ||
        (s->Width & 1) || (s->Height & 1))
        return SunxiCedarInvalidArgument;
    planes = s->Format == SunxiCedarFormatNv12 ? 2u : 3u;
    if (s->PlaneCount != planes)
        return SunxiCedarInvalidArgument;
    if (s->Format == SunxiCedarFormatNv12 &&
        s->PlanePitch[0] != s->PlanePitch[1])
        return SunxiCedarInvalidArgument;

    for (uint32_t i = 0; i < planes; ++i) {
        uint32_t rows = i == 0 ? s->Height : s->Height / 2;
        uint32_t rowBytes = (i == 0 || s->Format == SunxiCedarFormatNv12)
            ? s->Width : s->Width / 2;
        uint64_t bytes, end;
        if (s->PlanePitch[i] < rowBytes || (s->PlanePitch[i] & alignmentMask) ||
            (s->PlaneOffset[i] & alignmentMask))
            return SunxiCedarInvalidArgument;
        if (s->PlanePitch[i] > UINT64_MAX / rows)
            return SunxiCedarOutOfBounds;
        bytes = s->PlanePitch[i] * rows;
        if (s->PlaneOffset[i] > UINT64_MAX - bytes)
            return SunxiCedarOutOfBounds;
        end = s->PlaneOffset[i] + bytes;
        if (i && s->PlaneOffset[i] < previousEnd)
            return SunxiCedarOverlap;
        if (end > s->AllocationBytes)
            return SunxiCedarOutOfBounds;
        out->EndOffset[i] = end;
        out->PlaneRows[i] = rows;
        out->PlaneRowBytes[i] = rowBytes;
        previousEnd = end;
    }
    return SunxiCedarValid;
}

SUNXI_CEDAR_RESULT SunxiCedarValidateSurface(
    const SUNXI_CEDAR_SURFACE *surface, SUNXI_CEDAR_SURFACE_LAYOUT *layout)
{
    return ValidateLinearSurface(surface, layout, 3u);
}

SUNXI_CEDAR_RESULT SunxiCedarValidateLinearSurface(
    const SUNXI_CEDAR_SURFACE *surface, SUNXI_CEDAR_SURFACE_LAYOUT *layout)
{
    return ValidateLinearSurface(surface, layout, 0);
}

static SUNXI_CEDAR_RESULT ScanLengthPrefixedSample(
    const uint8_t *sample, uint32_t sampleBytes, uint32_t budget,
    SUNXI_CEDAR_BITSTREAM_LAYOUT *layout, SUNXI_CEDAR_UNIT_SPAN *units)
{
    uint32_t position = 0, unitCount = 0;
    if (!sample || sampleBytes < 5 || sampleBytes > budget ||
        sampleBytes > SUNXI_CEDAR_MAX_SAMPLE_BYTES)
        return SunxiCedarInvalidArgument;
    while (position < sampleBytes) {
        uint32_t size;
        if (sampleBytes - position < 4)
            return SunxiCedarMalformedBitstream;
        size = ((uint32_t)sample[position] << 24) |
            ((uint32_t)sample[position + 1] << 16) |
            ((uint32_t)sample[position + 2] << 8) |
            (uint32_t)sample[position + 3];
        position += 4;
        if (!size || size > sampleBytes - position)
            return SunxiCedarMalformedBitstream;
        if (unitCount == SUNXI_CEDAR_MAX_UNITS)
            return SunxiCedarTooManyUnits;
        if (units) {
            units[unitCount].PayloadOffset = position;
            units[unitCount].PayloadBytes = size;
        }
        ++unitCount;
        position += size;
    }
    layout->UnitCount = unitCount;
    layout->TotalBytes = sampleBytes;
    return SunxiCedarValid;
}

SUNXI_CEDAR_RESULT SunxiCedarValidateLengthPrefixedSample(
    const uint8_t *sample, uint32_t sampleBytes, uint32_t budget,
    SUNXI_CEDAR_BITSTREAM_LAYOUT *out)
{
    if (!out) return SunxiCedarInvalidArgument;
    memset(out, 0, sizeof(*out));
    return ScanLengthPrefixedSample(sample, sampleBytes, budget, out, NULL);
}

SUNXI_CEDAR_RESULT SunxiCedarIndexLengthPrefixedSample(
    const uint8_t *sample, uint32_t sampleBytes, uint32_t budget,
    SUNXI_CEDAR_BITSTREAM_INDEX *index)
{
    SUNXI_CEDAR_RESULT result;

    if (!index)
        return SunxiCedarInvalidArgument;
    memset(index, 0, sizeof(*index));
    result = ScanLengthPrefixedSample(sample, sampleBytes, budget,
        &index->Layout, index->Units);
    if (result != SunxiCedarValid)
        memset(index, 0, sizeof(*index));
    return result;
}

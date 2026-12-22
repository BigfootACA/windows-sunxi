/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cedar_core.h"
#include <string.h>

static int IsDisjoint(const SUNXI_CEDAR_FRAME_SNAPSHOT *snapshot,
    const void *input, size_t bytes)
{
    uintptr_t outputStart = (uintptr_t)snapshot;
    uintptr_t inputStart = (uintptr_t)input;

    if (!input || !bytes)
        return 1;
    if (bytes - 1 > UINTPTR_MAX - inputStart)
        return 0;
    if (outputStart <= inputStart)
        return inputStart - outputStart >= sizeof(*snapshot);
    return outputStart - inputStart >= bytes;
}

static int IsAligned(uint64_t value, uint64_t alignment)
{
    return alignment != 0 && value % alignment == 0;
}

static SUNXI_CEDAR_RESULT ValidateProfile(const SUNXI_CEDAR_SURFACE *surface,
    const SUNXI_CEDAR_LINEAR_PROFILE *profile)
{
    if (surface->Format != profile->Format)
        return SunxiCedarUnsupportedFormat;
    if (!IsAligned(surface->Width, profile->WidthAlignment) ||
        !IsAligned(surface->Height, profile->HeightAlignment))
        return SunxiCedarLayoutAlignment;

    for (uint32_t plane = 0; plane < surface->PlaneCount; ++plane) {
        if (!IsAligned(surface->PlaneOffset[plane], profile->OffsetAlignment[plane]) ||
            !IsAligned(surface->PlanePitch[plane], profile->PitchAlignment[plane]))
            return SunxiCedarLayoutAlignment;
    }
    return SunxiCedarValid;
}

SUNXI_CEDAR_RESULT SunxiCedarBuildFrameSnapshot(
    const SUNXI_CEDAR_ALLOCATION_BINDING *binding,
    const SUNXI_CEDAR_FRAME_LAYOUT *requested,
    const SUNXI_CEDAR_STAGED_SAMPLE *stagedSample,
    uint32_t sampleBudget, const SUNXI_CEDAR_LINEAR_PROFILE *profile,
    SUNXI_CEDAR_FRAME_SNAPSHOT *snapshot)
{
    SUNXI_CEDAR_RESULT result;

    if (!snapshot)
        return SunxiCedarInvalidArgument;
    if (!IsDisjoint(snapshot, binding, sizeof(*binding)) ||
        !IsDisjoint(snapshot, requested, sizeof(*requested)) ||
        !IsDisjoint(snapshot, stagedSample, sizeof(*stagedSample)) ||
        !IsDisjoint(snapshot, profile, sizeof(*profile)) ||
        (stagedSample && !IsDisjoint(snapshot, stagedSample->Bytes, stagedSample->Length)))
        return SunxiCedarInvalidStorage;

    memset(snapshot, 0, sizeof(*snapshot));
    if (!binding || !requested || !stagedSample)
        return SunxiCedarInvalidArgument;
    snapshot->Output.AllocationId = binding->AllocationId;
    snapshot->Output.AllocationBytes = binding->AllocationBytes;
    snapshot->Output.Width = requested->Width;
    snapshot->Output.Height = requested->Height;
    snapshot->Output.Format = requested->Format;
    snapshot->Output.PlaneCount = requested->PlaneCount;
    memcpy(snapshot->Output.PlaneOffset, requested->PlaneOffset,
        sizeof(snapshot->Output.PlaneOffset));
    memcpy(snapshot->Output.PlanePitch, requested->PlanePitch,
        sizeof(snapshot->Output.PlanePitch));

    result = SunxiCedarValidateLinearSurface(&snapshot->Output, &snapshot->OutputLayout);
    if (result == SunxiCedarValid && profile)
        result = ValidateProfile(&snapshot->Output, profile);
    if (result == SunxiCedarValid)
        result = SunxiCedarIndexLengthPrefixedSample(stagedSample->Bytes,
            stagedSample->Length, sampleBudget, &snapshot->Bitstream);
    if (result != SunxiCedarValid) {
        memset(snapshot, 0, sizeof(*snapshot));
        return result;
    }

    if (snapshot->Output.Format == SunxiCedarFormatNv12) {
        snapshot->Output.PlaneOffset[2] = 0;
        snapshot->Output.PlanePitch[2] = 0;
    }
    if (profile)
        snapshot->LayoutValidation = SunxiCedarProfileLayout;
    return SunxiCedarValid;
}

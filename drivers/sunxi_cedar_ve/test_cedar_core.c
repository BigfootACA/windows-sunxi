/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cedar_core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t goodBytes[] = {0, 0, 0, 2, 0x11, 0x22, 0, 0, 0, 1, 0x33};
static const SUNXI_CEDAR_STAGED_SAMPLE goodSample = {goodBytes, sizeof(goodBytes)};
static const SUNXI_CEDAR_ALLOCATION_BINDING binding = {19, 56};
static const SUNXI_CEDAR_FRAME_LAYOUT nv12 = {
    4, 4, SunxiCedarFormatNv12, 2, {0, 40, 3}, {8, 8, 1}
};

static void AssertClear(const SUNXI_CEDAR_FRAME_SNAPSHOT *snapshot)
{
    const unsigned char *bytes = (const unsigned char *)snapshot;
    for (size_t index = 0; index < sizeof(*snapshot); ++index)
        assert(bytes[index] == 0);
}

static void CheckGenericAndProfile(void)
{
    SUNXI_CEDAR_FRAME_LAYOUT requested = nv12;
    SUNXI_CEDAR_ALLOCATION_BINDING claim = binding;
    SUNXI_CEDAR_FRAME_SNAPSHOT snapshot;
    /* Logical-only fixtures, including an unaligned generic layout. */
    SUNXI_CEDAR_LINEAR_PROFILE profile = {
        SunxiCedarFormatNv12, 2, 4, {1, 4, 0}, {8, 8, 0}
    };

    requested.PlaneOffset[1] = 39;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &goodSample,
        sizeof(goodBytes), NULL, &snapshot) == SunxiCedarValid);
    assert(snapshot.LayoutValidation == SunxiCedarGenericLayout);
    assert(snapshot.Output.PlaneOffset[1] == 39 && snapshot.OutputLayout.EndOffset[1] == 55);
    assert(SunxiCedarValidateSurface(&snapshot.Output, &snapshot.OutputLayout) ==
        SunxiCedarInvalidArgument);
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarLayoutAlignment);
    AssertClear(&snapshot);
    puts("generic geometry and logical-only offset profile: PASS");

    requested = nv12;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarValid);
    claim.AllocationId = 0;
    requested.PlaneOffset[1] = 0;
    assert(snapshot.LayoutValidation == SunxiCedarProfileLayout);
    assert(snapshot.Output.AllocationId == 19 && snapshot.Output.AllocationBytes == 56);
    assert(snapshot.Output.PlaneOffset[1] == 40 && snapshot.OutputLayout.EndOffset[1] == 56);
    assert(snapshot.Output.PlaneOffset[2] == 0 && snapshot.Output.PlanePitch[2] == 0);
    assert(snapshot.Bitstream.Layout.TotalBytes == sizeof(goodBytes));
    assert(snapshot.Bitstream.Layout.UnitCount == 2);
    assert(snapshot.Bitstream.Units[0].PayloadOffset == 4 && snapshot.Bitstream.Units[0].PayloadBytes == 2);
    assert(snapshot.Bitstream.Units[1].PayloadOffset == 10 && snapshot.Bitstream.Units[1].PayloadBytes == 1);
    assert(snapshot.Bitstream.Units[2].PayloadOffset == 0 && snapshot.Bitstream.Units[2].PayloadBytes == 0);
    puts("logical-only profile, binding provenance fields, staged offsets: PASS");

    profile.PitchAlignment[1] = 16;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarLayoutAlignment);
    AssertClear(&snapshot);
    profile.PitchAlignment[1] = 0;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarLayoutAlignment);
    AssertClear(&snapshot);
    profile.PitchAlignment[1] = 8;
    profile.HeightAlignment = 8;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarLayoutAlignment);
    AssertClear(&snapshot);
    profile.HeightAlignment = 4;
    profile.WidthAlignment = 8;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarLayoutAlignment);
    AssertClear(&snapshot);
    profile.Format = SunxiCedarFormatI420;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &goodSample,
        sizeof(goodBytes), &profile, &snapshot) == SunxiCedarUnsupportedFormat);
    AssertClear(&snapshot);
    puts("per-plane pitch, zero alignment, dimensions and format mismatch: PASS");
}

static void CheckBoundsAndNull(void)
{
    SUNXI_CEDAR_ALLOCATION_BINDING claim = {19, UINT64_MAX};
    SUNXI_CEDAR_FRAME_LAYOUT requested = {
        8192, 8192, SunxiCedarFormatNv12, 2, {0, UINT64_C(8192) * 8192, 0}, {8192, 8192, 0}
    };
    SUNXI_CEDAR_FRAME_SNAPSHOT snapshot;
    SUNXI_CEDAR_STAGED_SAMPLE sample = goodSample;

    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarValid);
    requested.Width = 8193;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    requested.Width = 8194;
    requested.PlanePitch[0] = requested.PlanePitch[1] = 8194;
    requested.PlaneOffset[1] = UINT64_C(8194) * 8192;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    puts("8192 geometry accepted, 8193 and even 8194 rejected: PASS");

    requested = nv12;
    claim.AllocationBytes = 55;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarOutOfBounds);
    AssertClear(&snapshot);
    requested.PlaneOffset[1] = 31;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &requested, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarOverlap);
    AssertClear(&snapshot);
    claim.AllocationBytes = UINT64_MAX;
    requested = nv12;
    requested.PlanePitch[0] = requested.PlanePitch[1] = UINT64_MAX;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &requested, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarOutOfBounds);
    AssertClear(&snapshot);
    puts("allocation bounds, overlapping planes and pitch overflow: PASS");

    claim.AllocationBytes = binding.AllocationBytes;
    claim.AllocationId = 0;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &nv12, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    claim = binding;
    claim.AllocationBytes = 0;
    assert(SunxiCedarBuildFrameSnapshot(&claim, &nv12, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    sample.Length = 0;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    puts("zero ID, zero allocation, zero sample: PASS");

    sample = goodSample;
    assert(SunxiCedarBuildFrameSnapshot(NULL, &nv12, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    assert(SunxiCedarBuildFrameSnapshot(&binding, NULL, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, NULL, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length,
        NULL, NULL) == SunxiCedarInvalidArgument);
    sample.Bytes = NULL;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    puts("null binding, layout, sample, bytes and snapshot: PASS");

    sample = goodSample;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length - 1,
        NULL, &snapshot) == SunxiCedarInvalidArgument);
    AssertClear(&snapshot);
    puts("staged sample exceeding byte budget: PASS");
}

static void CheckAliasedStorage(void)
{
    struct {
        uint8_t Before[8];
        union {
            SUNXI_CEDAR_FRAME_SNAPSHOT Snapshot;
            SUNXI_CEDAR_ALLOCATION_BINDING Binding;
            SUNXI_CEDAR_FRAME_LAYOUT Layout;
            SUNXI_CEDAR_STAGED_SAMPLE Sample;
            SUNXI_CEDAR_LINEAR_PROFILE Profile;
        } Shared;
    } storage;
    unsigned char prior[sizeof(storage)];
    SUNXI_CEDAR_FRAME_SNAPSHOT *snapshot = &storage.Shared.Snapshot;
    SUNXI_CEDAR_STAGED_SAMPLE sample = {(const uint8_t *)snapshot + 1, 5};

    memset(&storage, 0xa5, sizeof(storage));
    memcpy(prior, &storage, sizeof(storage));
    assert(SunxiCedarBuildFrameSnapshot(&storage.Shared.Binding, &nv12, &goodSample,
        sizeof(goodBytes), NULL, snapshot) == SunxiCedarInvalidStorage);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &storage.Shared.Layout, &goodSample,
        sizeof(goodBytes), NULL, snapshot) == SunxiCedarInvalidStorage);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &storage.Shared.Sample,
        sizeof(goodBytes), NULL, snapshot) == SunxiCedarInvalidStorage);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &goodSample,
        sizeof(goodBytes), &storage.Shared.Profile, snapshot) == SunxiCedarInvalidStorage);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length,
        NULL, snapshot) == SunxiCedarInvalidStorage);
    sample.Bytes = (const uint8_t *)&storage;
    sample.Length = (uint32_t)((uintptr_t)snapshot - (uintptr_t)sample.Bytes + 1);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length,
        NULL, snapshot) == SunxiCedarInvalidStorage);
    assert(memcmp(prior, &storage, sizeof(storage)) == 0);
    puts("aliased descriptors and partial sample overlap preserve input/output: PASS");

    memcpy(storage.Before, goodBytes, 5);
    sample.Length = sizeof(storage.Before);
    storage.Before[5] = 0;
    storage.Before[6] = 0;
    storage.Before[7] = 0;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &nv12, &sample, sample.Length,
        NULL, snapshot) == SunxiCedarMalformedBitstream);
    AssertClear(snapshot);
    assert(memcmp(storage.Before, goodBytes, 5) == 0);
    puts("adjacent staged input preserved and ordinary failure cleared: PASS");
}

static void CheckUnitLimit(void)
{
    uint8_t bytes[5u * (SUNXI_CEDAR_MAX_UNITS + 1u)] = {0};
    SUNXI_CEDAR_STAGED_SAMPLE sample = {bytes, sizeof(bytes) - 5};
    const SUNXI_CEDAR_FRAME_LAYOUT i420 = {
        4, 4, SunxiCedarFormatI420, 3, {0, 16, 20}, {4, 2, 2}
    };
    const SUNXI_CEDAR_LINEAR_PROFILE logicalI420 = {
        SunxiCedarFormatI420, 2, 2, {1, 1, 1}, {4, 2, 2}
    };
    SUNXI_CEDAR_BITSTREAM_LAYOUT legacy;
    SUNXI_CEDAR_FRAME_SNAPSHOT snapshot;
    const uint32_t last = SUNXI_CEDAR_MAX_UNITS - 1;

    for (uint32_t index = 3; index < sizeof(bytes); index += 5)
        bytes[index] = 1;

    assert(SunxiCedarBuildFrameSnapshot(&binding, &i420, &sample, sizeof(bytes),
        &logicalI420, &snapshot) == SunxiCedarValid);
    assert(snapshot.OutputLayout.EndOffset[2] == 24);
    assert(snapshot.Bitstream.Layout.UnitCount == SUNXI_CEDAR_MAX_UNITS);
    assert(snapshot.Bitstream.Units[last].PayloadOffset == last * 5 + 4);
    assert(snapshot.Bitstream.Units[last].PayloadBytes == 1);
    sample.Length = sizeof(bytes);
    assert(SunxiCedarBuildFrameSnapshot(&binding, &i420, &sample, sizeof(bytes),
        &logicalI420, &snapshot) == SunxiCedarTooManyUnits);
    AssertClear(&snapshot);
    assert(SunxiCedarValidateLengthPrefixedSample(bytes, sizeof(bytes),
        sizeof(bytes), &legacy) == SunxiCedarTooManyUnits);
    assert(legacy.UnitCount == 0 && legacy.TotalBytes == 0);
    bytes[sizeof(bytes) - 2] = 2;
    assert(SunxiCedarBuildFrameSnapshot(&binding, &i420, &sample, sizeof(bytes),
        &logicalI420, &snapshot) == SunxiCedarMalformedBitstream);
    AssertClear(&snapshot);
    memset(&snapshot.Bitstream, 0xff, sizeof(snapshot.Bitstream));
    assert(SunxiCedarIndexLengthPrefixedSample(bytes, sizeof(bytes), sizeof(bytes),
        &snapshot.Bitstream) == SunxiCedarMalformedBitstream);
    AssertClear(&snapshot);
    puts("logical-only I420 profile, 128/129 units and malformed precedence: PASS");
}

int main(void)
{
    CheckGenericAndProfile();
    CheckBoundsAndNull();
    CheckAliasedStorage();
    CheckUnitLimit();
    return 0;
}

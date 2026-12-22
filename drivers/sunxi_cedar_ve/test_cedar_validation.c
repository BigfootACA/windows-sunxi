/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cedar_validation.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static SUNXI_CEDAR_SURFACE Nv12(void)
{
    SUNXI_CEDAR_SURFACE s = {0};
    s.AllocationId=1; s.AllocationBytes=24; s.Width=4; s.Height=4;
    s.Format=SunxiCedarFormatNv12; s.PlaneCount=2;
    s.PlaneOffset[0]=0; s.PlanePitch[0]=4;
    s.PlaneOffset[1]=16; s.PlanePitch[1]=4;
    return s;
}
int main(void)
{
    SUNXI_CEDAR_SURFACE_LAYOUT layout;
    SUNXI_CEDAR_SURFACE s = Nv12();
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarValid);
    assert(layout.EndOffset[0]==16 && layout.EndOffset[1]==24 &&
        layout.PlaneRows[1]==2 && layout.PlaneRowBytes[1]==4);
    s.Format=SunxiCedarFormatI420; s.PlaneCount=3;
    s.PlanePitch[1]=4; s.PlanePitch[2]=4;
    s.PlaneOffset[1]=16; s.PlaneOffset[2]=24; s.AllocationBytes=32;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarValid);
    assert(layout.EndOffset[2]==32 && layout.PlaneRowBytes[1]==2);
    s=Nv12(); s.Format=SunxiCedarFormatI420;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarInvalidArgument);
    s=Nv12(); s.Format=99;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarUnsupportedFormat);
    s=Nv12(); s.PlaneOffset[1]=12;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarOverlap);
    s=Nv12(); s.AllocationBytes=23;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarOutOfBounds);
    s=Nv12(); s.Width=3;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarInvalidArgument);
    s=Nv12(); s.PlanePitch[1]=8;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarInvalidArgument);
    s=Nv12(); s.PlaneOffset[1]=UINT64_MAX-3; s.AllocationBytes=UINT64_MAX;
    assert(SunxiCedarValidateSurface(&s,&layout)==SunxiCedarOutOfBounds);

    const uint8_t good[]={0,0,0,2,0x11,0x22,0,0,0,1,0x33};
    SUNXI_CEDAR_BITSTREAM_LAYOUT stream;
    assert(SunxiCedarValidateLengthPrefixedSample(good,sizeof(good),128,&stream)==SunxiCedarValid);
    assert(stream.UnitCount==2 && stream.TotalBytes==sizeof(good));
    const uint8_t shortUnit[]={0,0,0,2,0x11};
    assert(SunxiCedarValidateLengthPrefixedSample(shortUnit,sizeof(shortUnit),128,&stream)==SunxiCedarMalformedBitstream);
    const uint8_t emptyUnit[]={0,0,0,0,0x11};
    assert(SunxiCedarValidateLengthPrefixedSample(emptyUnit,sizeof(emptyUnit),128,&stream)==SunxiCedarMalformedBitstream);
    const uint8_t noPayload[]={0,0,0,1,0x11,0};
    assert(SunxiCedarValidateLengthPrefixedSample(noPayload,sizeof(noPayload),128,&stream)==SunxiCedarMalformedBitstream);
    assert(SunxiCedarValidateLengthPrefixedSample(good,sizeof(good),10,&stream)==SunxiCedarInvalidArgument);
    puts("Cedar typed surface and opaque bitstream bounds: PASS");
}

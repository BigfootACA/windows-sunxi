/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "plan.h"
static const struct timing profiles[]={
    {148500000,1920,88,44,148,1080,4,5,36,3,16},
    {74250000,1280,110,40,220,720,5,5,20,3,4}
};
static bool equal(const struct timing *a,const struct timing *b)
{
    return a->hz==b->hz && a->width==b->width && a->hfront==b->hfront &&
        a->hsync==b->hsync && a->hback==b->hback && a->height==b->height &&
        a->vfront==b->vfront && a->vsync==b->vsync && a->vback==b->vback &&
        a->flags==b->flags && a->vic==b->vic;
}
static int profile(const struct timing *t)
{
    for(unsigned i=0;i<2;i++)if(equal(t,&profiles[i]))return (int)i;
    return -1;
}
enum disposition plan_mode(const struct timing *current,const struct timing *desired,
    const struct timing *sink,size_t count,uint32_t reference_hz,
    const struct scanout *surface,struct mode_plan *out)
{
    if(!out)return invalid_timing;
    *out=(struct mode_plan){0};
    if(!current || !desired || profile(current)<0 || profile(desired)<0)return invalid_timing;
    if(reference_hz!=26000000)return unsupported_clock;
    const bool same=equal(current,desired);
    if(!same){
        bool found=false;
        if(!sink || count>256)return sink_unconfirmed;
        for(size_t i=0;i<count;i++)if(equal(desired,&sink[i])){found=true;break;}
        if(!found)return sink_unconfirmed;
    }
    const uint64_t limit=UINT64_C(1)<<32;
    if(!surface || !surface->exclusive || !surface->contiguous || !surface->reserved_wc ||
       !surface->xrgb8888 || !surface->address || (surface->address&3) ||
       !surface->capacity || surface->address>=limit || surface->capacity>limit-surface->address ||
       (surface->pitch&3) || surface->pitch<current->width*4 ||
       (uint64_t)surface->pitch*current->height>surface->capacity)return invalid_surface;
    const uint64_t bytes=(uint64_t)surface->pitch*desired->height;
    if(surface->pitch<desired->width*4 || bytes>surface->capacity)return replacement_required;
    out->htotal=desired->width+desired->hfront+desired->hsync+desired->hback;
    out->vtotal=desired->height+desired->vfront+desired->vsync+desired->vback;
    out->scanout_bytes=bytes;
    // Vendor's 24 MHz reference entry uses N=0x62. Recalculate the feedback
    // factor at the confirmed 26 MHz reference; pixel clock is the nominal mode.
    out->wrapper_n=((0x62u+1)*24+13)/26-1;
    out->wrapper_p=desired->vic==16?0x0f:0x1f;
    return same?same_mode:switch_candidate;
}

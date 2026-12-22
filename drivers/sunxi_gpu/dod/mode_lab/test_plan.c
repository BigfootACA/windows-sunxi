/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "plan.h"
#include <assert.h>
int main(void)
{
    struct timing hd={148500000,1920,88,44,148,1080,4,5,36,3,16};
    struct timing small={74250000,1280,110,40,220,720,5,5,20,3,4};
    struct scanout fb={0x40000000,0x7e9000,7680,true,true,true,true};
    struct mode_plan p;
    assert(plan_mode(&hd,&hd,0,0,26000000,&fb,&p)==same_mode);
    assert(p.htotal==2200&&p.vtotal==1125&&p.scanout_bytes==0x7e9000&&p.wrapper_n==90&&p.wrapper_p==15);
    assert(plan_mode(&hd,&small,0,0,26000000,&fb,&p)==sink_unconfirmed);
    assert(plan_mode(&hd,&small,&hd,1,26000000,&fb,&p)==sink_unconfirmed);
    assert(plan_mode(&hd,&small,&small,1,26000000,&fb,&p)==switch_candidate);
    assert(p.htotal==1650&&p.vtotal==750&&p.scanout_bytes==7680u*720&&p.wrapper_n==90&&p.wrapper_p==31);
    assert(plan_mode(&hd,&small,&small,1,24000000,&fb,&p)==unsupported_clock);
    struct timing bad=small;bad.hfront=UINT32_MAX;
    assert(plan_mode(&hd,&bad,&bad,1,26000000,&fb,&p)==invalid_timing);
    bad=small;bad.flags=1;assert(plan_mode(&hd,&bad,&bad,1,26000000,&fb,&p)==invalid_timing);
    bad=small;bad.vsync=0;assert(plan_mode(&hd,&bad,&bad,1,26000000,&fb,&p)==invalid_timing);
    bad=small;bad.width++;assert(plan_mode(&hd,&bad,&bad,1,26000000,&fb,&p)==invalid_timing);
    fb.capacity--;assert(plan_mode(&hd,&hd,0,0,26000000,&fb,&p)==invalid_surface);fb.capacity++;
    fb.address=(UINT64_C(1)<<32)-fb.capacity;assert(plan_mode(&hd,&hd,0,0,26000000,&fb,&p)==same_mode);
    fb.address++;assert(plan_mode(&hd,&hd,0,0,26000000,&fb,&p)==invalid_surface);
    fb=(struct scanout){0x40000000,5120u*720,5120,true,true,true,true};
    assert(plan_mode(&small,&hd,&hd,1,26000000,&fb,&p)==replacement_required);
    fb.reserved_wc=false;assert(plan_mode(&small,&small,0,0,26000000,&fb,&p)==invalid_surface);
}

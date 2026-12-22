/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "transaction.h"
static bool resources(const struct authority *a)
{
    const struct aperture expected[]={{0x05000000,0x400000},{0x05510000,0x1000},
        {0x05730000,0x1000},{0x05520000,0x100000}};
    if(!a || !a->device_exclusive || !a->clocks_retained || !a->irq_owned ||
        !a->latch_verified || !a->rollback_verified)return false;
    for(unsigned i=0;i<4;i++)if(expected[i].base!=a->maps[i].base ||
        expected[i].bytes!=a->maps[i].bytes)return false;
    return true;
}
static bool geometry(const struct transaction_io *io,const struct timing *t,const struct scanout *fb)
{
    uint32_t size=((t->height-1)<<16)|(t->width-1);
    const uint32_t pair[][2]={{0x8108,size},{0x1c1004,size},{0x1c100c,fb->pitch},
        {0x1c1010,(uint32_t)fb->address},{0x1c1080,0},{0x1c1088,size},{0x281008,size},{0x28108c,size}};
    for(unsigned i=0;i<sizeof(pair)/sizeof(pair[0]);i++)
        if(!io->write(io->context,de352,pair[i][0],UINT32_MAX,pair[i][1]))return false;
    return true;
}
static bool timing_regs(const struct transaction_io *io,const struct timing *t,const struct mode_plan *p)
{
    uint32_t v=p->vtotal*2;
    const uint32_t pair[][2]={{0x98,v},{0x9c,((t->width-1)<<16)|(t->height-1)},
        {0xa0,((p->htotal-1)<<16)|(t->hsync+t->hback-1)},
        {0xa4,(v<<16)|(t->vsync+t->vback-1)},{0xa8,((t->hsync-1)<<16)|(t->vsync-1)}};
    for(unsigned i=0;i<sizeof(pair)/sizeof(pair[0]);i++)
        if(!io->write(io->context,tv0,pair[i][0],UINT32_MAX,pair[i][1]))return false;
    return io->write(io->context,tv0,0x88,0x07000000,0x07000000);
}
static bool pll(const struct transaction_io *io,const struct mode_plan *p)
{
    const uint32_t pair[][3]={{0xe0020,1u<<27,0},{0xe0020,0x7fffe2,(p->wrapper_p<<16)|(p->wrapper_n<<8)},
        {0xe0028,UINT32_MAX,0x35000},{0xe002c,UINT32_MAX,0x80000000},{0xe0030,UINT32_MAX,0x30000000},
        {0xe0020,1u<<31,1u<<31},{0xe0020,1u<<30,1u<<30},{0xe0024,1u<<7,1u<<7},{0xe0020,1u<<29,1u<<29}};
    for(unsigned i=0;i<sizeof(pair)/sizeof(pair[0]);i++)
        if(!io->write(io->context,hdmi0,pair[i][0],pair[i][1],pair[i][2]))return false;
    return true;
}
static bool hdmi_timing(const struct transaction_io *io,const struct timing *t)
{
    // DW frame composer byte-addressed pairs are low byte first.
    const uint32_t pairs[][2]={{0x1001,t->width},{0x1003,t->hfront+t->hsync+t->hback},
        {0x1005,t->height},{0x1008,t->hfront},{0x100a,t->hsync}};
    for(unsigned i=0;i<5;i++){
        if(!io->hdmi_byte(io->context,pairs[i][0],(uint8_t)pairs[i][1]) ||
           !io->hdmi_byte(io->context,pairs[i][0]+1,(uint8_t)(pairs[i][1]>>8)))return false;
    }
    return io->hdmi_byte(io->context,0x1007,(uint8_t)(t->vfront+t->vsync+t->vback)) &&
           io->hdmi_byte(io->context,0x100c,(uint8_t)t->vfront) &&
           io->hdmi_byte(io->context,0x100d,(uint8_t)t->vsync) &&
           io->hdmi_byte(io->context,0x101c,(uint8_t)t->vic);
}
static bool phy_profile(const struct transaction_io *io,const struct timing *t)
{
    const uint8_t index[]={6,16,17,25,14,9};
    const uint16_t value[][6]={{1,0x2080,0x020a,7,0x8160,0x8188},{2,0x1142,0x0214,7,0x8160,0x8188}};
    for(unsigned i=0;i<6;i++)if(!io->phy_word(io->context,index[i],value[t->vic==4][i],5000))return false;
    return true;
}
bool mode_backend_ready(const struct authority *a,const struct transaction_io *io)
{
    return resources(a) && a->reference_hz==26000000 && io && io->begin && io->finish && io->sink && io->phase &&
        io->write && io->hdmi_byte && io->phy_word && io->rollback;
}
enum outcome transact(const struct authority *a,const struct transaction_io *io,uint64_t generation,
    const struct timing *old,const struct timing *next,const struct scanout *fb,const struct scanout *replacement)
{
    struct mode_plan p;
    if(!mode_backend_ready(a,io)||!old||!next||!generation)return refused;
    unsigned bit=next->vic==16?2:1;
    if(!io->sink(io->context,generation,bit))return refused;
    enum disposition d=plan_mode(old,next,next,1,a->reference_hz,fb,&p);
    if(d==same_mode)return unchanged;
    const struct scanout *target=fb;
    if(d==replacement_required && replacement){
        if(plan_mode(next,next,NULL,0,a->reference_hz,replacement,&p)!=same_mode ||
           (fb->address<replacement->address+replacement->capacity && replacement->address<fb->address+fb->capacity))return refused;
        target=replacement;d=switch_candidate;
    }
    if(d!=switch_candidate || !io->begin(io->context,old,fb))return refused;
    enum outcome result=refused;
    for(enum phase s=mute_and_quiesce;s<=unmute_link;s++){
        if(!io->sink(io->context,generation,bit))break;
        result=recovery_required; // Even a failed mute can have changed the transmitter.
        if(s==program_de && !geometry(io,next,target))break;
        if(s==program_tcon && !timing_regs(io,next,&p))break;
        if(s==program_hdmi && !hdmi_timing(io,next))break;
        if(s==program_phy && !phy_profile(io,next))break;
        if(s==retune_pll && !pll(io,&p))break;
        if(!io->phase(io->context,s,next,s==retune_pll?20000:100000))break;
        if(s==retune_pll && !io->write(io->context,hdmi0,0xe0020,1u<<27,1u<<27))break;
        if(s==unmute_link && io->sink(io->context,generation,bit))result=applied;
    }
    if(result==recovery_required && io->rollback(io->context,old,fb,200000))result=restored;
    io->finish(io->context,result);
    return result;
}

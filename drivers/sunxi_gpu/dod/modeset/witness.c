/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "witness.h"

static bool valid_io(const struct witness_io *io)
{
    return io && io->authorized && io->read && io->ack_de && io->now_us && io->pause_us;
}
enum witness_result witness_arm(const struct witness_io *io,uint64_t gen,enum witness_path path,
    struct witness_ticket *ticket)
{
    if(!ticket)return witness_invalid;
    ticket->armed=false;
    if(!valid_io(io)||!gen||(path!=direct_gop&&path!=owned_rcq))return witness_invalid;
    if(!io->authorized(io->context,gen))return witness_lost;
    uint32_t mask=path==owned_rcq?5u:1u,sts;
    if(!io->ack_de(io->context,mask)||!io->read(io->context,de352,0x8104,&sts))return witness_io_error;
    if(sts&mask)return witness_invalid; /* cannot distinguish baseline from new completion */
    ticket->generation=gen;ticket->path=path;ticket->armed=true;
    return witness_observed;
}
static bool geometry(const struct witness_io *io,const struct timing *t,const struct scanout *fb,bool *matches)
{
    const uint32_t size=((t->height-1)<<16)|(t->width-1);
    const uint32_t expected[][2]={{0x8108,size},{0x1c1004,size},{0x1c100c,fb->pitch},
        {0x1c1010,(uint32_t)fb->address},{0x1c1088,size},{0x281008,size},{0x28108c,size}};
    *matches=true;
    for(unsigned n=0;n<sizeof(expected)/sizeof(expected[0]);n++){
        uint32_t value;
        if(!io->read(io->context,de352,expected[n][0],&value))return false;
        if(value!=expected[n][1])*matches=false;
    }
    return true;
}
enum witness_result witness_wait(const struct witness_io *io,struct witness_ticket *ticket,
    const struct timing *t,const struct scanout *fb,bool active)
{
    struct mode_plan plan;
    if(!ticket||!ticket->armed)return witness_invalid;
    ticket->armed=false;
    if(!valid_io(io)||plan_mode(t,t,NULL,0,26000000,fb,&plan)!=same_mode)return witness_invalid;
    uint32_t prev=0,wraps=0;bool sampling=false,rising=false;
    const uint32_t mask=ticket->path==owned_rcq?5u:1u;
    uint64_t start=io->now_us(io->context),last=start,first_wrap=0;
    for(unsigned n=0;n<2000;n++){
        uint64_t now=io->now_us(io->context);
        if(now<last||now-start>=100000)return witness_timeout;
        if(!io->authorized(io->context,ticket->generation))return witness_lost;
        uint32_t pll,sts,line,irq;
        if(!io->read(io->context,hdmi0,0xe0040,&pll)||!io->read(io->context,de352,0x8104,&sts)||
           !io->read(io->context,tv0,0x04,&irq)||!io->read(io->context,tv0,0xfc,&line))return witness_io_error;
        if(irq&0xffff0000u)return witness_lost;
        line&=0xfff;
        bool matches;
        if(!geometry(io,t,fb,&matches))return witness_io_error;
        if((pll&1)&&(sts&mask)==mask&&matches&&line<plan.vtotal){
            if(sampling&&now-last<2000){
                if(line>prev)rising=true;
                if(rising&&prev>3*plan.vtotal/4&&line<plan.vtotal/4){
                    if(!wraps)first_wrap=now;
                    wraps++;rising=false;
                    if(wraps>=2&&now-first_wrap>=15000){
                        if(!io->authorized(io->context,ticket->generation))return witness_lost;
                        return active?witness_verified:witness_observed;
                    }
                }
            }else{wraps=0;rising=false;}
            sampling=true;prev=line;
        }else{sampling=false;wraps=0;rising=false;}
        last=now;io->pause_us(io->context,100);
    }
    return witness_timeout;
}

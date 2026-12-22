/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "witness.h"
#include <assert.h>

struct model {uint64_t time;uint32_t status,ack,irq;bool locked,stuck,mismatch,io_error,drop,rcq;};
static bool current(void *c,uint64_t gen){struct model *m=c;return gen==7&&(!m->drop||m->time<20000);}
static bool readreg(void *c,enum block b,uint32_t off,uint32_t *val)
{
    struct model *m=c;if(m->io_error)return false;
    if(b==tv0){*val=off==4?m->irq:(m->stuck?0:(uint32_t)((m->time%16667)*750/16667));return true;}
    if(b==hdmi0){assert(off==0xe0040);*val=m->locked;return true;}
    assert(b==de352);
    switch(off){
    case 0x8104:*val=m->status;break;
    case 0x1c100c:*val=7680;break;
    case 0x1c1010:*val=0x40000000;break;
    default:*val=(719u<<16)|(m->mismatch?1278:1279);break;
    }return true;
}
static bool ack(void *c,uint32_t bits){struct model *m=c;m->status&=~bits;m->ack=bits;return true;}
static uint64_t now(void *c){return ((struct model *)c)->time;}
static void pause_us(void *c,uint32_t us){struct model *m=c;m->time+=us;m->status|=m->rcq?5u:1u;}
static enum witness_result run(struct model m,enum witness_path path,bool active)
{
    const struct timing t={74250000,1280,110,40,220,720,5,5,20,3,4};
    const struct scanout fb={0x40000000,0x7e9000,7680,true,true,true,true};
    struct witness_io io={&m,current,readreg,ack,now,pause_us};struct witness_ticket ticket={0};
    m.status=13;
    enum witness_result result=witness_arm(&io,7,path,&ticket);
    if(result!=witness_observed)return result;
    assert(m.ack==(path==owned_rcq?5u:1u));assert(m.status&8u);
    result=witness_wait(&io,&ticket,&t,&fb,active);
    assert(!ticket.armed&&witness_wait(&io,&ticket,&t,&fb,active)==witness_invalid);
    return result;
}
int main(void)
{
    assert(run((struct model){.locked=true},direct_gop,true)==witness_verified);
    assert(run((struct model){.locked=true},direct_gop,false)==witness_observed);
    assert(run((struct model){.locked=true,.rcq=true},owned_rcq,true)==witness_verified);
    assert(run((struct model){.locked=true},owned_rcq,true)==witness_timeout);
    assert(run((struct model){.locked=true,.drop=true},direct_gop,true)==witness_lost);
    assert(run((struct model){.locked=true,.irq=1u<<30},direct_gop,true)==witness_lost);
    assert(run((struct model){.locked=true,.mismatch=true},direct_gop,true)==witness_timeout);
    assert(run((struct model){.locked=true,.stuck=true},direct_gop,true)==witness_timeout);
    assert(run((struct model){0},direct_gop,true)==witness_timeout);
    assert(run((struct model){.io_error=true},direct_gop,true)==witness_io_error);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "transaction.h"
#include <assert.h>
struct mock {int fail,loss,calls,writes,undo,finished,failwrite;bool rollback_ok;};
static bool begin(void *c,const struct timing *t,const struct scanout *fb){(void)c;return t->vic==16&&fb->pitch==7680;}
static void finish(void *c,enum outcome r){(void)r;((struct mock*)c)->finished++;}
static bool sink(void *c,uint64_t gen,unsigned bit){struct mock*m=c;return gen==1&&bit==1&&m->calls!=m->loss;}
static bool write32(void *c,enum block b,uint32_t o,uint32_t mask,uint32_t v){
    struct mock*m=c;m->writes++;assert(!(o&3)&&!(v&~mask)&&b!=vo1);
    if(b==de352&&o==0x8108)assert(v==((719u<<16)|1279));
    if(b==tv0&&o==0xa4)assert(v==((1500u<<16)|24));
    return m->writes!=m->failwrite;
}
static bool byte(void *c,uint32_t off,uint8_t v){(void)c;assert(off>=0x1001&&off<=0x101c);if(off==0x101c)assert(v==4);return true;}
static bool word(void *c,uint8_t index,uint16_t v,uint32_t timeout){(void)c;if(index==6)assert(v==2);return timeout==5000;}
static bool step(void *c,enum phase s,const struct timing *t,uint32_t us){
    struct mock*m=c;assert(t->vic==4 && us==(s==retune_pll?20000u:100000u));m->calls++;return (int)s!=m->fail;
}
static bool undo(void *c,const struct timing *old,const struct scanout *fb,uint32_t limit){
    struct mock*m=c;assert(old->vic==16 && fb->pitch==7680&&limit==200000);m->undo++;return m->rollback_ok;
}
int main(void){
    const struct timing old={148500000,1920,88,44,148,1080,4,5,36,3,16},next={74250000,1280,110,40,220,720,5,5,20,3,4};
    struct scanout fb={0x40000000,0x7e9000,7680,true,true,true,true};
    struct authority a={{{0x05000000,0x400000},{0x05510000,0x1000},{0x05730000,0x1000},{0x05520000,0x100000}},26000000,true,true,true,true,true};
    struct mock m={0};struct transaction_io io={&m,begin,finish,sink,write32,byte,word,step,undo};
    for(int i=0;i<=7;i++){
        m=(struct mock){.fail=i,.loss=-1,.rollback_ok=true};
        assert(transact(&a,&io,1,&old,&next,&fb,NULL)==restored&&m.undo==1&&m.finished==1);
    }
    for(int i=1;i<=8;i++){
        m=(struct mock){.fail=-1,.loss=i,.rollback_ok=true};
        assert(transact(&a,&io,1,&old,&next,&fb,NULL)==restored&&m.undo==1);
    }
    for(int i=1;i<=24;i++){
        m=(struct mock){.fail=-1,.loss=-1,.failwrite=i,.rollback_ok=true};
        assert(transact(&a,&io,1,&old,&next,&fb,NULL)==restored&&m.writes==i&&m.undo==1);
    }
    m=(struct mock){.fail=4,.loss=-1};assert(transact(&a,&io,1,&old,&next,&fb,NULL)==recovery_required);
    m=(struct mock){.fail=-1,.loss=-1};assert(transact(&a,&io,1,&old,&next,&fb,NULL)==applied&&m.writes==24);
    m=(struct mock){.fail=-1,.loss=-1};a.latch_verified=false;
    assert(transact(&a,&io,1,&old,&next,&fb,NULL)==refused&&m.writes==0&&m.calls==0);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sink.h"
#include <assert.h>
#include <string.h>
static void checksum(uint8_t *b){unsigned sum=0;for(unsigned i=0;i<127;i++)sum+=b[i];b[127]=(uint8_t)(0u-sum);}
int main(void)
{
    uint8_t b[256]={0};uint8_t *c=b+128;unsigned modes=0;
    memset(b+1,255,6);b[18]=1;b[19]=4;b[20]=128;b[126]=1;
    const uint8_t hd[]={2,58,128,24,113,56,45,64,88,44,69,0,0,0,0,0,0,30};
    const uint8_t small[]={1,29,0,114,81,208,30,32,110,40,85,0,0,0,0,0,0,30};
    memcpy(b+54,hd,18);checksum(b);
    c[0]=2;c[1]=3;c[2]=8;c[4]=0x43;c[5]=132;c[6]=16;c[7]=200;checksum(c);
    assert(sink_parse(b,256,&modes)&&modes==3);
    assert(!sink_parse(b,255,&modes)&&!modes);
    c[127]^=1;assert(!sink_parse(b,256,&modes));c[127]^=1;
    b[0]=1;checksum(b);assert(!sink_parse(b,256,&modes));b[0]=0;checksum(b);
    c[0]=0x70;checksum(c);assert(!sink_parse(b,256,&modes));c[0]=2;
    c[2]=6;checksum(c);assert(!sink_parse(b,256,&modes));c[2]=8;
    b[54+17]=0x9e;checksum(b);c[5]=200;c[6]=201;checksum(c);
    assert(sink_parse(b,256,&modes)&&!modes);
    memcpy(c+8,small,18);checksum(c);assert(sink_parse(b,256,&modes)&&modes==1);
    c[8+8]++;checksum(c);assert(sink_parse(b,256,&modes)&&!modes);
    c[8+8]--;checksum(c);b[54+17]=30;checksum(b);assert(sink_parse(b,256,&modes)&&modes==3);
    struct sink_link l={0};sink_sample(&l,true,10,5);assert(!sink_read_token(&l));
    sink_sample(&l,true,15,5);uint64_t old=sink_read_token(&l);assert(old&&sink_publish(&l,old,b,256));
    sink_sample(&l,false,16,5);assert(!l.modes&&!sink_publish(&l,old,b,256));
    sink_sample(&l,true,17,5);sink_sample(&l,true,22,5);uint64_t next=sink_read_token(&l);
    assert(next!=old&&sink_publish(&l,next,b,256));assert(!sink_publish(&l,old,0,0)&&l.modes==3);
    assert(!sink_publish(&l,next,b,128)&&!l.modes);
    sink_sample(&l,true,21,5);assert(!sink_read_token(&l));
}

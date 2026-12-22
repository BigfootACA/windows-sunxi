/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sink.h"
#include <string.h>
static unsigned detailed(const uint8_t *d)
{
    const unsigned clock=d[0]+256u*d[1];
    unsigned w=d[2]+((d[4]&0xf0u)<<4), hb=d[3]+((d[4]&15u)<<8);
    unsigned h=d[5]+((d[7]&0xf0u)<<4), vb=d[6]+((d[7]&15u)<<8);
    unsigned hf=d[8]+((d[11]&0xc0u)<<2), hs=d[9]+((d[11]&0x30u)<<4);
    unsigned vf=(d[10]>>4)+((d[11]&12u)<<2), vs=(d[10]&15u)+((d[11]&3u)<<4);
    // Progressive non-stereo, digital separate sync, H+ and V+, no borders.
    if(d[17]!=0x1e || d[15] || d[16])return 0;
    if(clock==14850 && w==1920 && h==1080 && hb==280 && vb==45 &&
       hf==88 && hs==44 && vf==4 && vs==5)return SINK_1080P60;
    if(clock==7425 && w==1280 && h==720 && hb==370 && vb==30 &&
       hf==110 && hs==40 && vf==5 && vs==5)return SINK_720P60;
    return 0;
}
static bool zeros(const uint8_t *p,size_t n)
{
    for(size_t i=0;i<n;i++)if(p[i])return false;
    return true;
}
static bool cta(const uint8_t *b,unsigned *modes)
{
    if(b[1]!=3)return false;
    unsigned end=b[2],i=4;
    if(!end)return !(b[3]&15u) && zeros(b+4,123);
    if(end<4 || end>127)return false;
    while(i<end){
        unsigned tag=b[i]>>5,n=b[i]&31u;i++;
        if(n>end-i)return false;
        if(tag==0){if(n || !zeros(b+i,end-i))return false;i=end;break;}
        if(tag==2)for(unsigned j=0;j<n;j++){
            unsigned svd=b[i+j];
            if(svd==4||svd==132)*modes|=SINK_720P60;
            if(svd==16||svd==144)*modes|=SINK_1080P60;
        }
        i+=n;
    }
    unsigned ndtd=0;
    while(i+18<=127 && (b[i]||b[i+1])){
        *modes|=detailed(b+i);ndtd++;i+=18;
    }
    return ndtd>=(b[3]&15u) && zeros(b+i,127-i);
}
bool sink_parse(const uint8_t *bytes,size_t length,unsigned *modes)
{
    static const uint8_t header[]={0,255,255,255,255,255,255,0};
    if(!modes)return false;
    *modes=0;
    if(!bytes||length<128||memcmp(bytes,header,8)||bytes[18]!=1||
       (bytes[19]!=3 && bytes[19]!=4)||!(bytes[20]&128))return false;
    unsigned blocks=1u+bytes[126],found=0;
    if(blocks>SINK_MAX_BLOCKS || length!=blocks*128u)return false;
    for(unsigned i=0;i<blocks;i++){
        const uint8_t *b=bytes+128u*i;unsigned sum=0;
        for(unsigned j=0;j<128;j++)sum+=b[j];
        if(sum&255u)return false;
        if(i==0)for(unsigned j=54;j<126;j+=18)found|=detailed(b+j);
        else if(b[0]!=2 || !cta(b,&found))return false;
    }
    *modes=found;return true;
}
void sink_sample(struct sink_link *l,bool level,uint64_t now,uint32_t debounce)
{
    if(l->disabled)return;
    if(now<l->last || !debounce){l->disabled=true;l->modes=0;l->connected=false;return;}
    l->last=now;
    if(level!=l->raw){
        l->raw=level;l->changed=now;l->modes=0;l->connected=false;
        if(l->generation==UINT64_MAX){l->disabled=true;return;}
        l->generation++;
    }
    if(level && now-l->changed>=debounce)l->connected=true;
}
uint64_t sink_read_token(const struct sink_link *l){return l->connected&&!l->disabled?l->generation:0;}
bool sink_publish(struct sink_link *l,uint64_t token,const uint8_t *bytes,size_t n)
{
    if(!token||token!=sink_read_token(l))return false;
    return sink_parse(bytes,n,&l->modes);
}

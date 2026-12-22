/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../surface.h"
#include <assert.h>
#include <string.h>
static int stop(void *p){return (*(unsigned *)p)++==1;}
int main(void){
    uint8_t src[48],dst[40]; DOD_LAYOUT s={4,2,24},d={4,2,20}; DOD_RECT rs[]={{1,0,3,2},{0,0,5,1}};
    memset(src,42,sizeof(src));memset(dst,99,sizeof(dst));
    assert(DodCopyRects(dst,40,d,src,48,s,rs,2,0,0)==DodInvalid && dst[4]==99);
    assert(DodCopyRects(dst,39,d,src,48,s,rs,1,0,0)==DodInvalid);
    DOD_LAYOUT empty={0,0,0};
    assert(DodCanUseGop(1,1,0,empty,0,UINT32_MAX,0));
    assert(!DodCanUseGop(0,1,0,empty,0,UINT32_MAX,0));
    assert(!DodCanUseGop(1,0,0,empty,0,UINT32_MAX,0));
    assert(!DodCanUseGop(1,1,4096,empty,0,UINT32_MAX,0));
    assert(!DodCanUseGop(1,1,0,empty,1,UINT32_MAX,0));
    assert(!DodCanUseGop(1,1,0,empty,0,0,0));
    assert(!DodCanUseGop(1,1,0,empty,0,UINT32_MAX,1));
    DOD_LAYOUT partial[]={{4,0,0},{0,2,0},{0,0,20},{4,2,20}};
    for (unsigned i=0;i<4;++i)
        assert(!DodCanUseGop(1,1,0,partial[i],0,UINT32_MAX,0));
    assert(DodPostMatches(4096,4096,40,d,d,1));
    assert(!DodPostMatches(4096,8192,40,d,d,1));
    assert(!DodPostMatches(4096,4096,40,d,d,0));
    assert(!DodPostMatches(4096,4096,39,d,d,1));
    assert(!DodPostMatches(UINT64_MAX-8,UINT64_MAX-8,40,d,d,1));
    assert(DodPostMatches(0x100000000ULL-40,0x100000000ULL-40,40,d,d,1));
    assert(!DodPostMatches(0x100000000ULL-39,0x100000000ULL-39,40,d,d,1));
    unsigned n=0;
    assert(DodCopyRects(dst,40,d,src,48,s,rs,1,stop,&n)==DodCancelled && dst[4]==42 && dst[24]==99);
    assert(DodCopyRects(dst,40,d,src,48,s,rs,1,0,0)==DodOk && dst[24]==42 && dst[36]==99);
    size_t bytes;d.width=UINT32_MAX;assert(DodSurfaceSize(d,&bytes)==DodInvalid);
    d.width=4;d.pitch=15;assert(DodSurfaceSize(d,&bytes)==DodInvalid);
}

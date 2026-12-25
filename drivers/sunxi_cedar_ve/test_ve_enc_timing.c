/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_hw_enc_hevc.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

/* Emit two GOPs. A zero bitrate tests VUI without HRD or filler. */
int main(int argc, char **argv)
{
    assert(argc==5);
    VE_ENC_RATE r;
    const bool hevc=atoi(argv[1])!=0;
    const unsigned bps=atoi(argv[2]);
    if (bps) assert(VeRateInit(&r,bps,atoi(argv[3]),atoi(argv[4])));
    else assert(VeRateTiming(&r,atoi(argv[3]),atoi(argv[4])));
    const SUNXI_VE_ENC_SEQ seq={320,240,77,40,26,true};
    for (unsigned i=0;i<60;++i) {
        const bool pred=i%30!=0;
        uint8_t data[VE_ENC_PREFIX_MAX];
        const uint32_t n=hevc ? SunxiVeEncHevcPrefix(data,sizeof(data),320,240,150,&r,pred) :
                               SunxiVeEncAvcPrefix(data,sizeof(data),&seq,&r,pred);
        if (pred && !bps) { assert(!n); continue; }
        assert(n && n<=sizeof(data) && (bps || !hevc || n<=128));
        uint8_t shortbuf[VE_ENC_PREFIX_MAX];
        memset(shortbuf,0xa5,sizeof(shortbuf));
        assert(!(hevc ? SunxiVeEncHevcPrefix(shortbuf,n-1,320,240,150,&r,pred) :
                        SunxiVeEncAvcPrefix(shortbuf,n-1,&seq,&r,pred)));
        assert(shortbuf[n-1]==0xa5);
        const uint32_t sizes[]={n,bps ? VeRateBudget(&r) : 0};
        assert(fwrite(sizes,sizeof(sizes),1,stdout)==1);
        assert(fwrite(data,n,1,stdout)==1);
        if (bps) VeRateCommit(&r,pred,true,26,n,VeRateBudget(&r));
    }
}


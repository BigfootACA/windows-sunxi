/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include "ve_enc_rate.h"

/* A picture takes complexity / 2^(QP/6) bytes. Whatever the pictures are,
 * the buffer stays in bounds and an IDR gets more than a P picture. */
static void Stream(uint32_t bps,uint32_t num,uint32_t den,unsigned gop,uint32_t intra,uint32_t inter)
{
    static const uint32_t root[6]={65536,58386,52016,46341,41285,36781};
    VE_ENC_RATE r;
    assert(VeRateInit(&r,bps,num,den));
    const int64_t reserve=VeRateReserve(&r);
    int64_t debt=0;
    for (unsigned i=0;i<900;++i) {
        const bool predicted=i%gop!=0, sequence=gop>1;
        const uint32_t budget=VeRateBudget(&r), limit=VeRateMax(&r,predicted,4194304u);
        assert(limit>=budget && VeRateMax(&r,predicted,budget)==budget);
        const uint64_t work=(uint64_t)(predicted ? inter : intra)*(i%200u<20u ? 3u : 1u)*(90u+i*7u%21u)/100u;
        uint32_t qp=VeRateQp(&r,predicted,sequence,false,1920,1080), size, tries=0;
        while ((size=100u+(uint32_t)((work*root[qp%6u]>>16)>>(qp/6u)))>limit) {
            assert(qp<51u);
            qp=VeRateRetry(qp,size,limit,tries++);
        }
        const uint32_t least=VeRateMin(&r), total=size<least ? least : size;
        assert(total<=limit);
        VeRateCommit(&r,predicted,sequence,qp,size,total);
        debt+=(int64_t)total-budget;
        assert(debt==r.Debt && debt<=reserve && debt>=-reserve);
        if (sequence && i>30 && predicted) assert(VeRateQp(&r,false,true,false,1920,1080)<=r.Qp[1]);
    }
}

int main(void)
{
    VE_ENC_RATE r;
    assert(VeRateFirstAvcQp(3840,2160,100000)==35);
    assert(VeRateFirstAvcQp(320,240,4166)==26);
    assert(VeRateFirstAvcQp(318,178,1920)==26);
    assert(VeRateFirstAvcQp(3840,2160,128)==38);
    for (uint32_t b=128;b<500000;b+=97) {
        uint32_t q=VeRateFirstAvcQp(3840,2160,b);
        assert(q>=26 && q<=38 && q>=VeRateFirstAvcQp(3840,2160,b+97));
    }
    assert(VeRateInit(&r,24000000,30,1));
    assert(VeRateTiming(&r,60000,2002));
    assert(r.Num==30000 && r.Den==1001 && !r.Bps && !r.Divisor && !r.Distance);
    assert(!VeRateTiming(&r,0,1) && !VeRateTiming(&r,30,0));
    assert(!VeRateTiming(&r,241,1) && !VeRateTiming(&r,UINT32_MAX,UINT32_MAX-1));
    assert(!VeRateInit(&r,0,30,1));
    assert(!VeRateInit(&r,24000000,0,1));
    assert(!VeRateInit(&r,24000000,30,0));
    assert(!VeRateInit(&r,30719,30,1));
    assert(!VeRateInit(&r,UINT32_MAX,1,UINT32_MAX));
    assert(!VeRateInit(&r,4194304u*240u+1u,30,1));
    assert(VeRateInit(&r,4194304u*240u,30,1));
    assert(VeRateBudget(&r)==4194304u);
    assert(VeRateInit(&r,24000001,30000,1001));
    uint64_t sum=0;
    for (uint32_t i=1;i<=300000;++i) {
        const uint32_t b=VeRateBudget(&r);
        assert(VeRateBudget(&r)==b);
        sum+=b;
        VeRateCommit(&r,true,true,26,b/3,b);
        assert(!r.Debt);
        assert(sum==24000001ull*1001*i/(8ull*30000));
    }
    assert(r.Qp[0]==26 && r.Qp[1]==23);
    Stream(12000000,30,1,30,5777200,808000);
    Stream(12000000,60000,1001,30,5777200,606000);
    Stream(4000000,30,1,30,5777200,808000);
    Stream(8000000,30,1,1,2828000,0);
    Stream(40000000,30,1,30,404000,20200);
    Stream(1000000,1,1,30,577720,80800);
    for (unsigned hevc=0;hevc<2;++hevc) {
        for (unsigned gap=0;gap<=128;gap++) {
            uint8_t data[145];
            memset(data,0xa5,sizeof(data));
            assert(VeRatePad(data,144,16,16+gap,hevc!=0));
            assert(data[15]==0xa5 && data[16+gap]==0xa5);
            if (gap<6+hevc) {
                for (unsigned j=0;j<gap;j++) assert(data[16+j]==0);
            } else {
                assert(!memcmp(data+16,"\0\0\0\1",4));
                assert(data[20]==(hevc?76:12));
                if (hevc) assert(data[21]==1);
                for (unsigned j=21+hevc;j<15+gap;j++) assert(data[j]==0xff);
                assert(data[15+gap]==0x80);
            }
            assert(!VeRatePad(data,144,16,145,true));
            assert(!VeRatePad(data,144,16,15,false));
        }
    }
    unsigned qp=0;
    for (unsigned i=0;i<5;i++) qp=VeRateRetry(qp,1001,1000,i);
    assert(qp==51);
    puts("PASS fractional budgets, QP state, retry bound, AVC/HEVC padding and capacity");
}

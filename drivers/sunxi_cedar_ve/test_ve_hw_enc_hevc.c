/* SPDX-License-Identifier: GPL-2.0-or-later */
/* cc -std=c11 -Wall -Wextra -Werror ve_hw_enc.c ve_hw_enc_hevc.c test_ve_hw_enc_hevc.c -o hevc-test -lm */
#include <assert.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include "ve_hw_enc_hevc.h"

typedef struct {
    unsigned writes, frames, bytes, qp, lambda, root, chroma;
    uint8_t stream[256];
    bool ready;
} Encoder;

static uint32_t Read(void *ctx, uint32_t offset)
{
    return ((Encoder *)ctx)->ready && offset == SUNXI_VE_AVC_INT_STATUS ? 1u << 9 : 0u;
}

static void Write(void *ctx, uint32_t offset, uint32_t value)
{
    Encoder *e=ctx;
    assert(offset < 0x900 || (offset >= 0xa00 && offset < 0xc00));
    assert(!e->frames);
    ++e->writes;
    if (offset == 0xb08u) e->qp=value&63u;
    if (offset == 0xb68u) e->lambda=value;
    if (offset == 0xb6cu) e->root=value&0xffffu;
    if (offset == 0xb70u) e->chroma=value&0x3ffffu;
    if (offset == SUNXI_VE_AVC_PUTBITS_DATA) {
        assert(e->bytes < sizeof(e->stream));
        e->stream[e->bytes++]=(uint8_t)value;
    }
    if (offset == SUNXI_VE_AVC_TRIGGER && value == 0x30008) ++e->frames;
}

int main(void)
{
    const uint32_t layout[][5] = {
        {318,178,572,3072,1920}, {320,240,596,4096,2560},
        {512,432,668,7168,7168}, {514,432,668,14336,7616},
        {640,360,644,12288,7680}, {768,432,668,14336,10752},
        {770,432,668,14336,11200}, {1280,720,776,35328,29440},
        {1920,1080,908,69632,65280}, {3840,2160,1316,278528,261120}
    };
    uint32_t sizes[3];
    for (unsigned i=0; i<sizeof(layout)/sizeof(layout[0]); ++i) {
        assert(SunxiVeEncHevcWorkSizes(layout[i][0],layout[i][1],sizes));
        assert(!memcmp(sizes,layout[i]+2,sizeof(sizes)));
    }
    assert(!SunxiVeEncHevcWorkSizes(3842,2160,sizes));
    assert(!SunxiVeEncHevcWorkSizes(3840,2161,sizes));
    uint8_t b[128]={0};
    uint32_t n=SunxiVeEncHevcHeaders(b,sizeof(b),320,240,150);
    assert(n==87 && b[4]==64 && b[32]==66 && b[78]==68);
    assert(!SunxiVeEncHevcHeaders(b,n-1,320,240,150));
    assert(!SunxiVeEncHevcHeaders(b,sizeof(b),319,240,150));
    assert(!SunxiVeEncHevcHeaders(b,sizeof(b),320,240,99));
    assert(SunxiVeEncHevcHeaders(b,sizeof(b),318,178,150)==89);
    assert(SunxiVeEncHevcHeaders(b,sizeof(b),3840,2160,150)==89);
    assert(SunxiVeEncHevcHeaders(b,sizeof(b),320,240,150)==n);
    Encoder e={0};
    SUNXI_VE_HW_IO io={&e,Read,Write};
    SUNXI_VE_ENC_PICTURE f={0};
    f.Seq=(SUNXI_VE_ENC_SEQ){320,240,77,40,26,true};
    f.LumaStride=320;
    f.SrcY=0x40000000; f.SrcC=0x40012c00;
    f.RecY=0x41000000; f.RecC=0x41014000;
    f.Side=0x42000000; f.Line0=0x43000000; f.Line1=0x44000000;
    f.BsStart=0x45000000; f.BsEnd=0x45400000;
    uint64_t work[5]={0x46000000,0x46001000,0};
    assert(!SunxiVeEncHevcStart(&io,&f,work,b,n) && !e.writes);
    work[2]=0x46002000;
    assert(!SunxiVeEncHevcStart(&io,&f,work,b,n) && !e.frames);
    e.ready=true;
    assert(SunxiVeEncHevcStart(&io,&f,work,b,n) && e.frames==1);
    assert(e.bytes==n+8 && !memcmp(e.stream,b,n) && e.stream[n+4]==0x26);
    for (int qp=0;qp<=51;++qp) {
        memset(&e,0,sizeof(e));
        e.ready=true;
        f.Seq.InitQp=(uint8_t)qp;
        assert(SunxiVeEncHevcStart(&io,&f,work,b,n));
        assert(e.qp==(unsigned)qp && e.frames==1 && (e.bytes==n+8 || e.bytes==n+9));
        assert(e.stream[n+6]==0xaf);
        /* 0.57 * 2^((QP-12)/3) in 1/64, its root in 1/16. The PPS sets the
         * chroma offset to -4. The integers may be one unit lower. */
        static const int chroma[14]={29,30,31,32,33,33,34,34,35,35,36,36,37,37};
        int qc=qp>4 ? qp-4 : 0;
        qc=qc<30 ? qc : qc>43 ? qc-6 : chroma[qc-30];
        const double luma=fmin(0.57*exp2((qp-12)/3.0)*64,0x3ffff), color=fmin(0.57*exp2((qc-12)/3.0)*64,0x3ffff);
        assert(fabs(e.lambda-luma)<=1.01 && fabs(e.chroma-color)<=1.01);
        assert(fabs(e.root-sqrt(4*(double)e.lambda))<=1.0);
        if (qp==12) assert(e.lambda==36 && e.root==12);
        /* Read the signed Exp-Golomb code independently of the writer. */
        unsigned word=(unsigned)e.stream[n+7]<<8 | e.stream[n+8], zeros=0;
        assert(word);
        while (!(word&0x8000u)) { word<<=1; ++zeros; }
        assert(zeros<=5);
        unsigned code=((word&0xffffu)>>(15-zeros))-1u;
        int delta=(code&1u) ? (int)(code+1u)/2 : -(int)code/2;
        assert(26+delta==qp);
        assert(((word<<(zeros+1))&0xffffu)==0xc000u);
    }
    f.Predicted=f.KeepReference=f.RefIsIntra=true;
    f.RefY=0x47000000; f.RefC=0x47014000; f.RefSide=0x48000000;
    f.HevcPoc=1; f.Seq.InitQp=21;
    memset(&e,0,sizeof(e)); e.ready=true;
    assert(!SunxiVeEncHevcStart(&io,&f,work,b,0) && !e.writes);
    work[3]=0x49000000; work[4]=0x4a000000;
    const uint8_t p1[]={0,0,0,1,2,1,0xd0,0x0c,0x1c,0x8b,0xc0};
    assert(SunxiVeEncHevcStart(&io,&f,work,b,0) && e.frames==1);
    assert(e.bytes==sizeof(p1) && !memcmp(e.stream,p1,sizeof(p1)));
    memset(&e,0,sizeof(e)); e.ready=true;
    f.HevcPoc=17; f.Seq.InitQp=45; f.RefIsIntra=false;
    const uint8_t p17[]={0,0,0,1,2,1,0xd0,0x8c,0x1c,0x82,0x6c};
    assert(SunxiVeEncHevcStart(&io,&f,work,b,0) && e.frames==1);
    assert(e.bytes==sizeof(p17) && !memcmp(e.stream,p17,sizeof(p17)));
    puts("HEVC parameter sets, 52 QPs and POC 1/17 passed");
    return 0;
}

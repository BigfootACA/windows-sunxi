/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <limits.h>

typedef struct { unsigned Reg[256]; unsigned Writes; } GP_IO;
static unsigned Read(GP_IO *io, unsigned reg)
{
    assert(reg < 0x400 && !(reg & 3));
    return io->Reg[reg/4];
}
static void Write(GP_IO *io, unsigned reg, unsigned v)
{
    assert(reg < 0x400 && !(reg & 3));
    ++io->Writes;
    if (reg == 0x10 || reg == 0x30 || reg == 0x34 || reg == 0x38)
        io->Reg[reg/4] &= ~v;
    else if (reg == 4)
        io->Reg[reg/4] = v & ~(1u << 17); // calibration self-clears
    else io->Reg[reg/4] = v;
}
#define GP_READ Read
#define GP_WRITE Write
#include "gpadc_hw.h"

int main(void)
{
    GP_IO regs = {0};
    GP_TRANSACTION s = {0};
    assert(!GpValidParameters(7,0,GP_CLOCK_HZ,GP_VREF_UV));
    assert(!GpValidParameters(0,1,GP_CLOCK_HZ,GP_VREF_UV));
    assert(!GpValidParameters(8,1,GP_CLOCK_HZ,GP_VREF_UV));
    assert(!GpValidParameters(4,16,GP_CLOCK_HZ,GP_VREF_UV));
    assert(!GpValidParameters(7,127,12000000,GP_VREF_UV));
    assert(!GpValidParameters(7,127,GP_CLOCK_HZ,3300000));
    assert(GpMicrovolts(0)==0 && GpMicrovolts(4095)==1800000);
    for (unsigned v=1;v<=GP_RAW_MAX;v++) {
        unsigned uv = GpMicrovolts(v);
        assert(uv>GpMicrovolts(v-1));
        assert(uv==(unsigned)(1800000.0*v/4095.0+0.5));
    }
    regs.Reg[GP_CTRL/4] = GP_START;
    assert(!GpInitialize(&regs,&s) && !regs.Writes);
    regs.Reg[GP_CTRL/4] = 0x100u;
    regs.Reg[GP_FIFO_IE/4] = GP_DRQ;
    assert(!GpInitialize(&regs,&s) && !regs.Writes);
    regs.Reg[GP_FIFO_IE/4] = 0x1f00u;
    assert(!GpValidParameters(7,128,GP_CLOCK_HZ,GP_VREF_UV));
    for (unsigned mask=1;mask<=127;mask++) {
        assert(GpValidParameters(7,mask,GP_CLOCK_HZ,GP_VREF_UV));
        s.Mask=mask;
        regs.Reg[GP_DATA_IS/4]=0x7f;
        assert(GpInitialize(&regs,&s));
        assert(Read(&regs,GP_CTRL)==0x100 && Read(&regs,GP_DATA_IS)==0);
        assert(Read(&regs,GP_SR)==((23999u<<16)|2399u));
        assert(!GpStart(&regs,&s,UINT_MAX));
        for (unsigned ch=0;ch<=8;ch++) {
            unsigned bit=1u<<ch, old=regs.Writes;
            if (!(bit&mask)) {
                assert(!GpStart(&regs,&s,ch) && old==regs.Writes);
                continue;
            }
            assert(GpStart(&regs,&s,ch));
            assert(!GpStart(&regs,&s,ch));
            assert(Read(&regs,GP_SELECT)==bit && Read(&regs,GP_DATA_IE)==bit);
            assert(Read(&regs,GP_CTRL)==(GP_START|GP_AUTO_CAL|0x100));
            assert(!GpInterrupt(&regs,&s));
            regs.Reg[GP_DATA_IS/4]=bit==1?2:1;
            assert(GpInterrupt(&regs,&s)==1 && !s.Ready);
            regs.Reg[GP_VALUE(ch)/4]=mask+ch;
            regs.Reg[GP_DATA_IS/4]=bit;
            assert(GpInterrupt(&regs,&s)==2 && s.Ready && s.Raw==mask+ch);
            assert(!Read(&regs,GP_DATA_IE) && Read(&regs,GP_SELECT)==bit);
            assert(!GpFinish(&regs,&s) && !GpStart(&regs,&s,ch));
            regs.Reg[GP_CTRL/4]&=~GP_START;
            assert(GpFinish(&regs,&s) && !Read(&regs,GP_SELECT));
            assert(GpStart(&regs,&s,ch));
            GpQuiesce(&regs,&s);
            regs.Reg[GP_DATA_IS/4]=bit;
            assert(GpInterrupt(&regs,&s)==1 && !s.Ready && !s.Armed);
            assert(!Read(&regs,GP_DATA_IE) && Read(&regs,GP_CTRL)==0x100);
        }
    }
    puts("PASS v101 single conversions, 127 masks, all 4096 codes, early data IRQ, stale/wrong IRQ, timeout and quiesce");
    return 0;
}

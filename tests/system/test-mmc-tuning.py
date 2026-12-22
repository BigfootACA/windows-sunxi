#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check production MMC tuning and register selection with recorded FIFO patterns."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "drivers/sunxi_mmc"
uhs = (root / "uhs.inc").read_text()
regs = (root / "smhc.h").read_text()
platform = (root / "platform.c").read_text()
driver = (root / "driver.c").read_text()


def part(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


preamble = r"""
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef unsigned char UCHAR;
typedef int NTSTATUS, BOOLEAN, SDPORT_BUS_SPEED;
typedef void VOID;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_BUSY -1
#define STATUS_NOT_SUPPORTED -2
#define STATUS_IO_DEVICE_ERROR -3
#define STATUS_NO_MEDIA_IN_DEVICE -4
#define STATUS_IO_TIMEOUT -5
#define NT_SUCCESS(x) ((x)>=0)
#define RTL_NUMBER_OF(a) (sizeof(a)/sizeof(*(a)))
#define MAXULONG UINT32_MAX
#define TraceLoggingWrite(...) ((void)0)
#define min(a,b) ((a)<(b)?(a):(b))
enum { SdBusSpeedHigh=1,SdBusSpeedSDR25,SdBusSpeedDDR50,SdBusSpeedSDR50,SdBusSpeedSDR104,SdBusSpeedHS200 };
"""
mock = r"""
typedef struct {
    const MMC_VARIANT *Variant;
    int Speed, Tm4, Tuned, AtIo18, VoltageUnknown, EmmcHs200, EmmcDdr52, HsFallback;
    int UhsSdr50, UhsDdr50, UhsSdr104, NonRemovable, Sdio, HighSpeed;
    int Current, RequestInterrupts, Stopping, RecoveryRequired;
    char PmicPath[1], GpioPath[1], RailName[1], Rail18[1];
    ULONG BusWidth, MaxHz, InputHz, ActualHz, Tm4Sm3[2], Sample, Mmio[256];
} MMC_SLOT;
static ULONG table[2], missing;
static int ReadInteger(int dsd,const char *key,ULONG *out,int required) {
    (void)required;
    assert(dsd && !strncmp(key,"sdc_tm4_sm3_freq",16));
    unsigned i=key[16]-'0';
    assert(i<2);
    if (missing & (1u<<i)) return -1;
    *out=table[i];
    return 0;
}
#define ReadFlag(d,k) (!strcmp(k,"mmc-hs200-1_8v"))
static void configure(MMC_SLOT *Slot, ULONG fixedMillivolts) {
    int dsd=1;
"""
fifo = r"""
}
static ULONG pos,lo,hi,bad,seen;
static int failReset;
static ULONG MmcRead(MMC_SLOT *s, ULONG reg) {
    assert(reg%4==0 && reg<sizeof(s->Mmio));
    if (reg==SmRint) return IntCommandDone|IntDataDone;
    if (reg==s->Variant->FifoOffset) {
        ULONG tap=s->Mmio[SmSampleDelay/4]&63u;
        ULONG i=pos++;
        assert(i<(s->Tm4?32u:16u));
        return (s->Tm4?MmcPattern[i]:SdPattern[i]) ^ ((tap<lo || tap>hi) && i==bad);
    }
    return s->Mmio[reg/4];
}
static void MmcWrite(MMC_SLOT *s, ULONG reg, ULONG v) {
    assert(reg%4==0 && reg<sizeof(s->Mmio));
    if (reg==SmCommand) {
        assert((v&63u)==(s->Tm4?21u:19u));
        assert(s->Mmio[SmBlockSize/4]==(s->Tm4?128u:64u));
        seen++;
        pos=0;
    }
    s->Mmio[reg/4]=v;
}
static ULONGLONG KeQueryInterruptTime(void) { static ULONGLONG now; return ++now; }
#define MediaAbsent(s) 0
#define SunxiPoll32(...) (failReset && seen ? -1:0)
"""
main = r"""
int main(void) {
    assert(ReportedBusHz(400000000u, TRUE, 0x00030002u) == 50000000u); /* A7Z SMHC0 */
    assert(ReportedBusHz(400000000u, TRUE, ClockEnable) == 200000000u);
    assert(ReportedBusHz(400000000u, TRUE, ClockEnable | 250u) == 400000u);
    assert(ReportedBusHz(400000000u, FALSE, ClockEnable | 1u) == 200000000u);
    assert(ReportedBusHz(400000000u, FALSE, 1u) == 0);
    MMC_SLOT base={.Variant=&Vendor46,.BusWidth=8,.NonRemovable=1,.HighSpeed=1,
                   .InputHz=400000000,.MaxHz=200000000,.ActualHz=200000000,.AtIo18=1};
    table[0]=0x05000000;
    table[1]=0x00000005;
    for (missing=1;missing<=3;missing++) {
        MMC_SLOT s=base;
        configure(&s,0);
        assert(!s.EmmcHs200 && !s.Tm4 && !s.EmmcDdr52 && s.MaxHz==52000000);
    }
    missing=0;
    for (unsigned i=0;i<256;i++) {
        MMC_SLOT s=base;
        table[1]=(i<<8)|5u;
        configure(&s,0);
        assert(!s.Tm4 && !s.EmmcHs200 && !s.EmmcDdr52 && s.MaxHz==52000000);
        assert(Tm4Seed(&s,200000000)==i);
    }
    table[1]=5;
    MMC_SLOT s=base;
    configure(&s,3300);
    assert(!s.Tm4 && !s.EmmcHs200);
    s=base;
    configure(&s,0);
    assert(!s.Tm4 && !s.EmmcHs200 && s.MaxHz==52000000);
    assert(Tm4Seed(&s,100000000)==5 && Tm4Seed(&s,150000000)==5);
    s.Tm4=1;s.EmmcHs200=1;
    MmcWrite(&s,SmTiming,TimingNew);
    MmcWrite(&s,SmSampleDelay,0x10000);
    MmcWrite(&s,SmEmmcDdr,BIT32(31));
    MmcWrite(&s,SmWidth,2);
    MmcWrite(&s,SmBlockSize,512);
    MmcWrite(&s,SmByteCount,1024);
    ApplyTiming(&s,s.ActualHz);
    assert(!(MmcRead(&s,SmTiming)&TimingNew));
    assert(!(MmcRead(&s,SmEmmcDdr)&BIT32(31)));
    assert(MmcRead(&s,SmDriveDelay)==BIT32(16));
    assert(MmcRead(&s,SmSampleDelay)==0x10080 && MmcRead(&s,SmStrobeDelay)==128);
    for (bad=0;bad<32;bad++) {
        MMC_SLOT t=s;
        lo=12;hi=23;seen=0;
        assert(TuneSd(&t)==0 && t.Tuned && t.Sample==18 && seen==77);
        assert(MmcRead(&t,SmBlockSize)==512 && MmcRead(&t,SmByteCount)==1024);
        ApplyTiming(&t,t.ActualHz);
        assert(MmcRead(&t,SmSampleDelay)==0x10092);
        hi=22;
        assert(TuneSd(&t)==STATUS_IO_DEVICE_ERROR && !t.Tuned);
        assert(MmcRead(&t,SmSampleDelay)==0x10092);
    }
    lo=52;hi=63;bad=31;
    assert(TuneSd(&s)==0 && s.Sample==58);
    seen=0;failReset=1;
    assert(TuneSd(&s)==STATUS_IO_TIMEOUT && !s.Tuned && s.RecoveryRequired);
    failReset=0;
    s=base;s.Variant=&Vendor53;s.Speed=SdBusSpeedSDR104;
    MmcWrite(&s,SmWidth,1);
    lo=0;hi=11;bad=15;
    assert(TuneSd(&s)==0 && s.Sample==6);
    puts("PASS TM4 table, phases, CMD21 every word, narrow window rejection, failed FIFO recovery, SD CMD19");
}
"""
source = ''.join([preamble, part(regs, '#define BIT32', '} MMC_VARIANT;'), '} MMC_VARIANT;',
                  part(platform, 'static const MMC_VARIANT Vendor46', 'static const MMC_VARIANT Vendor56'),
                  part(uhs, 'static const ULONG SdPattern', 'static BOOLEAN ReadTuningBlock'), mock,
                  part(platform, '        const BOOLEAN io18 =', '    }\n    Slot->AtIo18'), fifo,
                  part(uhs, 'static BOOLEAN NeedsTuning', '// sdport may probe'),
                  part(uhs, 'static ULONG SpeedLimit', 'static NTSTATUS SetSpeed'),
                  uhs[uhs.index('static BOOLEAN ReadTuningBlock'):],
                  part(driver, 'static ULONG ReportedBusHz', 'static VOID TraceBusState'), main])
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / "tuning"
    subprocess.run(['cc', '-x', 'c', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-', '-o', test],
                   input=source, text=True, check=True)
    subprocess.run([test], check=True)

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check production MMC tuning and register selection with recorded FIFO patterns."""
from pathlib import Path
import os
import shlex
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
#define STATUS_INVALID_DEVICE_STATE -6
#define STATUS_NOT_FOUND -7
#define STATUS_INVALID_PARAMETER -8
#define PASSIVE_LEVEL 0
#define KernelMode 0
#define NT_SUCCESS(x) ((x)>=0)
#define RTL_NUMBER_OF(a) (sizeof(a)/sizeof(*(a)))
#define MAXULONG UINT32_MAX
#define TraceLoggingWrite(...) ((void)0)
#define min(a,b) ((a)<(b)?(a):(b))
typedef struct { long long QuadPart; } LARGE_INTEGER;
/* The order of sdport.h: SetSpeed compares these values. */
enum { SdBusSpeedNormal=1,SdBusSpeedHigh,SdBusSpeedSDR12,SdBusSpeedSDR25,SdBusSpeedSDR50,SdBusSpeedDDR50,SdBusSpeedSDR104,SdBusSpeedHS200 };
"""
mock = r"""
typedef struct {
    const MMC_VARIANT *Variant;
    int Speed, Tm4, Tuned, AtIo18, VoltageUnknown, EmmcHs200, EmmcDdr52, HsFallback;
    int UhsSdr50, UhsDdr50, UhsSdr104, NonRemovable, Sdio, HighSpeed;
    int Current, RequestInterrupts, Stopping, RecoveryRequired, TuningFallback, CardAt18;
    char PmicPath[1], GpioPath[1], RailName[1], Rail18[1];
    ULONG BusWidth, MaxHz, InputHz, ActualHz, RequestedHz, Tm4Sm3[2], Sample, Mmio[256];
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
static ULONG broken; /* what a tap outside the window does: 0 wrong data, 1 no end, 2 an error flag */
static ULONG resets, waits, clock, sampleWrites;
static ULONG MmcRead(MMC_SLOT *s, ULONG reg) {
    assert(reg%4==0 && reg<sizeof(s->Mmio));
    if (reg==SmRint) {
        ULONG tap=s->Mmio[SmSampleDelay/4]&63u;
        if (broken && (tap<lo || tap>hi)) return broken==1 ? 0 : MMC_INT_ERROR;
        return IntCommandDone|IntDataDone;
    }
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
    if (reg==SmGctrl && (v&GctrlSoftReset)) {
        /* What the host loses. */
        s->Mmio[SmTimeout/4]=s->Mmio[SmWidth/4]=s->Mmio[SmBlockSize/4]=s->Mmio[SmByteCount/4]=0;
        s->Mmio[SmFifoTrigger/4]=s->Mmio[SmThreshold/4]=s->Mmio[SmCrcDetect/4]=s->Mmio[SmEmmcDdr/4]=0;
        s->Mmio[SmDriveDelay/4]=s->Mmio[SmSampleDelay/4]=s->Mmio[SmStrobeDelay/4]=s->Mmio[SmTiming/4]=0;
        resets++;
        v&=~(GctrlSoftReset|GctrlFifoReset|GctrlDmaReset);
    }
    if (reg==SmSampleDelay && (v&BIT32(7))) {
        sampleWrites++;
    }
    s->Mmio[reg/4]=v;
}
static ULONGLONG KeQueryInterruptTimePrecise(ULONGLONG *counter) { static ULONGLONG now; *counter=0; return now+=100; }
static int KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
static int KeDelayExecutionThread(int mode,int alertable,LARGE_INTEGER *wait) {
    (void)mode;(void)alertable;
    assert(wait->QuadPart<0);
    waits++;
    return 0;
}
static void KeStallExecutionProcessor(ULONG us) { (void)us; assert(0); }
static int MmcUpdateClock(MMC_SLOT *s,int gate) { (void)s; assert(!gate); return 0; }
static NTSTATUS MmcClock(MMC_SLOT *s,ULONG hertz) { clock=hertz; s->ActualHz=hertz<50000000u?hertz:50000000u; return STATUS_SUCCESS; }
static int providers, voltageBroken;
static NTSTATUS MmcPowerVoltage(MMC_SLOT *s,int io18) {
    assert(io18);
    if (!providers) return STATUS_NOT_FOUND;
    if (voltageBroken) { s->VoltageUnknown=1; return STATUS_IO_DEVICE_ERROR; }
    s->AtIo18=1;
    return STATUS_SUCCESS;
}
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
    MmcWrite(&s,SmBlockSize,512);MmcWrite(&s,SmByteCount,1024);
    lo=0;hi=11;bad=15;
    assert(TuneSd(&s)==0 && s.Sample==6);
    /* SampleDelay clamps out-of-range taps/seeds to 63 (0x3f) instead of wrapping or corrupting bit 6. */
    {
        MMC_SLOT t=s;
        t.Tm4=1; t.Tuned=0; t.Tm4Sm3[1]=0xff00u;
        MmcWrite(&t,SmSampleDelay,0x10000);
        ApplyTiming(&t,200000000);
        assert(MmcRead(&t,SmSampleDelay)==(0x10000u|BIT32(7)|0x3fu));
        t.Tm4Sm3[1]=0x4800u;
        ApplyTiming(&t,200000000);
        assert(MmcRead(&t,SmSampleDelay)==(0x10000u|BIT32(7)|0x3fu));
        t.Tm4=0;
        SampleDelay(&t,0xc5u);
        assert(MmcRead(&t,SmSampleDelay)==(BIT32(7)|0x3fu));
        SampleDelay(&t,0x48u);
        assert(MmcRead(&t,SmSampleDelay)==(BIT32(7)|0x3fu));
        /* SetReadThreshold disables when > 512 bytes (within FIFO depth minus RX trigger). */
        SetReadThreshold(&t,512u);
        assert(MmcRead(&t,SmThreshold)==((512u<<16)|1u));
        SetReadThreshold(&t,516u);
        assert(MmcRead(&t,SmThreshold)==0u);
        SetReadThreshold(&t,0x1000u);
        assert(MmcRead(&t,SmThreshold)==0u);
    }
    /* A block that does not end, or ends with an error: the host is reset, keeps its
     * settings (including Timeout, FifoTrigger, StrobeDelay, EmmcDdr), and the window is found. */
    for (broken=1;broken<=2;broken++) {
        MMC_SLOT t=s;
        t.Tuned=0;resets=waits=0;
        MmcWrite(&t,SmDriveDelay,BIT32(16));
        MmcWrite(&t,SmTimeout,0xffffff40u);
        MmcWrite(&t,SmFifoTrigger,0x200700f8u);
        MmcWrite(&t,SmStrobeDelay,0x85u);
        MmcWrite(&t,SmEmmcDdr,0x1234u);
        assert(TuneSd(&t)==0 && t.Tuned && t.Sample==6 && !t.TuningFallback);
        assert(resets==52 && waits==52);
        assert(MmcRead(&t,SmWidth)==1 && MmcRead(&t,SmDriveDelay)==BIT32(16));
        assert(MmcRead(&t,SmTimeout)==0xffffff40u && MmcRead(&t,SmFifoTrigger)==0x200700f8u);
        assert(MmcRead(&t,SmStrobeDelay)==0x85u && MmcRead(&t,SmEmmcDdr)==0x1234u);
        assert(MmcRead(&t,SmBlockSize)==512 && MmcRead(&t,SmByteCount)==1024);
    }
    /* If soft reset times out inside TuningReset, TuneSd aborts after tap 0 (1 sample write, not 64). */
    {
        MMC_SLOT t=s;
        t.Tuned=0; t.RecoveryRequired=0;
        MmcWrite(&t,SmSampleDelay,0);
        lo=10; hi=25; broken=2; seen=0; failReset=1; resets=0; sampleWrites=0;
        assert(TuneSd(&t)==STATUS_IO_TIMEOUT && !t.Tuned && t.RecoveryRequired);
        assert(resets==1 && seen==1 && sampleWrites==1);
        failReset=0; broken=0;
    }
    /* No window: an SD card goes on at 50 MHz, and is not tuned again. */
    hi=10;s.RequestedHz=208000000;clock=0;
    assert(TuneSd(&s)==0 && !s.Tuned && s.TuningFallback && s.Speed==SdBusSpeedSDR25 && clock==208000000u);
    seen=0;
    assert(TuneSd(&s)==0 && !seen);
    /* The PMIC driver may start after this one. The first look at a card that is
     * already at 1.8 V must not fail for it: sdport would start the card with clock 0. */
    s=base;s.Variant=&Vendor53;s.UhsSdr50=s.UhsDdr50=s.UhsSdr104=s.CardAt18=1;s.AtIo18=0;
    s.Speed=SdBusSpeedNormal;s.RequestedHz=400000;providers=0;clock=0;
    MmcWrite(&s,SmWidth,1);
    for (int speed=SdBusSpeedSDR50;speed<=SdBusSpeedSDR104;speed+=2) {
        MMC_SLOT t=s;
        assert(SetSpeed(&t,speed)==0 && t.TuningFallback && t.Speed==SdBusSpeedSDR25 && !t.AtIo18 && clock==400000u);
        assert(SetClock(&t,208000)==0 && clock==208000000u);
        seen=0;
        assert(TuneSd(&t)==0 && !seen);
        /* It is there when sdport starts the card. */
        providers=1;
        assert(SetSpeed(&t,speed)==0 && !t.TuningFallback && t.Speed==speed && t.AtIo18);
        lo=0;hi=11;bad=15;
        assert(TuneSd(&t)==0 && t.Tuned && t.Sample==6);
        providers=0;
    }
    /* DDR50 samples both edges, so 50 MHz SDR is no way out, and neither is it with the IO in between. */
    {
        MMC_SLOT t=s;
        assert(SetSpeed(&t,SdBusSpeedDDR50)==STATUS_NOT_FOUND && !t.TuningFallback && t.Speed==SdBusSpeedNormal);
        providers=voltageBroken=1;
        assert(SetSpeed(&t,SdBusSpeedSDR104)==STATUS_IO_DEVICE_ERROR && !t.TuningFallback);
        voltageBroken=0;
    }
    /* sdport starts a card with clock 0 after a failed first look. */
    s.AtIo18=1;
    assert(SetSpeed(&s,SdBusSpeedSDR104)==0);
    assert(SetClock(&s,0)==0 && s.RequestedHz==208000000u && clock==208000000u);
    assert(SetSpeed(&s,SdBusSpeedNormal)==0 && SetClock(&s,0)==0 && clock==25000000u);
    assert(SetClock(&s,400)==0 && clock==400000u);
    assert(SetClock(&s,MAXULONG)==STATUS_INVALID_PARAMETER);
    puts("PASS TM4 table, phases, CMD21 every word, narrow window rejection, failed FIFO recovery, host reset, SD CMD19 and its fallback, late voltage providers, clock 0");
}
"""
# The SdSetClock case of BusOperationImpl as a function.
setclock = ("""
typedef struct { struct { ULONG FrequencyKhz; } Parameters; } SDPORT_BUS_OPERATION;
static NTSTATUS SetClock(MMC_SLOT *slot, ULONG khz) {
    SDPORT_BUS_OPERATION op = {{khz}}, *Op = &op;
""", "}\n")
source = ''.join([preamble, part(regs, '#define BIT32', '} MMC_VARIANT;'), '} MMC_VARIANT;',
                  part(platform, 'static const MMC_VARIANT Vendor46', 'static const MMC_VARIANT Vendor56'),
                  part(uhs, 'static const ULONG SdPattern', '// The card still works on'), mock,
                  part(platform, '        const BOOLEAN io18 =', '    }\n    Slot->AtIo18'), fifo,
                  part(uhs, 'static BOOLEAN MmcUhsCapable', '// sdport may probe'),
                  part(uhs, 'static ULONG SpeedLimit', '// SD Physical Layer'),
                  setclock[0], part(driver, '        if (Op->Parameters.FrequencyKhz', '    case SdSetVoltage:'), setclock[1],
                  uhs[uhs.index('static VOID TuningSettle'):],
                  part(driver, 'static ULONG ReportedBusHz', 'static VOID TraceBusState'), main])
cc = shlex.split(os.environ.get('CC') or 'cc')
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / "tuning"
    subprocess.run([*cc, '-x', 'c', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-variable', '-O1',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-', '-o', test],
                   input=source, text=True, check=True)
    subprocess.run([test], check=True)

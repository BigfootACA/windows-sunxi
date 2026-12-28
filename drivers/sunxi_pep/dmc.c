/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntifs.h>
#include "pep.h"
#include "dmc.h"
#include "ppm.h"
#include "media_clock_map.h"
#include "dmc_bandwidth.h"
#include "../../lib/sunxi_common/sunxi_log.h"

extern ULONGLONG DmcSmc(ULONG id);
#define STATES 4u
#define CLK_FIELDS 0x0700001fu
static struct {
    PDEVICE_OBJECT Pdo;
    volatile ULONG *Clock;
    ULONG Hz[STATES], Div[STATES], HoldMs;
    HANDLE Worker;
    KEVENT Gate;
    KEVENT Wake;
    volatile LONG Stop, Online, Vote[DmcClients];
} Dmc;

/* A733 NSI-v2 target agent, offsets relative to PMU_ENABLE. Neither
 * window includes QoS controls. Only the DMC thread uses the counters. */
enum { TaEnable, TaClear, TaPeriod, TaReadReq, TaWriteReq, TaRead, TaWrite, TaWords };
static struct {
    volatile ULONG *Port[2];
    ULONG Prior[2], Enable[2], Mode, Period, Unit, Up, Diff, Id, Quiet;
    ULONGLONG Due;
    BOOLEAN Owned;
} Nsi;

static VOID NsiRelease(BOOLEAN surprise)
{
    for (ULONG i=0; i<2; ++i) {
        volatile ULONG *p=Nsi.Port[i];
        if (!p) continue;
        if (Nsi.Owned && !surprise && READ_REGISTER_ULONG(p+TaPeriod)==Nsi.Period) {
            WRITE_REGISTER_ULONG(p+TaEnable,READ_REGISTER_ULONG(p+TaEnable)&~1u);
            WRITE_REGISTER_ULONG(p+TaPeriod,Nsi.Prior[i]);
            WRITE_REGISTER_ULONG(p+TaEnable,Nsi.Enable[i]);
        }
        MmUnmapIoSpace((PVOID)p,TaWords*sizeof(ULONG));
    }
    RtlZeroMemory(&Nsi,sizeof(Nsi));
}

static VOID NsiAttach(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    ULONG mode=0, v[6];
    SUNXI_DSD dsd;
    SUNXI_ARG list,arg;
    ULONGLONG value;
    if (!DmcParameter(L"DmcNsiMode",&mode) || (mode!=1 && mode!=2) ||
        !NT_SUCCESS(SunxiEvaluateDsd(Dmc.Pdo,&dsd))) return;
    if (!NT_SUCCESS(SunxiProperty(dsd,"sunxi,dmc-nsi-ta",&list)) ||
        NT_SUCCESS(SunxiElement(list,RTL_NUMBER_OF(v),&arg))) goto done;
    for (ULONG i=0; i<RTL_NUMBER_OF(v); ++i) {
        if (!NT_SUCCESS(SunxiElement(list,i,&arg)) || !NT_SUCCESS(SunxiInteger(arg,&value)) ||
            !value || value>MAXULONG) goto done;
        v[i]=(ULONG)value;
    }
    if (v[1]<=v[0] || v[1]-v[0]!=0x200 || v[3]>256 || (v[3]&(v[3]-1)) ||
        v[4]>100 || v[5]>=v[4]) goto done;
    Nsi.Period=(ULONG)((ULONGLONG)v[2]*Dmc.HoldMs/1000);
    if (!Nsi.Period) goto done;
    for (ULONG i=0; i<2; ++i) {
        Nsi.Port[i]=MediaMapRange(v[i],TaWords*sizeof(ULONG),raw,translated,PAGE_READWRITE);
        if (!Nsi.Port[i]) goto done;
    }
    Nsi.Mode=mode;
    Nsi.Unit=v[3];
    Nsi.Up=v[4];
    Nsi.Diff=v[5];
    Nsi.Id=STATES-1;
done:
    ExFreePool(dsd);
    if (!Nsi.Mode) NsiRelease(FALSE);
}

static VOID NsiStart(VOID)
{
    if (!Nsi.Mode) return;
    /* Never disturb another owner's active measurement. Check both
     * targets before changing either one. */
    for (ULONG i=0; i<2; ++i) {
        volatile ULONG *p=Nsi.Port[i];
        Nsi.Enable[i]=READ_REGISTER_ULONG(p+TaEnable);
        Nsi.Prior[i]=READ_REGISTER_ULONG(p+TaPeriod);
        /* A733 hands both agents off enabled, with zero period and all
         * counters clear. Leave any configured or live sample alone. */
        if ((Nsi.Enable[i]&1u) && (Nsi.Enable[i]!=1u || Nsi.Prior[i] ||
            READ_REGISTER_ULONG(p+TaClear) || READ_REGISTER_ULONG(p+TaReadReq) ||
            READ_REGISTER_ULONG(p+TaWriteReq) || READ_REGISTER_ULONG(p+TaRead) ||
            READ_REGISTER_ULONG(p+TaWrite))) {
            TraceLoggingWrite(SunxiTrace,"DmcNsiBusy",TraceLoggingUInt32(i,"Port"));
            Nsi.Mode=0;
            return;
        }
    }
    Nsi.Owned=TRUE;
    for (ULONG i=0; i<2; ++i) {
        volatile ULONG *p=Nsi.Port[i];
        WRITE_REGISTER_ULONG(p+TaEnable,Nsi.Enable[i]&~1u);
        WRITE_REGISTER_ULONG(p+TaPeriod,Nsi.Period);
        WRITE_REGISTER_ULONG(p+TaClear,READ_REGISTER_ULONG(p+TaClear)|1u);
        WRITE_REGISTER_ULONG(p+TaEnable,READ_REGISTER_ULONG(p+TaEnable)|1u);
    }
    Nsi.Due=KeQueryInterruptTime()+10000ull*Dmc.HoldMs;
}

static VOID NsiSample(ULONG active, ULONG clients)
{
    if (!Nsi.Mode) return;
    ULONGLONG now=KeQueryInterruptTime();
    if (clients!=STATES-1 && Nsi.Quiet) {
        /* A vote wakes the worker immediately. Cancel idle backoff
         * without ever postponing an already due sample. */
        Nsi.Quiet=0;
        ULONGLONG next=now+10000ull*Dmc.HoldMs;
        if (Nsi.Due>next) Nsi.Due=next;
    }
    if (now<Nsi.Due) return;
    ULONG reads[2], writes[2];
    ULONGLONG bytes=0;
    for (ULONG i=0; i<2; ++i) {
        volatile ULONG *p=Nsi.Port[i];
        if (!(READ_REGISTER_ULONG(p+TaEnable)&1u) || READ_REGISTER_ULONG(p+TaPeriod)!=Nsi.Period) {
            TraceLoggingWrite(SunxiTrace,"DmcNsiLost",TraceLoggingUInt32(i,"Port"));
            Nsi.Mode=0;
            return;
        }
        reads[i]=READ_REGISTER_ULONG(p+TaRead);
        writes[i]=READ_REGISTER_ULONG(p+TaWrite);
        bytes+=((ULONGLONG)reads[i]+writes[i])*Nsi.Unit;
    }
    Nsi.Id=DmcBandwidthId(Dmc.Hz,STATES,active,bytes,Dmc.HoldMs,Nsi.Up,Nsi.Diff);
    ULONG poll=DmcPollMs(&Nsi.Quiet,Dmc.HoldMs,Nsi.Mode==2,
        active==STATES-1 && clients==STATES-1,Dmc.Hz[STATES-1],bytes,Nsi.Up-Nsi.Diff);
    Nsi.Due=KeQueryInterruptTime()+10000ull*poll;
    TraceLoggingWrite(SunxiTrace,"DmcNsi",
        TraceLoggingUInt32(Nsi.Mode,"Mode"),TraceLoggingUInt32(active,"ActiveId"),
        TraceLoggingUInt32(clients,"ClientId"),TraceLoggingUInt32(poll,"NextPollMs"),
        TraceLoggingUInt32(Nsi.Id,"BandwidthId"),TraceLoggingUInt32(Dmc.HoldMs,"Ms"),
        TraceLoggingUInt32(Nsi.Unit,"Unit"),TraceLoggingUInt64(bytes,"Bytes"),
        TraceLoggingUInt32(reads[0],"R0"),TraceLoggingUInt32(writes[0],"W0"),
        TraceLoggingUInt32(reads[1],"R1"),TraceLoggingUInt32(writes[1],"W1"));
}

/* Optional commissioning mode. The operator can open the allowed range
 * one trained step at a time. Production policy never polls the registry. */
static ULONG Limit(VOID)
{
    ULONG limit = 0;
    if (!DmcParameter(L"DmcMaxId",&limit) || limit>=STATES) return 0;
    return limit;
}

static BOOLEAN ReadStates(PDEVICE_OBJECT pdo)
{
    SUNXI_DSD dsd;
    SUNXI_ARG list, arg;
    ULONGLONG hz, div, hold;
    BOOLEAN ok = FALSE;
    if (!pdo || !NT_SUCCESS(SunxiEvaluateDsd(pdo,&dsd))) return FALSE;
    if (!NT_SUCCESS(SunxiProperty(dsd,"sunxi,dmc-hold-ms",&arg)) ||
        !NT_SUCCESS(SunxiInteger(arg,&hold)) || !hold || hold > 1000 ||
        !NT_SUCCESS(SunxiProperty(dsd,"sunxi,dmc-pstates",&list)) ||
        NT_SUCCESS(SunxiElement(list,2*STATES,&arg))) goto out;
    for (ULONG i=0; i<STATES; ++i) {
        if (!NT_SUCCESS(SunxiElement(list,2*i,&arg)) || !NT_SUCCESS(SunxiInteger(arg,&hz)) ||
            !NT_SUCCESS(SunxiElement(list,2*i+1,&arg)) || !NT_SUCCESS(SunxiInteger(arg,&div)) ||
            !hz || hz>MAXULONG || div>31 || (!i && div!=3) ||
            (i && (div<=Dmc.Div[i-1] || hz!=(4ull*Dmc.Hz[0])/(div+1)))) goto out;
        Dmc.Hz[i]=(ULONG)hz;
        Dmc.Div[i]=(ULONG)div;
    }
    Dmc.HoldMs=(ULONG)hold;
    ok=TRUE;
out:
    ExFreePool(dsd);
    return ok;
}

/* No SMC or blocking in PPM or device callbacks. A larger vote needs
 * more bandwidth. Avoid waking the system thread for repeated requests. */
VOID DmcVote(ULONG client, ULONG level, ULONG maximum)
{
    if (client>=DmcClients || !maximum || level>maximum) return;
    LONG vote=(LONG)(((ULONGLONG)level*(STATES-1)+maximum-1)/maximum);
    if (InterlockedExchange(&Dmc.Vote[client],vote)!=vote &&
        ReadAcquire(&Dmc.Online) && KeGetCurrentIrql()<=DISPATCH_LEVEL)
        KeSetEvent(&Dmc.Wake,IO_NO_INCREMENT,FALSE);
}

static ULONG ClientTarget(VOID)
{
    ULONG id=STATES-1;
    for (ULONG i=0; i<DmcClients; ++i) {
        ULONG request=STATES-1-(ULONG)ReadAcquire(&Dmc.Vote[i]);
        if (request<id) id=request;
    }
    return id;
}

static ULONG Target(ULONG current, ULONG *clients)
{
    *clients=ClientTarget();
    NsiSample(current,*clients);
    return Nsi.Mode==2 && Nsi.Id<*clients ? Nsi.Id : *clients;
}

static BOOLEAN Change(ULONG id)
{
    TraceLoggingWrite(SunxiTrace,"DmcRequest",TraceLoggingUInt32(id,"Id"));
    LARGE_INTEGER freq;
    LARGE_INTEGER start=KeQueryPerformanceCounter(&freq);
    ULONGLONG result=DmcSmc(id);
    /* BL31 0x2064 queues message 0x96 with attr=0. It does not wait for
     * feedback or initialise the returned byte (unlike attr=2 messages).
     * Reject non-byte SMCCC errors. Only a verified hardware transition
     * counts as success, including when x0 happens to be zero. */
    ULONG clock=0;
    BOOLEAN ok=FALSE;
    for (ULONG tries=0; tries<100; ++tries) {
        clock=READ_REGISTER_ULONG(Dmc.Clock);
        if (result>MAXUCHAR) break;
        if ((clock&CLK_FIELDS)==Dmc.Div[id]) {
            KeStallExecutionProcessor(10);
            clock=READ_REGISTER_ULONG(Dmc.Clock);
            if ((clock&CLK_FIELDS)==Dmc.Div[id]) { ok=TRUE; break; }
        }
        KeStallExecutionProcessor(5);
    }
    if (!ok && result<=MAXUCHAR) {
        LARGE_INTEGER wait;
        wait.QuadPart=-100000; /* recheck once after a delayed SCP reply */
        KeDelayExecutionThread(KernelMode,FALSE,&wait);
        clock=READ_REGISTER_ULONG(Dmc.Clock);
        if ((clock&CLK_FIELDS)==Dmc.Div[id]) {
            KeStallExecutionProcessor(10);
            clock=READ_REGISTER_ULONG(Dmc.Clock);
            ok=(clock&CLK_FIELDS)==Dmc.Div[id];
        }
    }
    LARGE_INTEGER end=KeQueryPerformanceCounter(NULL);
    TraceLoggingWrite(SunxiTrace,"DmcTransition",
        TraceLoggingUInt32(id,"Id"),TraceLoggingUInt32(Dmc.Hz[id],"RequestedHz"),
        TraceLoggingHexUInt64(result,"SmcResult"),TraceLoggingHexUInt32(clock,"Clock"),
        TraceLoggingUInt64(freq.QuadPart ? (end.QuadPart-start.QuadPart)*1000000ull/freq.QuadPart : 0,"ElapsedUs"),
        TraceLoggingBoolean(ok,"Verified"));
    return ok;
}

static VOID Worker(PVOID unused)
{
    UNREFERENCED_PARAMETER(unused);
    ULONG current=0, mode=0;
    LARGE_INTEGER interval;
    interval.QuadPart=-10000000LL;
    (void)DmcParameter(L"DmcMode",&mode);
    BOOLEAN failed=FALSE;
    LARGE_INTEGER hold;
    hold.QuadPart=-10000LL*Dmc.HoldMs;
    /* Even a same-ID call toggles SCP's FSP bank. Never issue a no-op
     * SMC. Test mode starts read-only until the operator opens a range. */
    if (mode==1 || mode==2) {
        if (mode==1 && !ReadAcquire(&Dmc.Stop)) NsiStart();
        while (!ReadAcquire(&Dmc.Stop)) {
            ULONG clients;
            ULONG wanted=Target(current,&clients);
            if (mode==2) {
                ULONG limit=Limit();
                if (wanted>limit) wanted=limit;
                TraceLoggingWrite(SunxiTrace,"DmcSample",
                    TraceLoggingUInt32(current,"Id"),TraceLoggingUInt32(wanted,"Target"),
                    TraceLoggingUInt32(limit,"Limit"),TraceLoggingHexUInt32(READ_REGISTER_ULONG(Dmc.Clock),"Clock"),
                    TraceLoggingUInt32(Dmc.Vote[0],"Little"),TraceLoggingUInt32(Dmc.Vote[1],"Big"),
                    TraceLoggingUInt32(Dmc.Vote[DmcNpu],"Npu"),TraceLoggingUInt32(Dmc.Vote[DmcVe],"Ve"),
                    TraceLoggingUInt32(Dmc.Vote[DmcGpu],"Gpu"),TraceLoggingUInt32(Dmc.Vote[DmcVeDec],"VeDec"));
            }
            if (current==wanted) {
                PpmTraceDsu();
                LARGE_INTEGER wait;
                PLARGE_INTEGER timeout=mode==2 ? &interval : NULL;
                if (Nsi.Mode) {
                    ULONGLONG now=KeQueryInterruptTime();
                    if (Nsi.Due<=now) continue;
                    wait.QuadPart=-(LONGLONG)(Nsi.Due-now);
                    timeout=&wait;
                }
                KeWaitForSingleObject(&Dmc.Wake,Executive,KernelMode,FALSE,timeout);
                continue;
            }
            if (wanted>current) {
                if (KeWaitForSingleObject(&Dmc.Wake,Executive,KernelMode,FALSE,&hold)!=STATUS_TIMEOUT)
                    continue;
                if (ReadAcquire(&Dmc.Stop)) continue;
                if (Target(current,&clients)<wanted) continue;
                if (mode==2 && Limit()<=current) continue;
                wanted=current+1; /* one trained step down per hold interval */
            }
            PpmTraceDsu();
            if (Nsi.Mode==2) {
                TraceLoggingWrite(SunxiTrace,"DmcDecision",
                    TraceLoggingUInt32(current,"ActiveId"),TraceLoggingUInt32(clients,"ClientId"),
                    TraceLoggingUInt32(Nsi.Id,"BandwidthId"),TraceLoggingUInt32(wanted,"NextId"),
                    TraceLoggingBoolean(Nsi.Id<clients,"BandwidthLimited"));
            }
            if ((READ_REGISTER_ULONG(Dmc.Clock)&CLK_FIELDS)!=Dmc.Div[current] || !Change(wanted)) {
                failed=TRUE;
                break;
            }
            current=wanted;
        }
        if (ReadAcquire(&Dmc.Stop)!=2 && (current || failed)) {
            ULONG actual=READ_REGISTER_ULONG(Dmc.Clock)&CLK_FIELDS;
            for (ULONG i=1; i<STATES; ++i)
                if (actual==Dmc.Div[i]) { (void)Change(0); break; }
        }
    }
    InterlockedExchange(&Dmc.Online,0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID DmcInitialize(VOID)
{
    KeInitializeEvent(&Dmc.Gate,SynchronizationEvent,TRUE);
    KeInitializeEvent(&Dmc.Wake,SynchronizationEvent,FALSE);
}

VOID DmcDetach(BOOLEAN surprise)
{
    KeWaitForSingleObject(&Dmc.Gate,Executive,KernelMode,FALSE,NULL);
    if (Dmc.Worker) {
        InterlockedExchange(&Dmc.Online,0);
        InterlockedExchange(&Dmc.Stop,surprise?2:1);
        KeSetEvent(&Dmc.Wake,IO_NO_INCREMENT,FALSE);
        (void)ZwWaitForSingleObject(Dmc.Worker,FALSE,NULL);
        ZwClose(Dmc.Worker);
        Dmc.Worker=NULL;
        NsiRelease(surprise);
        MmUnmapIoSpace((PVOID)Dmc.Clock,sizeof(ULONG));
        Dmc.Clock=NULL;
    }
    KeSetEvent(&Dmc.Gate,IO_NO_INCREMENT,FALSE);
}

VOID DmcAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    OBJECT_ATTRIBUTES attributes;
    KeWaitForSingleObject(&Dmc.Gate,Executive,KernelMode,FALSE,NULL);
    if (pdo) Dmc.Pdo=pdo;
    ULONG mode=0;
    if (Dmc.Worker || !DmcParameter(L"DmcMode",&mode) || (mode!=1 && mode!=2) || !ReadStates(Dmc.Pdo))
        goto out;
    Dmc.Clock=MediaMapRegister("sunxi,dmc-clock",Dmc.Pdo,raw,translated,PAGE_READONLY);
    if (!Dmc.Clock) goto out;
    if ((READ_REGISTER_ULONG(Dmc.Clock)&CLK_FIELDS)==Dmc.Div[0]) {
        if (mode==1) NsiAttach(raw,translated);
        Dmc.Stop=0;
        KeClearEvent(&Dmc.Wake);
        InterlockedExchange(&Dmc.Online,1);
        InitializeObjectAttributes(&attributes,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
        if (NT_SUCCESS(PsCreateSystemThread(&Dmc.Worker,SYNCHRONIZE,&attributes,NULL,NULL,Worker,NULL)))
            goto out;
        Dmc.Worker=NULL;
        InterlockedExchange(&Dmc.Online,0);
        NsiRelease(FALSE);
    }
    MmUnmapIoSpace((PVOID)Dmc.Clock,sizeof(ULONG));
    Dmc.Clock=NULL;
out:
    KeSetEvent(&Dmc.Gate,IO_NO_INCREMENT,FALSE);
}

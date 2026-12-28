/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pep.h"
#include "dmc.h"
#include "ve_clock.h"
#include "ve_clock_policy.h"
#include "media_opp.h"
#include <initguid.h>
#include "../sunxi_cedar_ve/sunxi_ve_clock_interface.h"

/* A733 VE_ENC0_CLK and VE_DEC_CLK. Match the firmware tag to one four-byte PEP0 resource.
 * Never map a _DSD address directly. Only PnP's translated resource is used. */
typedef struct {
    FAST_MUTEX Lock;
    BOOLEAN Initialized, Published;
    PDEVICE_OBJECT Pdo;
    UNICODE_STRING Link;
    volatile ULONG *Reg;
    SUNXI_VE_CLOCK_STATE State;
    ULONGLONG LastStart;
    unsigned int Quiet, BusyUs;
    MEDIA_OPPS Opp;
    ULONG Level, LastHz;
    LONG References;
    ULONG DmcClient;
} VE_CLOCK;

static VE_CLOCK Encoder, Decoder;

#include "media_clock_map.h"

static VOID SetLevel(VE_CLOCK *ve, ULONG level)
{
    SUNXI_VE_CLOCK_STATE *c = &ve->State;
    const ULONG old = READ_REGISTER_ULONG(ve->Reg);
    if (level >= ve->Opp.Count || MediaOppHz(&ve->Opp,old) != ve->Opp.Hz[ve->Level]) goto mismatch;
    if (level == ve->Level) return;
    WRITE_REGISTER_ULONG(ve->Reg, (old & ~MEDIA_CLK_FIELDS) | ve->Opp.Config[level]);
    if (MediaOppHz(&ve->Opp, READ_REGISTER_ULONG(ve->Reg)) != ve->Opp.Hz[level]) goto mismatch;
    TraceLoggingWrite(SunxiTrace,"PepVeLevel",
        TraceLoggingBoolean(ve == &Decoder,"Decoder"),
        TraceLoggingUInt32(ve->Opp.Hz[ve->Level],"BeforeHz"),
        TraceLoggingUInt32(ve->Opp.Hz[level],"AfterHz"));
    ve->Level = level;
    c->CurrentMHz = ve->Opp.Hz[level] / 1000000u;
    KeStallExecutionProcessor(1);
    ++c->Changes;
    return;
mismatch:
    ++c->Errors;
    c->Enabled = FALSE;
}

static NTSTATUS Report(PVOID context, SUNXI_VE_CLOCK_EVENT event, ULONG width, ULONG height,
                       ULONG elapsedUs, SUNXI_VE_CLOCK_STATE *out)
{
    VE_CLOCK *ve = context;
    if ((ve != &Encoder && ve != &Decoder) || !out || (ULONG)event > VeClockIdle) return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&ve->Lock);
    SUNXI_VE_CLOCK_STATE *c = &ve->State;
    if (!ve->Reg) {
        ExReleaseFastMutex(&ve->Lock);
        return STATUS_DEVICE_NOT_READY;
    }
    if (event == VeClockBegin && c->Enabled) DmcVote(ve->DmcClient,1,1);
    if (c->Enabled) {
        if (event == VeClockBegin) {
            const ULONGLONG now = KeQueryInterruptTime();
            const ULONGLONG dt = (now - ve->LastStart) / 10u;
            const ULONG interval = ve->LastStart && dt < MAXULONG ? (ULONG)dt : 0u;
            ve->LastStart = now;
            SetLevel(ve,VeDemandLevel(width, height, ve->LastHz, ve->BusyUs, interval, &ve->Quiet,
                                  ve->Opp.Hz, ve->Opp.Count));
        } else if (event == VeClockDone) {
            c->LastFrameMHz = c->CurrentMHz;
            /* ABI 4 retains the original low/mid/high counter slots. */
            ve->LastHz = ve->Opp.Hz[ve->Level];
            if (ve->Level == 0) ++c->Frames200;
            else if (ve->Level == ve->Opp.Count - 1) ++c->Frames600;
            else ++c->Frames300;
            ve->BusyUs = elapsedUs;
        } else if (event == VeClockIdle) {
            SetLevel(ve,ve->Opp.Boot);
            ve->LastStart = 0;
        }
    }
    if (event == VeClockIdle || !c->Enabled) DmcVote(ve->DmcClient,0,1);
    *out = *c;
    out->CurrentMHz = MediaOppHz(&ve->Opp, READ_REGISTER_ULONG(ve->Reg)) / 1000000u;
    ExReleaseFastMutex(&ve->Lock);
    return STATUS_SUCCESS;
}

static VOID Detach(VE_CLOCK *ve)
{
    if (!ve->Initialized) return;
    ExAcquireFastMutex(&ve->Lock);
    BOOLEAN published = ve->Published;
    UNICODE_STRING link = ve->Link;
    volatile ULONG *reg = ve->Reg;
    ve->Published = FALSE;
    RtlZeroMemory(&ve->Link, sizeof(ve->Link));
    ve->Reg = NULL;
    ve->State.Enabled = FALSE;
    DmcVote(ve->DmcClient,0,1);
    ExReleaseFastMutex(&ve->Lock);
    if (published) IoSetDeviceInterfaceState(&link, FALSE);
    if (link.Buffer) RtlFreeUnicodeString(&link);
    if (reg) MmUnmapIoSpace((PVOID)reg, sizeof(ULONG));
}

static VOID Attach(VE_CLOCK *ve, ULONG client, const GUID *id, PCSTR key, PCSTR tag,
                   PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    if (!ve->Initialized) {
        ExInitializeFastMutex(&ve->Lock);
        ve->DmcClient = client;
        ve->Initialized = TRUE;
    }
    if (pdo) ve->Pdo = pdo;
    MEDIA_OPPS opp;
    if (ve->Reg || !MediaOppRead(ve->Pdo,key,TRUE,&opp)) return;
    volatile ULONG *reg = MediaMapClock(tag, ve->Pdo, raw, translated);
    if (!reg) return;
    if (MediaOppHz(&opp, READ_REGISTER_ULONG(reg)) != opp.Hz[opp.Boot] ||
        !NT_SUCCESS(IoRegisterDeviceInterface(ve->Pdo, id, NULL, &ve->Link))) {
        MmUnmapIoSpace((PVOID)reg, sizeof(ULONG));
        return;
    }
    ExAcquireFastMutex(&ve->Lock);
    ve->Reg = reg;
    ve->Opp = opp;
    ve->Level = opp.Boot;
    ve->State.CurrentMHz = opp.Hz[opp.Boot] / 1000000u;
    ve->State.MaxMHz = opp.Hz[opp.Count - 1u] / 1000000u;
    ve->State.Enabled = TRUE;
    ve->State.IdleMs = SUNXI_VE_ENC_IDLE_MS;
    ve->LastStart = 0;
    ve->Quiet = ve->BusyUs = ve->LastHz = 0;
    ve->Published = TRUE;
    ExReleaseFastMutex(&ve->Lock);
    if (!NT_SUCCESS(IoSetDeviceInterfaceState(&ve->Link, TRUE))) {
        ExAcquireFastMutex(&ve->Lock);
        ve->Published = FALSE;
        ExReleaseFastMutex(&ve->Lock);
        Detach(ve);
    }
}

VOID PepVeClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    Attach(&Encoder,DmcVe,&GUID_SUNXI_VE_CLOCK_INTERFACE,"ve-enc0","sunxi,ve-enc0-clock",pdo,raw,translated);
    Attach(&Decoder,DmcVeDec,&GUID_SUNXI_VE_DEC_CLOCK_INTERFACE,"ve-dec","sunxi,ve-dec-clock",pdo,raw,translated);
}

VOID PepVeClockDetach(VOID)
{
    Detach(&Decoder);
    Detach(&Encoder);
}

static VOID Ref(PVOID context) { InterlockedIncrement(&((VE_CLOCK *)context)->References); }
static VOID Unref(PVOID context) { InterlockedDecrement(&((VE_CLOCK *)context)->References); }

NTSTATUS PepVeClockQuery(PIO_STACK_LOCATION stack)
{
    const GUID *type = stack->Parameters.QueryInterface.InterfaceType;
    SUNXI_VE_CLOCK_INTERFACE *out = (SUNXI_VE_CLOCK_INTERFACE *)stack->Parameters.QueryInterface.Interface;
    VE_CLOCK *ve;
    if (type && IsEqualGUID(type, &GUID_SUNXI_VE_CLOCK_INTERFACE)) ve = &Encoder;
    else if (type && IsEqualGUID(type, &GUID_SUNXI_VE_DEC_CLOCK_INTERFACE)) ve = &Decoder;
    else return STATUS_NOT_SUPPORTED;
    if (!out || stack->Parameters.QueryInterface.Version != SUNXI_VE_CLOCK_VERSION ||
        stack->Parameters.QueryInterface.Size < sizeof(*out)) return STATUS_INVALID_PARAMETER;
    if (!ve->Initialized) return STATUS_DEVICE_NOT_READY;
    ExAcquireFastMutex(&ve->Lock);
    BOOLEAN ready = ve->Published && ve->Reg != NULL;
    ExReleaseFastMutex(&ve->Lock);
    if (!ready) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(out, sizeof(*out));
    out->Header.Size = sizeof(*out);
    out->Header.Version = SUNXI_VE_CLOCK_VERSION;
    out->Header.Context = ve;
    out->Header.InterfaceReference = Ref;
    out->Header.InterfaceDereference = Unref;
    out->Report = Report;
    Ref(ve);
    return STATUS_SUCCESS;
}

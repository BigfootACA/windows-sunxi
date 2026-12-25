/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What to do when the receiver has gone deaf.
 *
 * Seen on the board: the data pipe stops under load, and some seconds later
 * the firmware loses the link, finds no network and gets no answer to an
 * authentication, while it still answers commands. Presumably all its receive
 * buffers wait for the pipe.
 *
 * A silent data pipe alone is normal on an idle network. Something else has to
 * go wrong at the same time to make it a suspicion (AicSuspect), and even that
 * happens when an access point is switched off. Therefore:
 *  1. the data receives are cancelled and sent again, which harms nobody;
 *  2. a scan tells whether the radio hears anything. Only silence on a channel
 *     that is measured as busy proves the fault. Then the station is stopped
 *     and started again with a reset of the MAC, and another scan follows;
 *  3. if that is silent as well, the firmware counts as lost. Only loading it
 *     again helps then: see the end of this file.
 * A scan of the system is as good as our own, which waits for it. Faults that
 * have been cured count against a limit per hour; beyond it, the next one
 * leads to step 3 directly.
 *
 * USB only. On SDIO messages and data share one FIFO, so there is no silent data
 * pipe to see; and a restart would load the firmware into a chip that still
 * runs, which needs a power cycle first.
 *
 * Engine thread only.
 */
#include "wifi.h"

enum {
    AIC_DEAF_MS = 8000,       // no data for so long
    AIC_BACKLOG_MS = 2000,    // for the firmware to send what it has kept
    AIC_RETRY_MS = 500,       // the station is busy with something else
    AIC_CHECK_MS = 60000,     // to find the time for a scan
    AIC_CALM_MS = 60000,      // after a false alarm
    AIC_WINDOW_MS = 3600000,
    AIC_BUSY_PERCENT = 10     // a channel on which somebody must be sending
};

static VOID Trace(AIC_WIFI *w,PCSTR stage,NTSTATUS status=STATUS_SUCCESS)
{
    const AIC_RECOVERY &r=w->Recovery;
    AIC_RECEIVE_RESTART none={};
    AicTraceRecovery(stage,r.Cause?r.Cause:"",r.Number,r.Started?(ULONG)(AicMilliseconds()-r.Started):0,
        &none,status);
}
static VOID End(AIC_WIFI *w,PCSTR stage,NTSTATUS status=STATUS_SUCCESS)
{
    AIC_RECOVERY &r=w->Recovery;
    Trace(w,stage,status);
    r.Stage=AIC_RECOVERY::Idle;
    r.Cause=nullptr;
}
// A cured fault, or the attempt to cure one.
static VOID Count(AIC_RECOVERY &r)
{
    if(r.Counted)return;
    r.Counted=TRUE;
    r.Faults[r.FaultCount++%ARRAYSIZE(r.Faults)]=AicMilliseconds();
}
static BOOLEAN LimitReached(const AIC_RECOVERY &r)
{
    return r.FaultCount>=ARRAYSIZE(r.Faults) &&
        AicMilliseconds()-r.Faults[r.FaultCount%ARRAYSIZE(r.Faults)]<AIC_WINDOW_MS;
}
// Evidence counts from now on.
static VOID Check(AIC_WIFI *w)
{
    AIC_RECOVERY &r=w->Recovery;
    r.Stage=AIC_RECOVERY::Checking;
    r.Since=AicMilliseconds();
    r.Heard=r.Deaf=r.Unclear=FALSE;
    r.At=0;
    r.Deadline=r.Since+AIC_CHECK_MS;
}

/* ---- evidence ---- */

VOID AicSuspect(AIC_WIFI *w,PCSTR cause)
{
    AIC_PIPE_HEALTH data;
    AIC_RECOVERY &r=w->Recovery;
    if(w->Sdio || r.Stage!=AIC_RECOVERY::Idle || r.Cause || w->Phase!=AicUp || !w->Session.Link.Stream)return;
    AicSessionHealth(&w->Session,FALSE,&data);
    if(!data.Receives || data.ReceivedAge<AIC_DEAF_MS)return;
    if(r.CalmUntil && AicMilliseconds()<r.CalmUntil)return;
    r.Cause=cause;
}
VOID AicRecoveryScanned(AIC_WIFI *w,const AIC_SCAN_TASK *scan)
{
    AIC_RECOVERY &r=w->Recovery;
    const BOOLEAN complete=scan->Result==AIC_STA_SCAN_OK && !scan->OneBss &&
        (!scan->Channels || scan->Channels*2>=w->ChannelCount);
    const BOOLEAN deaf=complete && !scan->Heard && scan->Surveys && scan->BusyPercent>=AIC_BUSY_PERCENT;
    if(r.Stage==AIC_RECOVERY::Idle) {
        if(deaf)AicSuspect(w,"empty scan");
        return;
    }
    // One from before the last step says nothing about it.
    if(scan->Started<r.Since)return;
    if(scan->Heard)r.Heard=TRUE;
    else if(deaf)r.Deaf=TRUE;
    else if(complete && scan->Own)r.Unclear=TRUE;
}
VOID AicRecoveryConnected(AIC_WIFI *w) { w->Recovery.Heard=TRUE; }

/* ---- the steps ---- */

static VOID Begin(AIC_WIFI *w)
{
    AIC_RECOVERY &r=w->Recovery;
    AIC_PIPE_HEALTH data;
    r.Started=AicMilliseconds();
    ++r.Number;
    r.Counted=r.Restarted=FALSE;
    Trace(w,"suspected");
    AicLookAtBus(w,"suspected");
    if(!r.Enabled) {
        r.CalmUntil=r.Started+AIC_CALM_MS;
        End(w,"turned off");
        return;
    }
    r.LastResort=LimitReached(r);
    if(r.LastResort) {
        Trace(w,"too many faults");
        Check(w);
        return;
    }
    AicSessionHealth(&w->Session,FALSE,&data);
    AIC_RECEIVE_RESTART result;
    const NTSTATUS status=AicStreamRestartReceive((AIC_STREAM *)w->Session.Link.Stream,FALSE,&result);
    AicTraceRecovery("receives sent again",r.Cause,r.Number,(ULONG)(AicMilliseconds()-r.Started),&result,status);
    // What came late is not a sign that the pipe moves.
    r.Transfers=data.Received+result.Completed;
    // The failure of the bus follows by itself.
    if(!NT_SUCCESS(status)) {
        End(w,"bus failed");
        return;
    }
    Check(w);
    r.Stage=AIC_RECOVERY::Waiting;
    r.At=r.Since+AIC_BACKLOG_MS;
}
static VOID Wait(AIC_WIFI *w)
{
    AIC_RECOVERY &r=w->Recovery;
    AIC_PIPE_HEALTH data;
    AicSessionHealth(&w->Session,FALSE,&data);
    const BOOLEAN moving=data.Received!=r.Transfers;
    if(!moving && !r.Heard && !r.Deaf && !r.Unclear && AicMilliseconds()<r.At)return;
    if(moving) {
        Trace(w,"data moves again");
        Count(r);
        if(w->Port->Link.Up)r.Heard=TRUE;
    }
    r.Stage=AIC_RECOVERY::Checking;
    r.At=0;
}
static VOID Restart(AIC_WIFI *w)
{
    AIC_RECOVERY &r=w->Recovery;
    Count(r);
    r.Restarted=TRUE;
    r.Stage=AIC_RECOVERY::Restarting;
    r.At=0;
    Trace(w,"station restarts");
    AicRestartStation(w);
}
static BOOLEAN CanListen(const AIC_WIFI *w)
{
    return !AicScanActive(w) && !w->Port->Connect.Task.Id && !w->Quiet.Id && w->RadioOn;
}
static VOID Judge(AIC_WIFI *w)
{
    AIC_RECOVERY &r=w->Recovery;
    const ULONGLONG now=AicMilliseconds();
    if(r.At && now>=r.At)r.At=0;
    if(r.Heard) {
        if(!r.Counted)r.CalmUntil=now+AIC_CALM_MS;
        End(w,r.Restarted?"cured by the restart":r.Counted?"cured by the receives":"not deaf");
    } else if(r.Deaf) {
        if(!r.Restarted && !r.LastResort) {
            Restart(w);
            return;
        }
        End(w,"device failed",STATUS_DEVICE_HARDWARE_ERROR);
        AicLost(w,"deaf");
        // Ends everything that is still open, and reports the device.
        aic_sta_on_bus_error(w->Port->Station);
        w->Port->StationFailed=TRUE;
    } else if(r.Unclear || now>=r.Deadline) {
        r.CalmUntil=now+AIC_CALM_MS;
        End(w,r.Unclear?"nothing to hear":"no time for a scan");
    } else if(!r.At && CanListen(w)) {
        if(AicScanOwn(w))Trace(w,"listening");
        else r.At=now+AIC_RETRY_MS;
    }
}
VOID AicRecover(AIC_WIFI *w)
{
    AIC_RECOVERY &r=w->Recovery;
    if(r.Stage==AIC_RECOVERY::Restarting) {
        // Settle takes it from the end of the stop to the start.
        if(w->Phase!=AicUp)return;
        Trace(w,"station restarted");
        Check(w);
    }
    if(w->Phase!=AicUp) {
        AicRecoveryEnd(w,"interrupted");
        return;
    }
    if(r.Stage==AIC_RECOVERY::Idle && r.Cause)Begin(w);
    if(r.Stage==AIC_RECOVERY::Waiting)Wait(w);
    if(r.Stage==AIC_RECOVERY::Checking)Judge(w);
}
VOID AicRecoveryEnd(AIC_WIFI *w,PCSTR stage)
{
    if(w->Recovery.Stage!=AIC_RECOVERY::Idle)End(w,stage);
    w->Recovery.Cause=nullptr;
}
// Evidence may come up after this turn of the engine has looked for it, so it
// is due as well.
ULONGLONG AicRecoveryDue(const AIC_WIFI *w)
{
    const AIC_RECOVERY &r=w->Recovery;
    const BOOLEAN evidence=r.Heard || r.Deaf || r.Unclear;
    switch(r.Stage) {
    case AIC_RECOVERY::Idle: return r.Cause?1:0;
    case AIC_RECOVERY::Waiting: return evidence?1:r.At;
    case AIC_RECOVERY::Checking:
        if(evidence || (!r.At && CanListen(w)))return 1;
        return r.At?min(r.At,r.Deadline):r.Deadline;
    default: return w->Phase==AicUp?1:0;
    }
}

/* ---- the firmware is gone ---- */

/*
 * It does not answer any more, or not even the start of the driver works. A cycle of the
 * USB port puts the chip back into its boot ROM. It comes back as the device that waits
 * for its firmware, the loader sees to that, and then all its functions are there anew:
 * this driver is removed by surprise and started again, and so is that of Bluetooth.
 *
 * It takes a second first: when the device has been unplugged, its transfers fail before
 * the system says so, and then there is nothing to cure. A few cycles per hour have to be
 * enough. Their times are written down before each one, by the uptime and not by the
 * clock, which may jump. If that fails there is no cycle, because nothing else would end
 * a loop. Without a cycle the device is reported as failed. When the loader has no
 * firmware for the chip, this driver does not start again, and there is no loop either.
 *
 * The engine does it, or, when the start has failed, Release: there is no engine then.
 */
enum {
    AIC_CYCLE_WAIT_MS = 1000,
    AIC_CYCLE_GONE_MS = 15000 // the removal has to follow
};
static const ULONGLONG hour=36000000000ull; // 100 ns

static VOID TraceCycle(const AIC_WIFI *w,PCSTR stage,ULONG number=0,NTSTATUS status=STATUS_SUCCESS)
{
    const AIC_RECEIVE_RESTART none={};
    AicTraceRecovery(stage,w->Cycle.Cause?w->Cycle.Cause:"",number,0,&none,status);
}
VOID AicLost(AIC_WIFI *w,PCSTR cause)
{
    if(!w->Cycle.Cause)w->Cycle.Cause=cause;
}
// Told by another thread.
static BOOLEAN Gone(AIC_WIFI *w) { return InterlockedCompareExchange(&w->Cycle.Gone,0,0)!=0; }
static BOOLEAN CanCycle(AIC_WIFI *w) { return w->Cycle.Enabled && !w->Sdio && !Gone(w); }
static BOOLEAN Cycle(AIC_WIFI *w)
{
    ULONGLONG at[AIC_CYCLES_KEPT]={};
    ULONG recent=0,oldest=0;
    ULONGLONG most=0;
    const ULONGLONG now=AicUptime();
    AicLoadCycles(w,at);
    for(ULONG i=0;i<AIC_CYCLES_KEPT;++i) {
        // One that is still to come cannot be right.
        const ULONGLONG age=at[i] && at[i]<=now?now-at[i]:~0ull;
        if(age<hour)++recent;
        if(age>most) {
            most=age;
            oldest=i;
        }
    }
    if(recent==AIC_CYCLES_KEPT) {
        TraceCycle(w,"too many port cycles",recent);
        return FALSE;
    }
    at[oldest]=now;
    NTSTATUS status=AicSaveCycles(w,at);
    if(!NT_SUCCESS(status)) {
        TraceCycle(w,"port cycle not noted",recent,status);
        return FALSE;
    }
    // Before it: what comes after may be lost with the driver.
    TraceCycle(w,"port cycle",recent+1);
    status=AicCyclePort(w);
    TraceCycle(w,"port cycle done",recent+1,status);
    // Also if it has failed: a device that was unplugged cannot do it, and the system may
    // tell us later than the bus. What follows is the removal, or the end of the wait.
    return TRUE;
}
static VOID GiveUp(AIC_WIFI *w)
{
    TraceCycle(w,"device failed",0,STATUS_DEVICE_HARDWARE_ERROR);
    WdfDeviceSetFailed(w->Device,WdfDeviceFailedNoRestart);
}
VOID AicFirmwareLost(AIC_WIFI *w)
{
    if(!w->Cycle.Enabled) {
        // The firmware does not come back by a restart of this driver alone.
        WdfDeviceSetFailed(w->Device,WdfDeviceFailedNoRestart);
        return;
    }
    TraceCycle(w,"firmware lost");
    // A removal can arrive at any moment, so it is looked at only once, when the time comes.
    w->Cycle.At=AicMilliseconds()+AIC_CYCLE_WAIT_MS;
}
VOID AicWatchCycle(AIC_WIFI *w)
{
    AIC_CYCLE &c=w->Cycle;
    const ULONGLONG now=AicMilliseconds();
    if(c.At && now>=c.At) {
        c.At=0;
        if(Gone(w))TraceCycle(w,"device gone");
        else if(!w->Sdio && Cycle(w))c.GiveUpAt=AicMilliseconds()+AIC_CYCLE_GONE_MS;
        else GiveUp(w);
    } else if(c.GiveUpAt && now>=c.GiveUpAt) {
        c.GiveUpAt=0;
        if(!Gone(w))GiveUp(w);
    }
}
ULONGLONG AicCycleDue(const AIC_WIFI *w) { return w->Cycle.At?w->Cycle.At:w->Cycle.GiveUpAt; }
VOID AicCycleOff(AIC_WIFI *w) { w->Cycle.At=w->Cycle.GiveUpAt=0; }
VOID AicCycleAtRelease(AIC_WIFI *w)
{
    const BOOLEAN due=w->Cycle.StartFailed && CanCycle(w);
    w->Cycle.StartFailed=FALSE;
    if(due)Cycle(w);
}
BOOLEAN AicDropReply(AIC_WIFI *w,USHORT id)
{
    AIC_CYCLE &c=w->Cycle;
    if(!c.Drops)return FALSE;
    if(c.DropAfter && (w->Phase!=AicUp || AicMilliseconds()-c.UpSince<c.DropAfter*1000ull))return FALSE;
    // Once in the life of this driver, and the next one has to know.
    const ULONG left=c.Drops-1;
    c.Drops=0;
    if(!NT_SUCCESS(AicSaveDrops(w,left)))return FALSE;
    TraceCycle(w,"a reply dropped on purpose",id);
    return TRUE;
}

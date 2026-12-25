/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Modern Standby: the device leaves D0 while its firmware keeps the link, and a magic
 * packet wakes it. The registry value WakeOnLan; without it nothing here does anything.
 *
 * The framework decides when, by its idle timer. A reference on D0 (AicStandbyHold) keeps it
 * from that as long as the display is on or something is going on that the firmware cannot
 * end alone; so a hotspot or a group stays as it is. Then come two orders:
 *  - Arm, still in D0: the firmware gets the pattern to wake for, and the IPv4 address for
 *    which it answers ARP requests until the device is back; and the receiver lets no more
 *    multicast in. If that fails, the device stays in D0;
 *  - Suspend, when it leaves D0: only the transfers end. If that fails, or without Arm, the
 *    station is stopped as ever, and the link is lost.
 * The next Start finds the phase AicSuspended and starts the transfers again. What the
 * firmware has to say, about the link for example, wakes the device as well. A request of
 * the system waits until then. If the firmware has not survived, the next command gets no
 * answer, and recovery.cpp does the rest.
 *
 * Most of it follows the vendor's Linux driver, where it is turned off. That one also loads
 * the firmware with a setting to keep working while the USB is suspended. The boot driver
 * does the same when its device has the value WakeOnLan, and here the setting is read back
 * before anything relies on it. The message that the vendor's driver sends last before a
 * suspend made no difference on the board, so there is none here.
 *
 * The firmware that we know of the D80 confirms the pattern and does nothing with it: every
 * frame that it would hand over wakes the device, and in most networks there is multicast
 * every few seconds. Hence the filter. Broadcast must stay: magic packets come that way, and
 * without it the receiver drops the beacons too, and the link ends after some 10 seconds. So
 * each broadcast frame wakes the device for a few seconds. The first frames after a resume
 * are looked at, and the system is told when one of them is a magic packet for us.
 *
 * Engine thread only.
 */
#include "wifi.h"
#include "../chip/aic_load.h"

enum {
    AIC_ANSWER_MS = 1500, // the station waits 4 s for its own, also behind ours
    AIC_SETTLE_MS = 4000, // for what is under way when the device leaves D0
    AIC_POLL_MS = 10,
    AIC_WOKEN_FRAMES = 4, // so many go to the log after a resume
    AIC_REASON_MS = 50    // for the frame that has woken the device
};
// The AIC8800D80, see load_d80() in aic_load.c.
enum : ULONG {
    AIC_CONFIG_POINTER = 0x120198,
    AIC_CONFIG_RECEIVE = 0x170, AIC_RECEIVE_SETTING = 0x0001000a, // always: is it the right place?
    AIC_CONFIG_SUSPEND = 0x19c, AIC_KEEP_WORKING = 0x01000000
};

/* ---- whether it may ---- */

// What needs the driver, and takes longer than one command. nullptr: nothing.
static PCSTR Working(AIC_WIFI *w)
{
    KIRQL irql;
    if(w->Phase!=AicUp && w->Phase!=AicSuspended)return "not started";
    if(w->Restarting || w->Recovery.Stage!=AIC_RECOVERY::Idle || w->Recovery.Cause)return "recovery";
    if(AicScanActive(w) || w->Later.Task.Id)return "scan";
    if(w->Quiet.Id)return "reset or radio switch";
    for(auto &port:w->Port) {
        if(!port.Station)continue;
        if(port.Connect.Task.Id || port.Connect.RetryAt || port.Disconnect.Id || port.Sae.At)return "connection task";
        if(port.Link.Up && (port.Link.Lost || !port.Station->port_open))return "link not ready";
        if(port.Link.Query.Deadline)return "SA Query";
        if(port.ResumeAt)return "channel change";
        for(const auto &key:port.KeyRequests)if(key.Request)return "keys";
    }
    if(!AicOwnerStopped(w) || w->Owner.Start.Id || w->Owner.Stop.Id || !AicLinkIdle(&w->Port[1]))return "group";
    if(!AicDirectIdle(w) || w->Direct.Mode.Id)return "Wi-Fi Direct";
    KeAcquireSpinLock(&w->Lock,&irql);
    const BOOLEAN adapter=w->Port->Adapter!=nullptr;
    KeReleaseSpinLock(&w->Lock,irql);
    return adapter?nullptr:"no adapter";
}
static BOOLEAN DisplayOff(AIC_WIFI *w) { return InterlockedCompareExchange(&w->Standby.DisplayOff,0,0)!=0; }
static PCSTR Busy(AIC_WIFI *w)
{
    return !w->Standby.Able?"firmware not ready to wake":!DisplayOff(w)?"display on":Working(w);
}
// What ends by itself in a moment.
static PCSTR Unsettled(AIC_WIFI *w)
{
    if(w->Standby.Step!=AIC_STANDBY::Idle || w->CommandReply || w->Share.busy)return "command";
    if(AicDirectStay(w))return "on another channel";
    return AicDataFlying(&w->Data)?"frames":nullptr;
}
BOOLEAN AicStandbyWanted(AIC_WIFI *w)
{
    return w->Phase==AicSuspended || (w->Standby.Able && DisplayOff(w));
}

/* ---- questions to the firmware ---- */

static VOID EndOrder(AIC_WIFI *w,NTSTATUS status)
{
    w->Standby.Status=status;
    w->Standby.Done=TRUE;
}
static VOID End(AIC_WIFI *w,NTSTATUS status)
{
    AIC_STANDBY &s=w->Standby;
    s.Step=AIC_STANDBY::Idle;
    s.StepBy=0;
    if(w->Active==AicOrderArm || w->Active==AicOrderSuspend) {
        // Not again and again: every failure of Suspend costs the link.
        if(!NT_SUCCESS(status))s.Barred=TRUE;
        if(w->Active==AicOrderArm)EndOrder(w,status);
    } else {
        s.Able=s.Ready && !s.Barred && NT_SUCCESS(status);
        AicTraceStandby("firmware asked",status,s.Able,s.Mode);
    }
    if(s.Barred)s.Able=FALSE;
}
static VOID Ask(AIC_WIFI *w,AIC_STANDBY::STEP step,USHORT id,USHORT confirm,const VOID *payload,size_t length)
{
    AIC_STANDBY &s=w->Standby;
    s.Step=step;
    s.Confirm=confirm;
    s.StepBy=AicMilliseconds()+AIC_ANSWER_MS;
    if(!aic_share_send(&w->Share,AicClientStandby,id,confirm,(const uint8_t *)payload,length))End(w,STATUS_DEVICE_NOT_CONNECTED);
}
static VOID AskMagic(AIC_WIFI *w)
{
    UCHAR message[AIC_WAKE_MAGIC_SIZE];
    const size_t length=aic_put_wake_magic(message,sizeof(message));
    AicTraceStandby("wake message",STATUS_SUCCESS,(ULONG)length,w->Active==AicOrderArm);
    Ask(w,AIC_STANDBY::Magic,AIC_MM_SET_VENDOR_HWCONFIG_REQ,AIC_MM_SET_VENDOR_HWCONFIG_CFM,message,length);
}
// The firmware answers ARP for the address, or for none any more.
static VOID AskArp(AIC_WIFI *w,const UCHAR *address)
{
    UCHAR message[AIC_ARP_ANSWER_SIZE];
    const size_t length=aic_put_arp_answer(message,sizeof(message),w->Port->Station->identity.vif,address);
    AicTraceStandby(address?"answer ARP":"answer ARP no longer",STATUS_SUCCESS,w->Port->Station->identity.vif,0);
    w->Standby.Answering=address!=nullptr;
    Ask(w,address?AIC_STANDBY::Answer:AIC_STANDBY::Silence,AIC_MM_SET_ARPOFFLOAD_REQ,AIC_MM_SET_ARPOFFLOAD_CFM,message,length);
}
// The second part of Arm. Without a link nobody asks, and the firmware has no interface to
// answer from.
static BOOLEAN ArmArp(AIC_WIFI *w)
{
    static const UCHAR none[4]={};
    AIC_STANDBY &s=w->Standby;
    const BOOLEAN answer=w->Port->Link.Up && memcmp(s.Host,none,sizeof(none));
    if(!answer && !s.Answering)return FALSE;
    AskArp(w,answer?s.Host:nullptr);
    return TRUE;
}
// The last part of Arm, and undone when the device is back.
static VOID AskFilter(AIC_WIFI *w,BOOLEAN filtered)
{
    UCHAR message[AIC_RECEIVE_FILTER_SIZE];
    const size_t length=aic_put_receive_filter(message,sizeof(message),!filtered);
    AicTraceStandby(filtered?"no multicast":"multicast again",STATUS_SUCCESS,0,0);
    w->Standby.Filtered=filtered;
    Ask(w,AIC_STANDBY::Filter,AIC_MM_SET_FILTER_REQ,AIC_MM_SET_FILTER_CFM,message,length);
}
static VOID AskWord(AIC_WIFI *w,AIC_STANDBY::STEP step,ULONG address)
{
    w->Standby.Address=address;
    Ask(w,step,AIC_DBG_MEM_READ_REQ,AIC_DBG_MEM_READ_CFM,&address,sizeof(address));
}
VOID AicStandbyBegin(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    s.Able=s.Answering=s.Filtered=FALSE;
    s.Step=AIC_STANDBY::Idle;
    s.StepBy=0;
    if(!s.Probe && !s.Ready)return;
    if(w->Sdio || w->Chip.Id->chip!=AIC_CHIP_D80) {
        // The number of the message means something else to the D80X2.
        AicTraceStandby("chip cannot be asked",STATUS_NOT_SUPPORTED,w->Chip.Id->chip,0);
        return;
    }
    AskMagic(w);
}
VOID AicStandbyReply(AIC_WIFI *w,const AIC_MESSAGE *m)
{
    AIC_STANDBY &s=w->Standby;
    const auto step=s.Step;
    ULONG word[2]={}; // address, value
    s.Step=AIC_STANDBY::Idle;
    s.StepBy=0;
    switch(step) {
    case AIC_STANDBY::Idle: return;
    case AIC_STANDBY::Magic: {
        // The firmware of the D80 confirms it with an empty message, and the vendor's
        // driver does not look into it either: no proof that the firmware knows the request.
        uint32_t which=0;
        const BOOLEAN whole=!m->Length || aic_get_hwconfig(m->Payload,m->Length,&which)!=0;
        AicTraceStandby("wake message answered",whole?STATUS_SUCCESS:STATUS_DEVICE_DATA_ERROR,which,m->Length);
        if(w->Active==AicOrderArm) {
            if(!ArmArp(w))AskFilter(w,TRUE);
        } else if(s.Probe>1 || (s.Ready && !(s.Mode&AIC_WAKE_UNCHECKED)))
            AskWord(w,AIC_STANDBY::Pointer,AIC_CONFIG_POINTER);
        else End(w,STATUS_SUCCESS);
        return;
    }
    case AIC_STANDBY::Answer:
    case AIC_STANDBY::Silence:
        // One byte, a status; the vendor's driver does not look at it.
        AicTraceStandby("ARP message answered",STATUS_SUCCESS,m->Length?m->Payload[0]:0,m->Length);
        if(w->Active==AicOrderArm)AskFilter(w,TRUE);
        return;
    case AIC_STANDBY::Filter:
        AicTraceStandby("filter message answered",STATUS_SUCCESS,s.Filtered,m->Length);
        if(w->Active==AicOrderArm)End(w,STATUS_SUCCESS);
        return;
    default: break;
    }
    if(m->Length>=sizeof(word))RtlCopyMemory(word,m->Payload,sizeof(word));
    const BOOLEAN whole=m->Length>=sizeof(word) && word[0]==s.Address;
    AicTraceStandby("word of the firmware",whole?STATUS_SUCCESS:STATUS_DEVICE_DATA_ERROR,word[1],s.Address);
    if(!whole)End(w,STATUS_DEVICE_DATA_ERROR);
    else if(step==AIC_STANDBY::Pointer) {
        // Memory of the chip, not a register.
        if(!word[1] || word[1]&3 || word[1]>=0x40000000)End(w,STATUS_NOT_FOUND);
        else {
            s.Config=word[1];
            AskWord(w,AIC_STANDBY::Known,s.Config+AIC_CONFIG_RECEIVE);
        }
    } else if(step==AIC_STANDBY::Known) {
        if(word[1]!=AIC_RECEIVE_SETTING)End(w,STATUS_NOT_FOUND);
        else AskWord(w,AIC_STANDBY::Setting,s.Config+AIC_CONFIG_SUSPEND);
    } else End(w,word[1]==AIC_KEEP_WORKING?STATUS_SUCCESS:STATUS_NOT_SUPPORTED);
}
// Without an answer the others would wait forever behind it.
static VOID NoAnswer(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    AicTraceStandby("no answer",STATUS_IO_TIMEOUT,s.Confirm,s.Step);
    aic_share_forget(&w->Share,AicClientStandby);
    if(w->Share.busy && w->Share.client==AicClientStandby) {
        w->CommandReply=0;
        aic_share_receive(&w->Share,s.Confirm);
        if(w->Share.lost)aic_sta_on_bus_error(w->Port->Station);
    }
    End(w,STATUS_IO_TIMEOUT);
}

/* ---- down and up ---- */

static VOID PauseData(AIC_WIFI *w,BOOLEAN paused)
{
    if(w->Standby.Paused==paused || (paused && !w->Port->Link.Up))return;
    w->Standby.Paused=paused;
    AicDataPause(&w->Port->Path,paused);
}
VOID AicStandbyOrder(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    s.Done=FALSE;
    s.OrderBy=AicMilliseconds()+AIC_SETTLE_MS;
    if(w->Active==AicOrderArm) {
        PCSTR reason=Busy(w);
        if(!reason && s.Step!=AIC_STANDBY::Idle)reason="command";
        if(!reason) {
            AskMagic(w);
            return;
        }
        AicTraceStandby(reason,STATUS_DEVICE_BUSY,w->Phase,0);
        EndOrder(w,STATUS_DEVICE_BUSY);
    } else if(w->Phase!=AicUp) {
        EndOrder(w,STATUS_INVALID_DEVICE_STATE);
    } else {
        PauseData(w,TRUE);
        // No questions about the link from now on.
        for(auto &port:w->Port)if(port.WatchAt)port.WatchAt=max(port.WatchAt,s.OrderBy+AIC_POLL_MS);
    }
}
static VOID Suspend(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    PCSTR reason=Working(w);
    if(!reason)reason=Unsettled(w);
    if(s.Barred || (reason && AicMilliseconds()>=s.OrderBy)) {
        AicTraceStandby(reason?reason:"no answer",STATUS_DEVICE_BUSY,w->Phase,0);
        PauseData(w,FALSE);
        EndOrder(w,STATUS_DEVICE_BUSY);
        return;
    }
    if(reason)return;
    AicSessionPause(&w->Session);
    s.Since=AicMilliseconds();
    AicTraceStandby("suspended",STATUS_SUCCESS,w->Port->Link.Up,w->Session.Queued);
    EndOrder(w,STATUS_SUCCESS);
}
VOID AicStandbyWatch(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    if(s.StepBy && AicMilliseconds()>=s.StepBy)NoAnswer(w);
    if(w->Active==AicOrderSuspend && !s.Done)Suspend(w);
    if((s.Answering || s.Filtered) && InterlockedCompareExchange(&s.Disarmed,0,0) && w->Phase==AicUp &&
        s.Step==AIC_STANDBY::Idle && w->Active!=AicOrderArm && w->Active!=AicOrderSuspend) {
        if(s.Filtered)AskFilter(w,FALSE);
        else AskArp(w,nullptr); // the address may change from now on
    }
}
ULONGLONG AicStandbyDue(const AIC_WIFI *w)
{
    if(w->Active==AicOrderSuspend)return AicMilliseconds()+AIC_POLL_MS;
    return w->Standby.StepBy;
}
BOOLEAN AicStandbyResume(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    AicDataAwoke(&w->Data,AIC_WOKEN_FRAMES,w->Port->Identity.mac);
    InterlockedExchange(&w->Session.Awoke,AIC_WOKEN_FRAMES);
    const NTSTATUS status=AicSessionStart(&w->Session);
    AicTraceStandby("resumed",status,(ULONG)(AicMilliseconds()-s.Since),w->Port->Link.Up);
    if(!NT_SUCCESS(status)) {
        AicLost(w,"resume");
        aic_sta_on_bus_error(w->Port->Station);
        w->Port->StationFailed=TRUE;
        return FALSE;
    }
    s.Back=TRUE;
    PauseData(w,FALSE);
    // Whether the firmware is still there, and what has become of the link.
    for(auto &port:w->Port)if(port.WatchAt)port.WatchAt=port.LookAt=AicMilliseconds();
    return TRUE;
}
// The end of the D0 entry, not the engine thread: the framework takes the reason only until
// that has returned, and stops the system (0x19E) for one that comes later. The frame that
// has woken the device is the first that the chip sends, within a few milliseconds.
VOID AicStandbyReport(AIC_WIFI *w)
{
    LARGE_INTEGER limit;
    limit.QuadPart=-10000LL*AIC_REASON_MS;
    if(!w->Standby.Back)return;
    w->Standby.Back=FALSE;
    if(KeWaitForSingleObject(&w->Data.Magic,Executive,KernelMode,FALSE,&limit)==STATUS_SUCCESS)
        AicAdapterMagic(w->Port);
}
VOID AicStandbyLost(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    s.Step=AIC_STANDBY::Idle;
    s.StepBy=0;
    s.Able=s.Paused=s.Answering=s.Filtered=FALSE;
    if(w->Active==AicOrderArm || w->Active==AicOrderSuspend)EndOrder(w,STATUS_DEVICE_HARDWARE_ERROR);
}
VOID AicStandbyHold(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    KIRQL irql;
    if(!s.Ready || w->Quitting)return;
    PCSTR reason=Busy(w);
    KeAcquireSpinLock(&w->Lock,&irql);
    if(!reason && w->RequestCount)reason="request of the system";
    KeReleaseSpinLock(&w->Lock,irql);
    const BOOLEAN hold=reason!=nullptr;
    if(hold==s.Held || !AicHoldAwake(w,hold))return;
    s.Held=hold;
    AicTraceStandby(hold?reason:"may leave D0",STATUS_SUCCESS,hold,w->Phase);
}

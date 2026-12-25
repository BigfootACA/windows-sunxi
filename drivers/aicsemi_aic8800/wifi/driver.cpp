/* SPDX-License-Identifier: GPL-2.0-or-later */
// PnP and power callbacks, and the ETW provider. The entry is in entry.c.
#include "wifi.h"
#include "../entry.h"
#include <TraceLoggingProvider.h>

TRACELOGGING_DEFINE_PROVIDER(AicTrace,"Aic8800Wifi",
    // {5d0c7a4e-3b52-4f1c-9e0a-8800d80c1a01}
    (0x5d0c7a4e,0x3b52,0x4f1c,0x9e,0x0a,0x88,0x00,0xd8,0x0c,0x1a,0x01));

/* ---- ETW ---- */

VOID AicTraceStep(PCSTR step,NTSTATUS status,ULONG value)
{
    TraceLoggingWrite(AicTrace,"Step",TraceLoggingString(step,"step"),
        TraceLoggingNTStatus(status,"status"),TraceLoggingUInt32(value,"value"));
}
VOID AicTraceState(PCSTR from,PCSTR to)
{
    TraceLoggingWrite(AicTrace,"State",TraceLoggingString(from,"from"),TraceLoggingString(to,"to"));
}
VOID AicTraceMessage(PCSTR direction,USHORT id,ULONG length,NTSTATUS status,const UCHAR *head,ULONG headLength)
{
    TraceLoggingWrite(AicTrace,"Message",TraceLoggingString(direction,"direction"),
        TraceLoggingUInt16(id,"id"),TraceLoggingUInt32(length,"length"),
        TraceLoggingNTStatus(status,"status"),
        TraceLoggingBinary(head,(USHORT)headLength,"head"));
}
VOID AicTraceCommand(PCSTR stage,USHORT id,USHORT port,UINT32 transaction,NTSTATUS status,ULONG length)
{
    TraceLoggingWrite(AicTrace,"Wdi",TraceLoggingString(stage,"stage"),TraceLoggingUInt16(id,"id"),
        TraceLoggingHexUInt16(port,"port"),TraceLoggingUInt32(transaction,"transaction"),
        TraceLoggingNTStatus(status,"status"),TraceLoggingUInt32(length,"length"));
}
VOID AicTraceIndication(USHORT id,USHORT port,UINT32 transaction,NTSTATUS status,ULONG length)
{
    TraceLoggingWrite(AicTrace,"Indication",TraceLoggingUInt16(id,"id"),
        TraceLoggingHexUInt16(port,"port"),TraceLoggingUInt32(transaction,"transaction"),
        TraceLoggingNTStatus(status,"status"),TraceLoggingUInt32(length,"length"));
}
VOID AicTraceStation(int level,PCSTR text,ULONG a,ULONG b)
{
    TraceLoggingWrite(AicTrace,"Station",TraceLoggingInt32(level,"level"),
        TraceLoggingString(text,"text"),TraceLoggingUInt32(a,"a"),TraceLoggingUInt32(b,"b"));
}
VOID AicTraceScan(PCSTR stage,ULONG number,ULONG channels,ULONG ssids,ULONG networks,
    ULONG milliseconds,NTSTATUS status)
{
    TraceLoggingWrite(AicTrace,"Scan",TraceLoggingString(stage,"stage"),
        TraceLoggingUInt32(number,"number"),TraceLoggingUInt32(channels,"channels"),
        TraceLoggingUInt32(ssids,"ssids"),TraceLoggingUInt32(networks,"networks"),
        TraceLoggingUInt32(milliseconds,"milliseconds"),TraceLoggingNTStatus(status,"status"));
}
VOID AicTraceFailure(PCSTR what,int reason,ULONG detail)
{
    TraceLoggingWrite(AicTrace,"Failure",TraceLoggingString(what,"what"),
        TraceLoggingInt32(reason,"reason"),TraceLoggingHexUInt32(detail,"detail"));
}
VOID AicTraceCounters(ULONG messages,ULONG dataFrames,ULONG malformed,ULONG dropped,ULONG unexpected)
{
    TraceLoggingWrite(AicTrace,"Counters",TraceLoggingUInt32(messages,"messages"),
        TraceLoggingUInt32(dataFrames,"dataFrames"),TraceLoggingUInt32(malformed,"malformed"),
        TraceLoggingUInt32(dropped,"dropped"),TraceLoggingUInt32(unexpected,"unexpected"));
}
VOID AicTraceSurvey(ULONG channels,ULONG frequency,LONG noise,ULONG busy)
{
    TraceLoggingWrite(AicTrace,"Survey",TraceLoggingUInt32(channels,"channels"),
        TraceLoggingUInt32(frequency,"busiest"),TraceLoggingInt32(noise,"noise"),
        TraceLoggingUInt32(busy,"busyPercent"));
}
VOID AicTraceConnect(PCSTR stage,ULONG number,ULONG candidate,int outcome,ULONG code,ULONG milliseconds)
{
    TraceLoggingWrite(AicTrace,"Connect",TraceLoggingString(stage,"stage"),
        TraceLoggingUInt32(number,"number"),TraceLoggingUInt32(candidate,"candidate"),
        TraceLoggingInt32(outcome,"outcome"),TraceLoggingUInt32(code,"code"),
        TraceLoggingUInt32(milliseconds,"milliseconds"));
}
VOID AicTraceSecurity(ULONG number,ULONG candidate,BOOLEAN sae,BOOLEAN mfp,BOOLEAN required,BOOLEAN h2e)
{
    TraceLoggingWrite(AicTrace,"Security",TraceLoggingUInt32(number,"number"),
        TraceLoggingUInt32(candidate,"candidate"),TraceLoggingBoolean(sae,"sae"),
        TraceLoggingBoolean(mfp,"protectedManagement"),TraceLoggingBoolean(required,"required"),
        TraceLoggingBoolean(h2e,"hashToElement"));
}
VOID AicTraceSae(PCSTR step,USHORT group,USHORT status,ULONG length)
{
    TraceLoggingWrite(AicTrace,"Sae",TraceLoggingString(step,"step"),TraceLoggingUInt16(group,"group"),
        TraceLoggingUInt16(status,"status"),TraceLoggingUInt32(length,"length"));
}
VOID AicTraceKey(PCSTR stage,BOOLEAN pairwise,UCHAR index,UINT64 lastPacket,NTSTATUS status)
{
    TraceLoggingWrite(AicTrace,"Key",TraceLoggingString(stage,"stage"),
        TraceLoggingBoolean(pairwise,"pairwise"),TraceLoggingUInt8(index,"index"),
        TraceLoggingUInt64(lastPacket,"lastPacket"),TraceLoggingNTStatus(status,"status"));
}
VOID AicTraceEapol(PCSTR direction,int message,ULONG length,BOOLEAN flag)
{
    TraceLoggingWrite(AicTrace,"Eapol",TraceLoggingString(direction,"direction"),
        TraceLoggingInt32(message,"message"),TraceLoggingUInt32(length,"length"),
        TraceLoggingBoolean(flag,"flag"));
}
VOID AicTraceModes(ULONG number,UCHAR mode,UCHAR width,unsigned beacon,unsigned request,unsigned response)
{
    TraceLoggingWrite(AicTrace,"Modes",TraceLoggingUInt32(number,"number"),
        TraceLoggingUInt8(mode,"mode"),TraceLoggingUInt8(width,"width"),
        TraceLoggingUInt32(beacon,"beaconHe"),TraceLoggingUInt32(request,"requestHe"),
        TraceLoggingUInt32(response,"responseHe"));
}
VOID AicTraceDirect(PCSTR what,NTSTATUS status,ULONG value,ULONG other)
{
    TraceLoggingWrite(AicTrace,"Direct",TraceLoggingString(what,"what"),
        TraceLoggingNTStatus(status,"status"),TraceLoggingUInt32(value,"value"),
        TraceLoggingUInt32(other,"other"));
}
VOID AicTraceStandby(PCSTR what,NTSTATUS status,ULONG value,ULONG other)
{
    TraceLoggingWrite(AicTrace,"Standby",TraceLoggingString(what,"what"),
        TraceLoggingNTStatus(status,"status"),TraceLoggingHexUInt32(value,"value"),
        TraceLoggingHexUInt32(other,"other"));
}
VOID AicTraceWoken(const AIC_WOKEN_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"WokenBy",TraceLoggingUInt32(v->Left,"left"),
        TraceLoggingHexUInt32(v->EtherType,"etherType"),TraceLoggingUInt32(v->Length,"length"),
        TraceLoggingBoolean(v->ToAll,"toAll"),TraceLoggingBoolean(v->Magic,"magic"));
}
VOID AicTraceStay(const aic_p2p_stay_report *r,ULONG probes,ULONG lost)
{
    TraceLoggingWrite(AicTrace,"DirectStay",TraceLoggingUInt8(r->event,"event"),
        TraceLoggingUInt8(r->purpose,"purpose"),TraceLoggingUInt8(r->there,"there"),
        TraceLoggingUInt8(r->implied,"implied"),TraceLoggingUInt8(r->status,"status"),
        TraceLoggingUInt8(r->context,"context"),TraceLoggingUInt8(r->vif,"vif"),
        TraceLoggingUInt16(r->frequency,"frequency"),TraceLoggingUInt32(r->asked_ms,"askedMs"),
        TraceLoggingUInt32(r->wait_ms,"waitMs"),TraceLoggingUInt32(r->on_ms,"onMs"),
        TraceLoggingUInt32(probes,"allProbes"),TraceLoggingUInt32(lost,"lost"),
        TraceLoggingUInt32(r->probes,"probes"),TraceLoggingUInt32(r->mute,"mute"),
        TraceLoggingUInt32(r->unsuited,"unsuited"),TraceLoggingUInt32(r->answers,"answers"),
        TraceLoggingUInt32(r->not_taken,"notTaken"),TraceLoggingUInt32(r->acknowledged,"acknowledged"),
        TraceLoggingUInt32(r->unacknowledged,"unacknowledged"),TraceLoggingUInt32(r->outside,"outside"));
}
VOID AicTraceSearch(const AIC_SEARCH_VALUES *v,NTSTATUS status)
{
    TraceLoggingWrite(AicTrace,"DirectSearch",TraceLoggingUInt32(v->Number,"number"),
        TraceLoggingBoolean(v->Find,"find"),TraceLoggingUInt32(v->Channels,"channels"),
        TraceLoggingUInt32(v->Milliseconds,"milliseconds"),TraceLoggingUInt32(v->Heard,"heard"),
        TraceLoggingUInt32(v->Direct,"direct"),TraceLoggingUInt32(v->Devices,"devices"),
        TraceLoggingUInt32(v->Networks,"networks"),TraceLoggingNTStatus(status,"status"));
}
VOID AicTraceFrame(PCSTR why,NTSTATUS status,const AIC_FRAME_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"DirectFrame",TraceLoggingString(why,"why"),
        TraceLoggingNTStatus(status,"status"),TraceLoggingUInt32(v->Type,"type"),
        TraceLoggingHexUInt32(v->Parts,"parts"),TraceLoggingUInt32(v->Length,"length"),
        TraceLoggingUInt32(v->Elements,"elements"),TraceLoggingUInt32(v->Before,"before"),
        TraceLoggingHexUInt32(v->Attributes,"attributes"),TraceLoggingUInt16(v->Frequency,"frequency"),
        TraceLoggingUInt8(v->DialogToken,"dialogToken"),TraceLoggingUInt8(v->Code,"code"));
}
VOID AicTraceKeyFrame(PCSTR what,const AIC_KEY_FRAME_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"EapolSend",TraceLoggingString(what,"what"),TraceLoggingUInt32(v->Path,"path"),
        TraceLoggingUInt32(v->Host,"host"),TraceLoggingNTStatus(v->Status,"status"),TraceLoggingHexUInt32(v->Raw,"raw"),
        TraceLoggingInt32(v->Message,"message"),TraceLoggingUInt32(v->Length,"length"),
        TraceLoggingUInt32(v->Queue,"queue"),TraceLoggingUInt32(v->Tid,"tid"),
        TraceLoggingUInt32(v->Interface,"interface"),TraceLoggingUInt32(v->Station,"station"),
        TraceLoggingHexUInt32(v->Flags,"flags"),TraceLoggingBoolean(v->PortOpen,"portOpen"),
        TraceLoggingUInt32(v->Outstanding,"outstanding"),TraceLoggingUInt32(v->Limit,"limit"),
        TraceLoggingBoolean(v->Stopped,"stopped"),TraceLoggingUInt32(v->Us,"us"));
}
VOID AicTraceKept(PCSTR what,const AIC_KEPT_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"SendKept",TraceLoggingString(what,"what"),TraceLoggingUInt32(v->Path,"path"),
        TraceLoggingInt32(v->Why,"why"),TraceLoggingHexUInt32(v->EtherType,"etherType"),
        TraceLoggingUInt32(v->Length,"length"),TraceLoggingBoolean(v->Linked,"linked"),
        TraceLoggingBoolean(v->ToAll,"toAll"),TraceLoggingUInt32(v->Clients,"clients"));
}
VOID AicTraceAction(const AIC_ACTION_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"ActionHeard",TraceLoggingUInt32(v->Frequency,"frequency"),
        TraceLoggingString(v->To,"to"),TraceLoggingInt32(v->Result,"result"),
        TraceLoggingUInt32(v->Category,"category"),TraceLoggingUInt32(v->Action,"action"),
        TraceLoggingInt32(v->Subtype,"subtype"),TraceLoggingUInt32(v->Token,"token"),
        TraceLoggingUInt32(v->Length,"length"),TraceLoggingInt32(v->Rssi,"rssi"),
        TraceLoggingBoolean(v->Retry,"retry"),TraceLoggingHexUInt32(v->Status,"status"),
        TraceLoggingHexUInt32(v->Flags,"flags"));
}
VOID AicTraceEntry(const AIC_ENTRY_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"GroupEntry",TraceLoggingUInt32(v->Queue,"queue"),
        TraceLoggingHexUInt32(v->EtherType,"etherType"),TraceLoggingUInt32(v->Length,"length"),
        TraceLoggingUInt32(v->Fragments,"fragments"),TraceLoggingInt32(v->Parsed,"parsed"),
        TraceLoggingBoolean(v->Ignored,"ignored"),TraceLoggingBoolean(v->Linked,"linked"),
        TraceLoggingBoolean(v->ToAll,"toAll"),TraceLoggingBoolean(v->Known,"known"),
        TraceLoggingBoolean(v->Dozing,"dozing"));
}
VOID AicTraceQueues(PCSTR when,ULONG advances,ULONG packets,ULONG skipped)
{
    TraceLoggingWrite(AicTrace,"GroupQueues",TraceLoggingString(when,"when"),
        TraceLoggingUInt32(advances,"advances"),TraceLoggingUInt32(packets,"packets"),
        TraceLoggingUInt32(skipped,"skipped"));
}
VOID AicTraceAir(PCSTR what,const UCHAR *frame,ULONG length)
{
    TraceLoggingWrite(AicTrace,"GroupFrame",TraceLoggingString(what,"what"),TraceLoggingUInt32(length,"length"),
        TraceLoggingBinary(frame,(USHORT)length,"frame"));
}
VOID AicTraceProbes(PCSTR when,ULONG heard,ULONG answered)
{
    TraceLoggingWrite(AicTrace,"GroupProbes",TraceLoggingString(when,"when"),
        TraceLoggingUInt32(heard,"heard"),TraceLoggingUInt32(answered,"answered"));
}
VOID AicTraceAbsence(const aic_noa_update *u)
{
    TraceLoggingWrite(AicTrace,"DirectAbsence",TraceLoggingUInt8(u->vif,"vif"),
        TraceLoggingUInt8(u->instance,"instance"),TraceLoggingUInt8(u->type,"type"),
        TraceLoggingUInt8(u->count,"count"),TraceLoggingUInt32(u->duration_us,"durationUs"),
        TraceLoggingUInt32(u->interval_us,"intervalUs"),TraceLoggingUInt32(u->start,"start"));
}
VOID AicTraceElements(PCSTR what,ULONG length,unsigned has)
{
    TraceLoggingWrite(AicTrace,"DirectElements",TraceLoggingString(what,"what"),
        TraceLoggingUInt32(length,"length"),TraceLoggingHexUInt32(has,"has"));
}
VOID AicTraceLink(const AIC_LINK_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"Link",TraceLoggingInt32(v->Rssi,"rssi"),
        TraceLoggingUInt32(v->TxRate,"txRate"),TraceLoggingUInt32(v->TxFailed,"txFailed"),
        TraceLoggingUInt32(v->AckFailed,"ackFailed"),TraceLoggingUInt32(v->AckSucceeded,"ackSucceeded"),
        TraceLoggingUInt32(v->ChannelTime,"channelTime"),TraceLoggingUInt32(v->ChannelBusy,"channelBusy"),
        TraceLoggingUInt32(v->RxRate,"rxRate"),TraceLoggingUInt8(v->TxFormat,"txFormat"),
        TraceLoggingUInt8(v->RxFormat,"rxFormat"),TraceLoggingUInt8(v->TxWidth,"txWidth"),
        TraceLoggingUInt8(v->RxWidth,"rxWidth"));
}
VOID AicTraceTraffic(const AIC_DATA_COUNTERS *c,const ULONG *reasons)
{
    TraceLoggingWrite(AicTrace,"Traffic",TraceLoggingUInt64(c->Sent,"sent"),
        TraceLoggingUInt64(c->SentBytes,"sentBytes"),TraceLoggingUInt64(c->Received,"received"),
        TraceLoggingUInt64(c->ReceivedBytes,"receivedBytes"),
        TraceLoggingUInt32(c->SendRefused,"sendRefused"),TraceLoggingInt32(c->LastRefusal,"lastRefusal"),
        TraceLoggingUInt32(c->SendFailed,"sendFailed"),TraceLoggingUInt32(c->Unlinked,"unlinked"),
        TraceLoggingUInt32(c->Overrun,"overrun"),TraceLoggingUInt32(c->Confirmed,"confirmed"),
        TraceLoggingUInt32(c->Unacknowledged,"unacknowledged"),
        TraceLoggingUInt32FixedArray((const UINT32 *)reasons,AIC_RX_REASONS,"receiveReasons"));
}
VOID AicTraceSend(ULONG path,const AIC_SEND_VALUES *v,ULONG succeeded,ULONG failed)
{
    TraceLoggingWrite(AicTrace,"Send",TraceLoggingUInt32(path,"path"),TraceLoggingUInt32(v->Us,"us"),
        TraceLoggingUInt32(v->Sent,"sent"),TraceLoggingUInt64(v->Bytes,"bytes"),
        TraceLoggingUInt32(succeeded,"ackSucceeded"),TraceLoggingUInt32(failed,"ackFailed"),
        TraceLoggingUInt32(v->PureAcks,"pureAcks"),TraceLoggingUInt32(v->AckSeen,"ackSeen"),
        TraceLoggingUInt32(v->AckDropped,"ackDropped"),TraceLoggingUInt32(v->AckTaken,"ackTaken"),
        TraceLoggingUInt32(v->FlowMost,"flowMost"),TraceLoggingUInt64(v->FlowSum,"flowSum"),
        TraceLoggingUInt32(v->FlowCount,"flowCount"),TraceLoggingUInt32(v->FlowStops,"flowStops"),
        TraceLoggingUInt32FixedArray((const UINT32 *)v->Completed,AIC_SEND_TIMES,"completed"),
        TraceLoggingUInt32(v->CompletedMostUs,"completedMostUs"),
        TraceLoggingUInt32(v->Advances,"advances"),TraceLoggingUInt32(v->AdvancePackets,"advancePackets"));
}
VOID AicTraceHeld(PCSTR when,ULONG now,ULONG most,ULONG dropped,ULONG back)
{
    TraceLoggingWrite(AicTrace,"GroupHeld",TraceLoggingString(when,"when"),TraceLoggingUInt32(now,"now"),
        TraceLoggingUInt32(most,"most"),TraceLoggingUInt32(dropped,"dropped"),TraceLoggingUInt32(back,"heldBack"));
}
VOID AicTraceClient(ULONG station,const AIC_LINK_VALUES *v)
{
    TraceLoggingWrite(AicTrace,"Client",TraceLoggingUInt32(station,"station"),TraceLoggingInt32(v->Rssi,"rssi"),
        TraceLoggingUInt32(v->TxRate,"txRate"),TraceLoggingUInt32(v->TxFailed,"txFailed"),
        TraceLoggingUInt32(v->AckFailed,"ackFailed"),TraceLoggingUInt32(v->AckSucceeded,"ackSucceeded"),
        TraceLoggingUInt32(v->ChannelTime,"channelTime"),TraceLoggingUInt32(v->ChannelBusy,"channelBusy"),
        TraceLoggingUInt8(v->TxFormat,"txFormat"),TraceLoggingUInt8(v->TxWidth,"txWidth"));
}
VOID AicTraceReceive(const aic_meter_values *v,const aic_rx_order *o)
{
    TraceLoggingWrite(AicTrace,"Receive",TraceLoggingUInt32(v->us,"us"),
        TraceLoggingUInt32(v->frames,"frames"),TraceLoggingUInt64(v->bytes,"bytes"),
        TraceLoggingUInt32FixedArray(v->format,AIC_METER_FORMATS,"format"),
        TraceLoggingUInt32FixedArray(v->width,AIC_METER_WIDTHS,"width"),
        TraceLoggingUInt32FixedArray(v->mcs,AIC_METER_MCS,"mcs"),
        TraceLoggingUInt32(v->short_guard,"shortGuard"),TraceLoggingUInt32(v->ldpc,"heLdpc"),
        TraceLoggingUInt32(v->two_streams,"twoStreams"),
        TraceLoggingUInt32(v->agreed,"underAgreement"),TraceLoggingUInt32(v->amsdu,"amsdu"),
        TraceLoggingUInt32(v->retried,"retried"),TraceLoggingUInt32(v->air_us,"airUs"),
        TraceLoggingUInt32(v->rows,"rows"),TraceLoggingUInt32(v->longest_row,"longestRow"),
        TraceLoggingUInt32(v->lost_in_rows,"lostInRows"),
        TraceLoggingUInt32FixedArray(v->size,AIC_METER_SIZES,"rowSize"),
        TraceLoggingUInt32(v->out_of_order,"outOfOrder"),TraceLoggingUInt32(v->holes,"holes"),
        TraceLoggingUInt32FixedArray(o->skipped,AIC_RX_CAUSES,"givenUp"),
        TraceLoggingUInt32FixedArray(o->late,AIC_RX_TIMES,"cameTooLate"),
        TraceLoggingUInt32(o->late_most,"cameTooLateMostMs"),
        TraceLoggingUInt32FixedArray(o->waited,AIC_RX_TIMES,"waited"),
        TraceLoggingUInt32(o->waited_most,"waitedMostMs"));
    TraceLoggingWrite(AicTrace,"ReceiveBus",TraceLoggingUInt32(v->us,"us"),
        TraceLoggingUInt32(v->transfers,"transfers"),
        TraceLoggingUInt32(v->largest_transfer,"largestTransfer"),
        TraceLoggingUInt32(v->longest_gap_us,"longestGapUs"),TraceLoggingUInt32(v->gaps,"gaps"),
        TraceLoggingUInt32(v->gap_us,"gapUs"),TraceLoggingUInt32(v->lag_average_us,"lagAverageUs"),
        TraceLoggingUInt32(v->lag_most_us,"lagMostUs"),TraceLoggingUInt32(v->samples,"samples"),
        TraceLoggingUInt32FixedArray(v->sample_row,AIC_METER_SAMPLES,"sampleRow"),
        TraceLoggingUInt32FixedArray(v->sample_sequence,AIC_METER_SAMPLES,"sampleSequence"),
        TraceLoggingUInt32FixedArray(v->sample_us,AIC_METER_SAMPLES,"sampleUs"));
}
VOID AicTraceRowChange(ULONG path,const aic_meter_change *c,const LONG moved[2])
{
    enum { FRAMES, BYTES, MISSING, FIRST, RETRIED, MCS, RATE, GAP, FLIGHT, COLUMNS };
    UINT32 v[COLUMNS][AIC_ROW_BEFORE];
    for(ULONG i=0;i<AIC_ROW_BEFORE;++i) {
        const aic_meter_row &r=c->row[i];
        v[FRAMES][i]=r.frames;
        v[BYTES][i]=r.bytes;
        v[MISSING][i]=r.missing;
        v[FIRST][i]=r.first_missing;
        v[RETRIED][i]=r.retried;
        v[MCS][i]=r.mcs;
        v[RATE][i]=r.rate;
        v[GAP][i]=r.gap;
        v[FLIGHT][i]=r.in_flight;
    }
    TraceLoggingWrite(AicTrace,"RowChange",TraceLoggingUInt32(path,"path"),
        TraceLoggingUInt32(c->number,"number"),TraceLoggingString(c->is_long?"long":"short","to"),
        TraceLoggingUInt32(c->chip,"chipUs"),TraceLoggingUInt32(c->us,"runUs"),
        TraceLoggingUInt32(c->frames,"runFrames"),TraceLoggingUInt32(c->missing,"runMissing"),
        TraceLoggingUInt32(c->bytes,"runBytes"),
        TraceLoggingInt32(moved[0],"sinceSwitchUs"),TraceLoggingInt32(moved[1],"sincePreSwitchUs"),
        TraceLoggingUInt32(c->before,"rowsBefore"),
        TraceLoggingUInt32FixedArray(v[FRAMES],AIC_ROW_BEFORE,"rowFrames"),
        TraceLoggingUInt32FixedArray(v[BYTES],AIC_ROW_BEFORE,"rowBytes"),
        TraceLoggingUInt32FixedArray(v[MISSING],AIC_ROW_BEFORE,"rowMissing"),
        TraceLoggingUInt32FixedArray(v[FIRST],AIC_ROW_BEFORE,"rowFirstMissing"),
        TraceLoggingUInt32FixedArray(v[RETRIED],AIC_ROW_BEFORE,"rowRetried"),
        TraceLoggingUInt32FixedArray(v[MCS],AIC_ROW_BEFORE,"rowMcs"),
        TraceLoggingUInt32FixedArray(v[RATE],AIC_ROW_BEFORE,"rowRate"),
        TraceLoggingUInt32FixedArray(v[GAP],AIC_ROW_BEFORE,"rowGapUs"),
        TraceLoggingUInt32FixedArray(v[FLIGHT],AIC_ROW_BEFORE,"rowSendsInFlight"));
}
VOID AicTraceAggregation(const AIC_DATA_COUNTERS *c,ULONG credits)
{
    TraceLoggingWrite(AicTrace,"Aggregation",TraceLoggingUInt64(c->Unicast,"unicast"),
        TraceLoggingUInt64(c->Agreed,"underAgreement"),TraceLoggingUInt64(c->Aggregated,"aggregated"),
        TraceLoggingUInt32(c->LongestRow,"longestRow"),TraceLoggingUInt32(credits,"creditUpdates"));
}
VOID AicTraceBus(PCSTR when,PCSTR verdict,USHORT command,ULONG age,const AIC_PIPE_HEALTH *m,const AIC_PIPE_HEALTH *d)
{
    TraceLoggingWrite(AicTrace,"Bus",TraceLoggingString(when,"when"),TraceLoggingString(verdict,"verdict"),
        TraceLoggingUInt16(command,"command"),TraceLoggingUInt32(age,"commandAge"),
        TraceLoggingUInt32(m->Receives,"messageReceives"),TraceLoggingUInt32(m->Received,"messages"),
        TraceLoggingUInt32(m->ReceivedAge,"messageAge"),TraceLoggingUInt32(m->Sends,"messageSends"),
        TraceLoggingUInt32(m->SendAge,"messageSendAge"),
        TraceLoggingUInt32(d->Receives,"dataReceives"),TraceLoggingUInt32(d->Received,"dataTransfers"),
        TraceLoggingUInt32(d->ReceivedAge,"dataAge"),TraceLoggingUInt32(d->Sends,"dataSends"),
        TraceLoggingUInt32(d->SendAge,"dataSendAge"));
}
VOID AicTraceRecovery(PCSTR stage,PCSTR cause,ULONG number,ULONG milliseconds,const AIC_RECEIVE_RESTART *r,NTSTATUS status)
{
    TraceLoggingWrite(AicTrace,"Recovery",TraceLoggingString(stage,"stage"),TraceLoggingString(cause,"cause"),
        TraceLoggingUInt32(number,"number"),TraceLoggingUInt32(milliseconds,"milliseconds"),
        TraceLoggingUInt32(r->Cancelled,"cancelled"),TraceLoggingUInt32(r->Bytes,"cancelledBytes"),
        TraceLoggingUInt32(r->Unreported,"unreported"),TraceLoggingUInt32(r->Completed,"completedLate"),
        TraceLoggingNTStatus(status,"status"));
}
VOID AicTraceChip(PCSTR name,const aic_device_id *id,BOOLEAN superSpeed,const AIC_USB_CHIP *chip,int split,UCHAR stations)
{
    TraceLoggingWrite(AicTrace,"Chip",TraceLoggingString(name,"name"),
        TraceLoggingHexUInt16(id->vendor,"vendor"),TraceLoggingHexUInt16(id->product,"product"),
        TraceLoggingUInt8(id->bus,"bus"),TraceLoggingBoolean(superSpeed,"superSpeed"),
        TraceLoggingHexUInt8(chip->Revision,"revision"),TraceLoggingBoolean(chip->HVariant,"hVariant"),
        TraceLoggingInt32(split,"split"),TraceLoggingUInt8(stations,"stationLimit"));
}
static VOID TracePipe(PCSTR name,WDFUSBPIPE pipe)
{
    WDF_USB_PIPE_INFORMATION info;
    WDF_USB_PIPE_INFORMATION_INIT(&info);
    if(pipe)WdfUsbTargetPipeGetInformation(pipe,&info);
    TraceLoggingWrite(AicTrace,"Pipe",TraceLoggingString(name,"name"),
        TraceLoggingHexUInt8(info.EndpointAddress,"endpoint"),
        TraceLoggingUInt32(info.MaximumPacketSize,"packet"));
}
static VOID TraceIdentity(const aic_sta_identity *i)
{
    TraceLoggingWrite(AicTrace,"Identity",TraceLoggingString(i->firmware,"firmware"),
        TraceLoggingHexUInt32(i->version.lmac,"lmac"),
        TraceLoggingHexUInt32(i->version.features,"features"),
        TraceLoggingHexUInt32(i->version.phy1,"phy1"),
        TraceLoggingUInt16(i->version.max_stations,"stations"),
        TraceLoggingUInt8(i->version.max_vifs,"interfaces"),
        TraceLoggingUInt8(i->has_5g,"has5GHz"),TraceLoggingUInt8(i->vif,"vif"));
}

/* ---- PnP and power ---- */

// A REG_DWORD under Device Parameters of the device, read when it starts.
static ULONG Setting(WDFDEVICE device,PCUNICODE_STRING name,ULONG standard)
{
    ULONG value=standard;
    WDFKEY key;
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        if(!NT_SUCCESS(WdfRegistryQueryULong(key,name,&value)))value=standard;
        WdfRegistryClose(key);
    }
    return value;
}

/* ---- what outlives a port cycle ---- */

/*
 * A volatile key: it outlives the device and this driver, but not the system. So the times
 * can be those of the uptime, which nobody sets, whatever the clock of the system does.
 */
DECLARE_CONST_UNICODE_STRING(cyclesKey,L"PortCycles");
DECLARE_CONST_UNICODE_STRING(cyclesName,L"Times");
DECLARE_CONST_UNICODE_STRING(dropsName,L"DropReply");
static NTSTATUS OpenCycles(AIC_WIFI *w,WDFKEY *key)
{
    WDFKEY device;
    NTSTATUS status=WdfDeviceOpenRegistryKey(w->Device,PLUGPLAY_REGKEY_DEVICE,KEY_CREATE_SUB_KEY,WDF_NO_OBJECT_ATTRIBUTES,&device);
    if(!NT_SUCCESS(status))return status;
    status=WdfRegistryCreateKey(device,&cyclesKey,KEY_READ|KEY_SET_VALUE,REG_OPTION_VOLATILE,nullptr,WDF_NO_OBJECT_ATTRIBUTES,key);
    WdfRegistryClose(device);
    return status;
}
VOID AicLoadCycles(AIC_WIFI *w,ULONGLONG at[AIC_CYCLES_KEPT])
{
    WDFKEY key;
    if(!NT_SUCCESS(OpenCycles(w,&key)))return;
    ULONGLONG kept[AIC_CYCLES_KEPT];
    ULONG length=0,type=0;
    if(NT_SUCCESS(WdfRegistryQueryValue(key,&cyclesName,sizeof(kept),kept,&length,&type)) &&
        type==REG_BINARY && length==sizeof(kept))RtlCopyMemory(at,kept,sizeof(kept));
    WdfRegistryClose(key);
}
NTSTATUS AicSaveCycles(AIC_WIFI *w,const ULONGLONG at[AIC_CYCLES_KEPT])
{
    WDFKEY key;
    NTSTATUS status=OpenCycles(w,&key);
    if(!NT_SUCCESS(status))return status;
    status=WdfRegistryAssignValue(key,&cyclesName,REG_BINARY,AIC_CYCLES_KEPT*sizeof(*at),const_cast<ULONGLONG *>(at));
    WdfRegistryClose(key);
    return status;
}
NTSTATUS AicSaveDrops(AIC_WIFI *w,ULONG count)
{
    WDFKEY key;
    NTSTATUS status=WdfDeviceOpenRegistryKey(w->Device,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,WDF_NO_OBJECT_ATTRIBUTES,&key);
    if(!NT_SUCCESS(status))return status;
    status=WdfRegistryAssignULong(key,&dropsName,count);
    WdfRegistryClose(key);
    return status;
}
ULONGLONG AicUptime() { return KeQueryInterruptTime(); }
// The whole device, so with Bluetooth. Not the synchronous call of the framework: that one
// has no time limit. The pipes have been stopped, and perhaps the target as well.
NTSTATUS AicCyclePort(AIC_WIFI *w)
{
    if(!w->Bus.Usb)return STATUS_DEVICE_NOT_READY;
    const WDFIOTARGET target=WdfUsbTargetDeviceGetIoTarget(w->Bus.Usb);
    WDFREQUEST request;
    NTSTATUS status=WdfRequestCreate(WDF_NO_OBJECT_ATTRIBUTES,target,&request);
    if(!NT_SUCCESS(status))return status;
    status=WdfUsbTargetDeviceFormatRequestForCyclePort(w->Bus.Usb,request);
    if(NT_SUCCESS(status)) {
        WDF_REQUEST_SEND_OPTIONS options;
        WDF_REQUEST_SEND_OPTIONS_INIT(&options,WDF_REQUEST_SEND_OPTION_SYNCHRONOUS|
            WDF_REQUEST_SEND_OPTION_TIMEOUT|WDF_REQUEST_SEND_OPTION_IGNORE_TARGET_STATE);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options,WDF_REL_TIMEOUT_IN_MS(5000));
        WdfRequestSend(request,target,&options);
        status=WdfRequestGetStatus(request);
    }
    WdfObjectDelete(request);
    return status;
}
// The rest of standby.cpp runs without Windows as well. TRUE: the reference is taken or
// given back. D0 may follow later; nobody waits for it here.
BOOLEAN AicHoldAwake(AIC_WIFI *w,BOOLEAN hold)
{
    if(hold)return NT_SUCCESS(WdfDeviceStopIdle(w->Device,FALSE));
    WdfDeviceResumeIdle(w->Device);
    return TRUE;
}
// WakeOnLan: 1 lets the device leave D0 in Modern Standby while its firmware keeps the link
// and wakes the system for a magic packet, or for any other frame but multicast, see
// standby.cpp. For experiments also 5: without a look whether the firmware has been loaded
// for it. 0, the default: none of it, and the link ends whenever the device leaves D0. The
// boot device (aic8800_usb_boot.inf) has a value of the same name, see WakeWanted in
// firmware.c: only with that one is the firmware loaded for this. And only with the package
// aic8800_bt_idle.inf does the Bluetooth function let the device be suspended.
// WakeProbe: 1 sends the wake-up message once when the station has started, and the log
// tells the answer (the events Standby). 2 also reads from the memory of the firmware how
// it was loaded. Neither changes any power state. 0, the default: no questions.
// DeafRecovery: 0 leaves a deaf receiver alone.
// PortCycle: 0 reports the device as failed when its firmware is gone, instead of a cycle of
// the USB port, which loads it again.
// DropReply, DropReplyAfter: for tests of that. So many times the driver ignores one reply of
// the firmware, once each time it starts, and counts down. After so many seconds, 60 by
// default; 0: during the start.
// OptionalPmf: 0 joins a network that only offers protected management frames
// without them.
// Wifi6: 1 also offers 802.11ax (HE). Off, because it has been slower than VHT.
// RadioLimits: for experiments; the sum of 1 no beamforming, 2 A-MSDUs of at
// most 3839 bytes, 4 at most 40 MHz.
// TcpAckMerge: up to so many TCP acknowledgements become one, 10 at most; 0: all
// are sent. TcpAckHoldUs: none of them waits longer, 20000 at most.
// Coexistence: 1 tells the firmware when it starts that Bluetooth is in use, as
// the drivers of the vendor do.
// HotspotPlainAp: 1 has the firmware run the hotspot as an ordinary AP and not as
// the owner of a Wi-Fi Direct group. For comparison; with WPA3 it always does.
// HotspotLinkState: 0 does not tell the system about the link to each client.
// HotspotPeerQueues: 1 gives each client of a group a transmit queue. For
// comparison.
// HotspotBandMove: 1 sends all clients away before a group moves between 2.4 and 5 GHz, so
// that they join again. One that has another network in range goes there instead, also one
// that would have followed. 0: they hear the new channel, and who does not follow is sent
// away later.
// HotspotOnLinkChannel: whether a group may use the channel on which the station is
// connected although we would only listen there otherwise; never one with radar.
// The radio then need not serve two channels in turn. 0: never. 1, the default: when the
// Country element of that network lists it, with the power it allows. Windows does not
// tell the country. 2, for tests only: in any case.
// Where the user has set a band for the hotspot, it stays there in any case.
// HotspotClearMs: how long a group is on the air at 2.4 GHz that only takes back what the
// start of another one there has done to Bluetooth, see Clearing in owner.cpp. 0, for tests:
// there is none, and a group without clients moves to 5 GHz instead of starting again.
// HotspotRoamMs: how long a group may stay on a channel that it only uses because of the station,
// while that has no link because it roams, see Waits in owner.cpp. No more than the 2000 of the
// default. 0, for comparison: it leaves at once and may have to move again.
// DirectListenMs: how long the device listens every 2 s for others while a group is in use,
// if the system asks for more. 0: not at all. 2000: as much as the system asks for.
// DirectSetupPairs: the pair of authentication and cipher that Windows wants to see before
// it runs Protected Setup with the owner of a Wi-Fi Direct group, see caps.cpp. A sum of
// what, 1 open with WEP, 2 with WEP40, 4 with WEP104, and where, 16 for the station,
// 32 for Wi-Fi Direct. The station's list is enough. Without effect unless WifiDirect is on.
// DirectSae: WPA3-Personal for a group that we own, which includes the hotspot. 1: it is named
// among what Wi-Fi Direct can do, and a group may ask for it. 0: neither, until it has been
// proven on a board.
// RoamTest: for tests of roaming without carrying anything about. After so many seconds on
// one access point, it is reported as very weak, in scans as well, so that the system goes
// to another one of the same network, and back later. 0: off.
// Security: 0 WPA2-Personal, 1 also with protected management frames, 2 and
// WPA3-Personal. With 2 the system turns the profiles of networks that offer
// both into WPA3, so it has to be asked for until it has been proven.
static VOID ReadSettings(AIC_WIFI *w)
{
    DECLARE_CONST_UNICODE_STRING(recovery,L"DeafRecovery");
    DECLARE_CONST_UNICODE_STRING(security,L"Security");
    DECLARE_CONST_UNICODE_STRING(cycle,L"PortCycle");
    DECLARE_CONST_UNICODE_STRING(dropAfter,L"DropReplyAfter");
    DECLARE_CONST_UNICODE_STRING(wifi6,L"Wifi6");
    DECLARE_CONST_UNICODE_STRING(optional,L"OptionalPmf");
    DECLARE_CONST_UNICODE_STRING(limits,L"RadioLimits");
    DECLARE_CONST_UNICODE_STRING(coexistence,L"Coexistence");
    DECLARE_CONST_UNICODE_STRING(plain,L"HotspotPlainAp");
    DECLARE_CONST_UNICODE_STRING(link,L"HotspotLinkState");
    DECLARE_CONST_UNICODE_STRING(queues,L"HotspotPeerQueues");
    DECLARE_CONST_UNICODE_STRING(channel,L"HotspotOnLinkChannel");
    DECLARE_CONST_UNICODE_STRING(pairs,L"DirectSetupPairs");
    DECLARE_CONST_UNICODE_STRING(sae,L"DirectSae");
    DECLARE_CONST_UNICODE_STRING(band,L"HotspotBandMove");
    DECLARE_CONST_UNICODE_STRING(clear,L"HotspotClearMs");
    DECLARE_CONST_UNICODE_STRING(alone,L"HotspotRoamMs");
    DECLARE_CONST_UNICODE_STRING(listen,L"DirectListenMs");
    DECLARE_CONST_UNICODE_STRING(roam,L"RoamTest");
    DECLARE_CONST_UNICODE_STRING(merge,L"TcpAckMerge");
    DECLARE_CONST_UNICODE_STRING(hold,L"TcpAckHoldUs");
    w->Recovery.Enabled=Setting(w->Device,&recovery,1)!=0;
    w->Cycle.Enabled=Setting(w->Device,&cycle,1)!=0;
    w->Cycle.Drops=Setting(w->Device,&dropsName,0);
    w->Cycle.DropAfter=min(Setting(w->Device,&dropAfter,60),86400u);
    w->Security=(AIC_SECURITY)min(Setting(w->Device,&security,AicSecurityPmf),(ULONG)AicSecurityWpa3);
    w->OptionalPmf=Setting(w->Device,&optional,1)!=0;
    w->RadioLimits=Setting(w->Device,&limits,0);
    w->Coexistence=Setting(w->Device,&coexistence,0)!=0;
    w->PlainHotspot=Setting(w->Device,&plain,0)!=0;
    w->GroupLinkState=Setting(w->Device,&link,1)!=0;
    w->PeerQueues=Setting(w->Device,&queues,0)!=0;
    w->GroupOnLink=Setting(w->Device,&channel,1);
    w->SetupPairs=Setting(w->Device,&pairs,AIC_PAIR_WEP|AIC_PAIR_STATION);
    w->DirectSae=Setting(w->Device,&sae,0)==1;
    w->GroupBandMove=Setting(w->Device,&band,0)==1;
    w->GroupClearMs=min(Setting(w->Device,&clear,300),2000u);
    w->GroupRoamMs=min(Setting(w->Device,&alone,2000),2000u);
    w->GroupListenMs=min(Setting(w->Device,&listen,100),2000u);
    w->RoamTest=min(Setting(w->Device,&roam,0),3600u);
    w->Modes=AIC_MODE_HT|AIC_MODE_VHT;
    if(Setting(w->Device,&wifi6,0))w->Modes|=AIC_MODE_HE;
    AicTraceStep("recovery from a deaf receiver",STATUS_SUCCESS,w->Recovery.Enabled);
    AicTraceStep("port cycle for lost firmware",STATUS_SUCCESS,w->Cycle.Enabled);
    AicTraceStep("replies to drop",STATUS_SUCCESS,w->Cycle.Drops);
    AicTraceStep("security",STATUS_SUCCESS,w->Security);
    AicTraceStep("optional PMF",STATUS_SUCCESS,w->OptionalPmf);
    AicTraceStep("802.11 modes",STATUS_SUCCESS,w->Modes);
    AicTraceStep("radio limits",STATUS_SUCCESS,w->RadioLimits);
    AicTraceStep("test of roaming, s",STATUS_SUCCESS,w->RoamTest);
    AicTraceStep("Bluetooth coexistence",STATUS_SUCCESS,w->Coexistence);
    AicTraceStep("hotspot as a plain AP",STATUS_SUCCESS,w->PlainHotspot);
    AicTraceStep("link state of clients",STATUS_SUCCESS,w->GroupLinkState);
    AicTraceStep("a queue for each client",STATUS_SUCCESS,w->PeerQueues);
    AicTraceStep("group on the channel of the link",STATUS_SUCCESS,w->GroupOnLink);
    AicTraceStep("pairs for the setup of Wi-Fi Direct",STATUS_SUCCESS,w->SetupPairs);
    AicTraceStep("WPA3 named for Wi-Fi Direct",STATUS_SUCCESS,w->DirectSae);
    AicTraceStep("clients sent away before another band",STATUS_SUCCESS,w->GroupBandMove);
    AicTraceStep("2.4 GHz for Bluetooth after a group, ms",STATUS_SUCCESS,w->GroupClearMs);
    AicTraceStep("a group waits for a roam, ms",STATUS_SUCCESS,w->GroupRoamMs);
    AicTraceStep("listening beside a group, ms of 2000",STATUS_SUCCESS,w->GroupListenMs);
    AicDataMergeAcks(&w->Port->Path,Setting(w->Device,&merge,0),Setting(w->Device,&hold,5000));
    AicTraceStep("TCP acknowledgements in one",STATUS_SUCCESS,w->Port->Path.Acks.every);
    AicTraceStep("longest wait of one, us",STATUS_SUCCESS,w->Port->Path.Acks.hold_us);
}
// GUID_CONSOLE_DISPLAY_STATE, without the need for INITGUID.
static const GUID displayState={0x6fe69556,0x704a,0x47a0,{0x8f,0x24,0xc2,0x8d,0x93,0x6f,0xda,0x47}};
static POWER_SETTING_CALLBACK DisplayChanged;
static NTSTATUS DisplayChanged(LPCGUID setting,PVOID value,ULONG length,PVOID context)
{
    UNREFERENCED_PARAMETER(setting);
    auto w=(AIC_WIFI *)context;
    if(length<sizeof(ULONG))return STATUS_INVALID_PARAMETER;
    // 0 off, 1 on, 2 dimmed.
    InterlockedExchange(&w->Standby.DisplayOff,*(const ULONG *)value==0);
    KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
    return STATUS_SUCCESS;
}
// Before the engine. Without success the device stays in D0, as without the setting.
static VOID PrepareStandby(AIC_WIFI *w)
{
    DECLARE_CONST_UNICODE_STRING(wake,L"WakeOnLan");
    DECLARE_CONST_UNICODE_STRING(probe,L"WakeProbe");
    AIC_STANDBY &s=w->Standby;
    RtlZeroMemory(&s,sizeof(s));
    s.Mode=Setting(w->Device,&wake,0);
    s.Probe=min(Setting(w->Device,&probe,0),2u);
    AicTraceStep("wake-on-WLAN",STATUS_SUCCESS,s.Mode);
    AicTraceStep("questions about wake-on-WLAN",STATUS_SUCCESS,s.Probe);
    if((!s.Mode && !s.Probe) || w->Sdio)return;
    WDF_USB_DEVICE_INFORMATION info;
    WDF_USB_DEVICE_INFORMATION_INIT(&info);
    NTSTATUS status=WdfUsbTargetDeviceRetrieveInformation(w->Bus.Usb,&info);
    // Other: the bit for remote wake-up, which the configuration descriptor has to offer.
    AicTraceStandby("traits of the USB device",status,NT_SUCCESS(status)?info.Traits:0,WDF_USB_DEVICE_TRAIT_REMOTE_WAKE_CAPABLE);
    if(!(s.Mode&AIC_WAKE_ON))return;
    if(NT_SUCCESS(status) && !(info.Traits&WDF_USB_DEVICE_TRAIT_REMOTE_WAKE_CAPABLE))status=STATUS_NOT_SUPPORTED;
    if(NT_SUCCESS(status))
        status=PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(w->Device),&displayState,DisplayChanged,w,&s.Display);
    if(NT_SUCCESS(status)) {
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
        WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle,IdleUsbSelectiveSuspend);
        idle.IdleTimeoutType=DriverManagedIdleTimeout;
        idle.IdleTimeout=5000; // ms
        idle.UserControlOfIdleSettings=IdleDoNotAllowUserControl;
        idle.Enabled=WdfTrue;
        status=WdfDeviceAssignS0IdleSettings(w->Device,&idle);
    }
    s.Ready=NT_SUCCESS(status);
    AicTraceStandby("idle settings",status,s.Ready,0);
}
// After the engine.
static VOID ReleaseStandby(AIC_WIFI *w)
{
    AIC_STANDBY &s=w->Standby;
    if(s.Display)PoUnregisterPowerSettingCallback(s.Display);
    s.Display=nullptr;
    if(s.Held)AicHoldAwake(w,FALSE);
    s.Held=s.Ready=FALSE;
}
// Undoes PrepareWifi, however far it came.
static VOID Release(AIC_WIFI *w)
{
    AicEngineOrder(w,AicOrderQuit);
    ReleaseStandby(w);
    AicSessionClose(&w->Session);
    AicCycleAtRelease(w);
    if(w->Sdio)AicSdioClose(w->Sdio);
    else AicUsbClose(&w->Bus);
    w->Sdio=nullptr;
    if(w->Port->Station) {
        // It has held keys.
        RtlSecureZeroMemory(w->Port->Station,sizeof(*w->Port->Station));
        ExFreePool(w->Port->Station);
        w->Port->Station=nullptr;
    }
    AicDirectFree(w);
}
static NTSTATUS OpenUsb(AIC_WIFI *w)
{
    NTSTATUS status=AicUsbOpen(w->Device,AIC_USB_WIFI,&w->Bus);
    AicTraceStep("open",status,0);
    if(NT_SUCCESS(status)) {
        TracePipe("data in",w->Bus.DataIn);
        TracePipe("data out",w->Bus.DataOut);
        TracePipe("message in",w->Bus.MessageIn);
        TracePipe("message out",w->Bus.MessageOut);
        // Loads the firmware of the chips that keep their product number.
        status=AicUsbPrepareChip(w->Device,&w->Bus,&w->Chip);
        AicTraceStep("chip",status,w->Bus.Product);
    }
    return status;
}
// Never tried on hardware. The firmware is loaded with every start.
static NTSTATUS OpenCard(AIC_WIFI *w,const aic_device_id *id)
{
    RtlZeroMemory(&w->Chip,sizeof(w->Chip));
    w->Chip.Id=id;
    const NTSTATUS status=AicSdioOpen(w->Device,id,&w->Sdio);
    AicTraceStep("open SDIO",status,id->product);
    return status;
}
/*
 * WiFiCx wants the capabilities before the device enters D0 for the first
 * time, and they depend on what the firmware says. The firmware is therefore
 * started here, and D0 entry finds it running.
 */
static EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareWifi;
static NTSTATUS PrepareWifi(WDFDEVICE device,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    UNREFERENCED_PARAMETER(translated);
    auto w=WifiContext(device);
    const aic_device_id *card;
    NTSTATUS status=NT_SUCCESS(AicSdioFind(device,&card))?OpenCard(w,card):OpenUsb(w);
    if(NT_SUCCESS(status)) {
        status=AicOpenSession(w);
        AicTraceStep("session",status,0);
    }
    ReadSettings(w);
    if(NT_SUCCESS(status))status=AicDirectCreate(w);
    if(NT_SUCCESS(status))PrepareStandby(w);
    if(NT_SUCCESS(status))status=AicEngineCreate(w);
    if(NT_SUCCESS(status))status=AicEngineOrder(w,AicOrderStart);
    if(NT_SUCCESS(status)) {
        TraceIdentity(&w->Port->Identity);
        status=AicReportCapabilities(w);
    }
    AicTraceStep("prepare",status,0);
    if(!NT_SUCCESS(status))Release(w);
    return status;
}
static EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseWifi;
static NTSTATUS ReleaseWifi(WDFDEVICE device,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    Release(WifiContext(device));
    AicTraceStep("release",STATUS_SUCCESS,0);
    return STATUS_SUCCESS;
}
static EVT_WDF_DEVICE_SURPRISE_REMOVAL SurpriseWifi;
static VOID SurpriseWifi(WDFDEVICE device)
{
    auto w=WifiContext(device);
    InterlockedExchange(&w->Cycle.Gone,TRUE);
    // A USB stream finds out by itself.
    if(w->Sdio)AicSdioGone(w->Sdio);
}
static EVT_WDF_DEVICE_D0_ENTRY EnterWifi;
static NTSTATUS EnterWifi(WDFDEVICE device,WDF_POWER_DEVICE_STATE previous)
{
    auto w=WifiContext(device);
    const NTSTATUS status=AicEngineOrder(w,AicOrderStart);
    if(NT_SUCCESS(status))AicStandbyReport(w);
    AicTraceStep("D0 entry",status,previous);
    return status;
}
static EVT_WDF_DEVICE_D0_EXIT LeaveWifi;
static NTSTATUS LeaveWifi(WDFDEVICE device,WDF_POWER_DEVICE_STATE next)
{
    auto w=WifiContext(device);
    // Armed: the framework has found the device idle. Everything else, as the system going
    // to sleep or the end of the device, stops the station.
    const BOOLEAN keep=w->Standby.Armed && next<WdfPowerDeviceD3Final;
    w->Standby.Armed=FALSE;
    const BOOLEAN kept=keep && NT_SUCCESS(AicEngineOrder(w,AicOrderSuspend));
    if(!kept)AicEngineOrder(w,AicOrderStop);
    AicTraceStep(kept?"D0 exit, firmware stays":"D0 exit",STATUS_SUCCESS,next);
    return STATUS_SUCCESS;
}
// The next three only come with the idle settings of PrepareStandby.
// The IPv4 address the system wants to be answered for; AicCreateAdapter offers one.
static VOID FindHost(WDFDEVICE device,UCHAR host[4])
{
    RtlZeroMemory(host,4);
    NET_POWER_OFFLOAD_LIST list;
    NET_POWER_OFFLOAD_LIST_INIT(&list);
    NetDeviceGetPowerOffloadList(device,&list);
    for(SIZE_T i=0;i<NetPowerOffloadListGetCount(&list);++i) {
        const NETPOWEROFFLOAD offload=NetPowerOffloadListGetElement(&list,i);
        if(NetPowerOffloadGetType(offload)!=NetPowerOffloadTypeArp)continue;
        NET_POWER_OFFLOAD_ARP_PARAMETERS arp;
        NET_POWER_OFFLOAD_ARP_PARAMETERS_INIT(&arp);
        NetPowerOffloadGetArpParameters(offload,&arp);
        RtlCopyMemory(host,&arp.HostIPv4Address,4);
        return;
    }
}
static EVT_WDF_DEVICE_ARM_WAKE_FROM_S0 ArmWifi;
static NTSTATUS ArmWifi(WDFDEVICE device)
{
    auto w=WifiContext(device);
    InterlockedExchange(&w->Standby.Disarmed,FALSE);
    FindHost(device,w->Standby.Host);
    const NTSTATUS status=AicEngineOrder(w,AicOrderArm);
    w->Standby.Armed=NT_SUCCESS(status);
    AicTraceStandby("armed",status,0,0);
    if(!NT_SUCCESS(status)) {
        // What had been asked of the firmware before it failed.
        InterlockedExchange(&w->Standby.Disarmed,TRUE);
        KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
    }
    return status;
}
static EVT_WDF_DEVICE_DISARM_WAKE_FROM_S0 DisarmWifi;
static VOID DisarmWifi(WDFDEVICE device)
{
    // The firmware keeps the pattern: the vendor's driver leaves it there all the time.
    auto w=WifiContext(device);
    w->Standby.Armed=FALSE;
    AicTraceStandby("disarmed",STATUS_SUCCESS,0,0);
    InterlockedExchange(&w->Standby.Disarmed,TRUE);
    KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
}
static EVT_WDF_DEVICE_WAKE_FROM_S0_TRIGGERED WokenWifi;
static VOID WokenWifi(WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(device);
    // The firmware does not say why; the first messages and frames after the resume tell.
    // Only for a magic packet the system is given a reason, see AicAdapterMagic.
    AicTraceStandby("woken by the device",STATUS_SUCCESS,0,0);
}
// Only asked with WakeOnLan, see AicCreateAdapter. No other packet than the magic one wakes the
// system, and it is told so for each pattern.
static EVT_NET_DEVICE_PREVIEW_WAKE_SOURCE PreviewPattern;
static NTSTATUS PreviewPattern(WDFDEVICE device,NETWAKESOURCE source)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(source);
    AicTraceStandby("pattern refused",STATUS_NDIS_PM_WOL_PATTERN_LIST_FULL,0,0);
    return STATUS_NDIS_PM_WOL_PATTERN_LIST_FULL;
}
NTSTATUS AicWifiAdd(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    NTSTATUS status=NetDeviceInitConfig(init);
    if(NT_SUCCESS(status))status=WifiDeviceInitConfig(init);
    if(!NT_SUCCESS(status))return status;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware=PrepareWifi;
    pnp.EvtDeviceReleaseHardware=ReleaseWifi;
    pnp.EvtDeviceSurpriseRemoval=SurpriseWifi;
    pnp.EvtDeviceD0Entry=EnterWifi;
    pnp.EvtDeviceD0Exit=LeaveWifi;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_POWER_POLICY_EVENT_CALLBACKS power;
    WDF_POWER_POLICY_EVENT_CALLBACKS_INIT(&power);
    power.EvtDeviceArmWakeFromS0=ArmWifi;
    power.EvtDeviceDisarmWakeFromS0=DisarmWifi;
    power.EvtDeviceWakeFromS0Triggered=WokenWifi;
    WdfDeviceInitSetPowerPolicyEventCallbacks(init,&power);
    NET_DEVICE_POWER_POLICY_EVENT_CALLBACKS preview;
    NET_DEVICE_POWER_POLICY_EVENT_CALLBACKS_INIT(&preview);
    preview.EvtDevicePreviewBitmapPattern=PreviewPattern;
    NetDeviceInitSetPowerPolicyEventCallbacks(init,&preview);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,AIC_WIFI);
    WDFDEVICE device;
    status=WdfDeviceCreate(&init,&attributes,&device);
    if(!NT_SUCCESS(status))return status;
    // WiFiCx may call back from here on.
    auto w=WifiContext(device);
    w->Device=device;
    // WifiDirect: 1 also offers Wi-Fi Direct and the hotspot, 2 the same with
    // two roles at a time. The INF sets 1, together with the 5 it takes as
    // NumberOfNetworkInterfaces; without the value it is off. With 1, the hotspot and
    // groups as owner and as client have passed on a board (AIC8800D80, USB).
    // Read here, because the data path has to know.
    DECLARE_CONST_UNICODE_STRING(direct,L"WifiDirect");
    w->Direct.Roles=(UCHAR)min(Setting(device,&direct,0),2UL);
    w->Direct.Enabled=w->Direct.Roles!=0;
    AicAdapterInit(w);
    KeInitializeEvent(&w->Wake,SynchronizationEvent,FALSE);
    KeInitializeEvent(&w->OrderDone,NotificationEvent,FALSE);
    WIFI_DEVICE_CONFIG config;
    WIFI_DEVICE_CONFIG_INIT(&config,WDI_VERSION_LATEST,AicSendCommand,AicCreateAdapter,AicCreateDirect);
    status=WifiDeviceInitialize(device,&config);
    // Messages are built and read in the version of this system.
    if(NT_SUCCESS(status))w->Tlv.PeerVersion=WifiDeviceGetOsWdiVersion(device);
    AicTraceStep("device",status,w->Tlv.PeerVersion);
    return status;
}
VOID AicWifiEvents(BOOLEAN on)
{
    if(on)TraceLoggingRegister(AicTrace);
    else TraceLoggingUnregister(AicTrace);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * SAE, the authentication of WPA3-Personal.
 *
 * The firmware tunes to the access point, asks for the authentication and
 * waits for its result; then it associates. The frames are ours to send, and
 * the numbers in them come from the system:
 *
 *   system: commit parameters -> our commit -> the AP's commit -> system:
 *   confirm parameters -> our confirm -> the AP's confirm -> system: success
 *
 * The AP may want another commit (a token against flooding, another group),
 * and its confirm may overtake ours. Whoever does not answer in time ends the
 * attempt. A commit is repeated as it is, a confirm needs a new number and so
 * the system.
 *
 * Frames and commands take different pipes. The firmware associates as soon as
 * it hears of the success, and the AP refuses that before it has our confirm.
 * So the success is only passed on when the confirm has left.
 *
 * How the system wants to be asked, and that its answer does not carry the
 * transaction ID of the connect task, was taken from what the rtw89-win
 * project (BSD-3-Clause) has published. What is exchanged here is never
 * logged, only kinds, lengths and states.
 *
 * Engine thread only.
 */
#include "wifi.h"

enum {
    AIC_SAE_SENDS = 3,       // of one commit
    AIC_SAE_CONFIRMS = 3,
    AIC_SAE_ANSWER_MS = 1500, // an AP may take its time to calculate
    AIC_SAE_SYSTEM_MS = 3000,
    AIC_STATUS_REFUSED = 1    // for the firmware: any but 0
};

static VOID Wait(AIC_PORT *port,AIC_SAE::STAGE stage,ULONG milliseconds)
{
    port->Sae.Stage=stage;
    port->Sae.At=AicMilliseconds()+milliseconds;
}
VOID AicSaeEnd(AIC_PORT *port)
{
    AIC_SAE &s=port->Sae;
    s.Stage=AIC_SAE::Idle;
    s.At=0;
    s.Length=s.EarlyLength=0;
    RtlSecureZeroMemory(s.Frame,sizeof(s.Frame));
    RtlSecureZeroMemory(s.Early,sizeof(s.Early));
}
// Tells the firmware; the end of the attempt comes from there.
static VOID Finish(AIC_PORT *port,USHORT status)
{
    AicSaeEnd(port);
    const int result=aic_sta_external_auth_done(port->Station,status);
    if(result!=AIC_STA_OK)AicTraceFailure("SAE result",result,status);
}
static VOID Fail(AIC_PORT *port,WDI_ASSOC_STATUS reason,USHORT code,PCSTR why)
{
    AicTraceSae(why,0,code,0);
    port->Connect.SaeStatus=reason;
    port->Connect.SaeCode=code;
    Finish(port,AIC_STATUS_REFUSED);
}

/* ---- to the system ---- */

UINT8 *AicSaeMessage(AIC_WIFI *w,const UCHAR *peer,WDI_SAE_INDICATION_TYPE type,const UCHAR *frame,ULONG length,
    WDI_SAE_STATUS status,ULONG *size)
{
    WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS p;
    RtlCopyMemory(p.BssId.Address,peer,6);
    p.SAEIndicationType=type;
    if(length) {
        // The bodies start at the algorithm number. It is not documented which
        // of the two the system reads for a confirm.
        p.SAECommitFrame.SimpleAssign(const_cast<UCHAR *>(frame),length);
        p.Optional.SAECommitFrame_IsPresent=1;
        if(type==WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME) {
            p.SAEConfirmFrame.SimpleAssign(const_cast<UCHAR *>(frame),length);
            p.Optional.SAEConfirmFrame_IsPresent=1;
        }
    }
    if(status!=WDI_SAE_STATUS_SUCCESS) {
        p.SAEStatus=status;
        p.Optional.SAEStatus_IsPresent=1;
    }
    UINT8 *tlv=nullptr;
    *size=0;
    const NDIS_STATUS result=GenerateWdiIndicationSaeAuthParamsNeededFromIhv(&p,0,&w->Tlv,size,&tlv);
    if(result==NDIS_STATUS_SUCCESS)return tlv;
    AicTraceFailure("SAE indication",type,(ULONG)result);
    return nullptr;
}
static VOID Indicate(AIC_PORT *port,WDI_SAE_INDICATION_TYPE type,const UCHAR *frame,ULONG length,
    WDI_SAE_STATUS status=WDI_SAE_STATUS_SUCCESS)
{
    const AIC_CONNECT_TASK &c=port->Connect;
    ULONG size;
    UINT8 *tlv=AicSaeMessage(port->Wifi,c.Candidates[c.Current].Bssid,type,frame,length,status,&size);
    if(!tlv)return; // the patience with the system ends the attempt
    if(AicPortUp(port,c.Task.PortId))
        AicIndicate(port->Wifi,WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED,&c.Task,FALSE,NDIS_STATUS_SUCCESS,tlv,size);
    FreeGenerated(tlv);
}
VOID AicSaeAsked(AIC_PORT *port,const aic_external_auth *asked)
{
    UNREFERENCED_PARAMETER(asked); // the connect request names one AP
    AicSaeEnd(port);
    port->Sae.AnswerLength=0;
    port->Sae.Sends=port->Sae.Confirms=0;
    port->Sae.Stage=AIC_SAE::Asked;
}
VOID AicSettleSae(AIC_PORT *port)
{
    if(port->Sae.Stage!=AIC_SAE::Asked)return;
    AicTraceSae("commit wanted",0,0,0);
    Wait(port,AIC_SAE::WaitCommit,AIC_SAE_SYSTEM_MS);
    Indicate(port,WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED,nullptr,0);
}

/* ---- to and from the AP ---- */

static VOID Send(AIC_PORT *port,PCSTR what,AIC_SAE::STAGE stage)
{
    AIC_SAE &s=port->Sae;
    const BOOLEAN sent=AicDataSendManagement(&port->Path,port->Identity.vif,AIC_FRAME_AUTHENTICATION,
        s.Frame,s.Length);
    ++s.Sends;
    AicTraceSae(sent?what:"not sent",0,(USHORT)s.Sends,s.Length);
    Wait(port,stage,AIC_SAE_ANSWER_MS);
}
static VOID PeerConfirm(AIC_PORT *port)
{
    AIC_SAE &s=port->Sae;
    Wait(port,AIC_SAE::WaitResult,AIC_SAE_SYSTEM_MS);
    Indicate(port,WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME,s.Answer,s.AnswerLength);
}
static VOID KeepAnswer(AIC_SAE &s,const UCHAR *body,ULONG length)
{
    RtlCopyMemory(s.Answer,body,length);
    s.AnswerLength=length;
}
VOID AicSaeFrame(AIC_PORT *port,const AIC_MANAGEMENT *frame)
{
    AIC_SAE &s=port->Sae;
    uint16_t sequence,status;
    if(s.Stage==AIC_SAE::Idle || !aic_sae_get(frame->Body,frame->Length,&sequence,&status))return;
    AicTraceSae(sequence==AIC_SAE_COMMIT?"commit from the AP":"confirm from the AP",0,status,frame->Length);
    if(sequence==AIC_SAE_COMMIT) {
        if(s.Stage!=AIC_SAE::Committed)return; // a repetition
        KeepAnswer(s,frame->Body,frame->Length);
        // Any other status asks for another commit, or the system gives up.
        Wait(port,!status || status==AIC_STATUS_SAE_H2E?AIC_SAE::WaitConfirm:AIC_SAE::WaitCommit,AIC_SAE_SYSTEM_MS);
        Indicate(port,WDI_SAE_INDICATION_TYPE_COMMIT_FRAME,s.Answer,s.AnswerLength);
        return;
    }
    if(s.Stage!=AIC_SAE::Confirmed && s.Stage!=AIC_SAE::WaitConfirm)return;
    if(status) {
        // Usually a wrong password. Before our confirm it cannot be about it.
        if(s.Stage==AIC_SAE::Confirmed) {
            KeepAnswer(s,frame->Body,frame->Length);
            Fail(port,WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER,status,"refused by the AP");
        }
        return;
    }
    if(s.Stage==AIC_SAE::Confirmed) {
        KeepAnswer(s,frame->Body,frame->Length);
        PeerConfirm(port);
    } else {
        RtlCopyMemory(s.Early,frame->Body,frame->Length);
        s.EarlyLength=frame->Length;
    }
}

/* ---- from the system ---- */

template<class B> static const UCHAR *Bytes(const B &blob,BOOLEAN present,size_t *length)
{
    *length=present && blob.pElements?blob.ElementCount:0;
    return *length?blob.pElements:nullptr;
}
static aic_sae_commit ReadCommit(const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    const auto &from=p.SAECommitParams;
    aic_sae_commit commit={};
    commit.group=from.FiniteCyclicGroup;
    commit.h2e=p.SAERequestType==WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS || from.StatusCode==AIC_STATUS_SAE_H2E;
    commit.scalar=Bytes(from.Scalar,from.Optional.Scalar_IsPresent,&commit.scalar_length);
    commit.element=Bytes(from.Element,from.Optional.Element_IsPresent,&commit.element_length);
    commit.token=Bytes(from.AntiCloggingToken,from.Optional.AntiCloggingToken_IsPresent,&commit.token_length);
    commit.rejected=Bytes(from.RejectedGroups,from.Optional.RejectedGroups_IsPresent,&commit.rejected_length);
    return commit;
}
static size_t PutConfirm(const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p,UCHAR *out,size_t capacity)
{
    size_t length;
    const UCHAR *confirm=Bytes(p.SAEConfirmParams.Confirm,p.Optional.SAEConfirmParams_IsPresent,&length);
    return aic_sae_put_confirm(out,capacity,p.SAEConfirmParams.SendConfirm,confirm,length);
}
size_t AicSaeBody(const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p,UCHAR *out,size_t capacity)
{
    if(p.SAERequestType==WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS)return PutConfirm(p,out,capacity);
    if(!p.Optional.SAECommitParams_IsPresent)return 0;
    const aic_sae_commit commit=ReadCommit(p);
    const USHORT status=p.SAECommitParams.StatusCode;
    if(!status || status==AIC_STATUS_SAE_H2E)return aic_sae_put_commit(out,capacity,&commit);
    return aic_sae_put_refusal(out,capacity,status,commit.group,commit.h2e,commit.token,
        status==AIC_STATUS_SAE_TOKEN?commit.token_length:0);
}
static NTSTATUS Commit(AIC_PORT *port,const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    AIC_SAE &s=port->Sae;
    AIC_CANDIDATE &candidate=port->Connect.Candidates[port->Connect.Current];
    if(s.Stage!=AIC_SAE::WaitCommit)return STATUS_INVALID_DEVICE_STATE;
    if(!p.Optional.SAECommitParams_IsPresent)return STATUS_INVALID_PARAMETER;
    const aic_sae_commit commit=ReadCommit(p);
    const size_t length=aic_sae_put_commit(s.Frame,sizeof(s.Frame),&commit);
    if(!length)return STATUS_INVALID_PARAMETER;
    AicTraceSae(commit.h2e?"commit, hash to element":"commit, hunting and pecking",commit.group,
        p.SAECommitParams.StatusCode,(ULONG)length);
    if(!commit.h2e!=!candidate.H2e && !candidate.Corrected) {
        // The elements of the association request are with the firmware
        // already, and the AP refuses one that contradicts the commit.
        candidate.H2e=commit.h2e!=0;
        candidate.Corrected=TRUE;
        port->Connect.Again=TRUE;
        Fail(port,WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE,AIC_STATUS_REFUSED,"again with the other method");
        return STATUS_SUCCESS;
    }
    s.Length=(ULONG)length;
    s.Sends=0;
    Send(port,"commit sent",AIC_SAE::Committed);
    return STATUS_SUCCESS;
}
static NTSTATUS Confirm(AIC_PORT *port,const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    AIC_SAE &s=port->Sae;
    if(s.Stage!=AIC_SAE::WaitConfirm)return STATUS_INVALID_DEVICE_STATE;
    const size_t length=PutConfirm(p,s.Frame,sizeof(s.Frame));
    if(!length)return STATUS_INVALID_PARAMETER;
    s.Length=(ULONG)length;
    s.Sends=0;
    ++s.Confirms;
    Send(port,"confirm sent",AIC_SAE::Confirmed);
    if(s.EarlyLength) {
        KeepAnswer(s,s.Early,s.EarlyLength);
        s.EarlyLength=0;
        PeerConfirm(port);
    }
    return STATUS_SUCCESS;
}
static VOID Left(AIC_PORT *port)
{
    BOOLEAN lost;
    if(!AicDataAuthenticationLeft(&port->Path,&lost))return;
    if(lost)Fail(port,WDI_ASSOC_STATUS_FAILURE,AIC_STATUS_REFUSED,"the confirm has not left");
    else Finish(port,0);
}
USHORT AicSaeRefusal(const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    switch(p.Optional.SAEStatus_IsPresent?p.SAEStatus:WDI_SAE_STATUS_FAILURE) {
    case WDI_SAE_STATUS_CONFIRM_MESSAGE_VERIFICATION_FAILED:
        return 15; // challenge failure, what other access points say to a wrong password
    case WDI_SAE_STATUS_COMMIT_MESSAGE_FINITE_GROUP_NOT_PRESENT:
    case WDI_SAE_STATUS_COMMIT_MESSAGE_UNSUPPORTED_FINITE_GROUP:
        return 77; // the peer may try another group
    default:
        return AIC_STATUS_REFUSED;
    }
}
static NTSTATUS Take(AIC_PORT *port,const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    const AIC_CONNECT_TASK &c=port->Connect;
    if(!c.Task.Id || port->Sae.Stage==AIC_SAE::Idle ||
        RtlCompareMemory(p.BssId.Address,c.Candidates[c.Current].Bssid,6)!=6)return STATUS_INVALID_DEVICE_STATE;
    switch(p.SAERequestType) {
    case WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS:
    case WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS:
        return Commit(port,p);
    case WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS:
        return Confirm(port,p);
    case WDI_SAE_REQUEST_TYPE_SUCCESS:
        if(port->Sae.Stage!=AIC_SAE::WaitResult)return STATUS_INVALID_DEVICE_STATE;
        AicTraceSae("done",0,0,0);
        Wait(port,AIC_SAE::Leaving,AIC_SAE_SYSTEM_MS);
        Left(port);
        return STATUS_SUCCESS;
    case WDI_SAE_REQUEST_TYPE_FAILURE:
        Fail(port,WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE,AicSaeRefusal(p),"ended by the system");
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}
VOID AicSetSae(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_SET_SAE_AUTH_PARAMS_COMMAND p;
    const NDIS_STATUS parsed=ParseWdiSetSaeAuthParamsToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&port->Wifi->Tlv,&p);
    NTSTATUS status=AicTlvStatus(parsed);
    if(NT_SUCCESS(status)) {
        AIC_WIFI *w=port->Wifi;
        // The port of the group belongs to its owner or to its client, never to both.
        status=port->Number==AicClientGroup && w->Direct.Owner?AicOwnerSetSae(w,p):Take(port,p);
    }
    if(!NT_SUCCESS(status))AicTraceFailure("SAE parameters",(int)port->Sae.Stage,(ULONG)status);
    CleanupParsedWdiSetSaeAuthParamsToIhv(&p);
    AicComplete(request,header,status,sizeof(*header));
}

/* ---- patience ---- */

VOID AicWatchSae(AIC_PORT *port)
{
    AIC_SAE &s=port->Sae;
    if(s.Stage==AIC_SAE::Leaving)Left(port);
    if(!s.At || AicMilliseconds()<s.At)return;
    WDI_SAE_STATUS missing;
    switch(s.Stage) {
    case AIC_SAE::Committed:
        if(s.Sends<AIC_SAE_SENDS)Send(port,"commit repeated",AIC_SAE::Committed);
        else Fail(port,WDI_ASSOC_STATUS_NO_AUTH_RESPONSE,AIC_STATUS_REFUSED,"no commit from the AP");
        return;
    case AIC_SAE::Confirmed:
        if(s.Confirms<AIC_SAE_CONFIRMS) {
            AicTraceSae("another confirm wanted",0,0,0);
            Wait(port,AIC_SAE::WaitConfirm,AIC_SAE_SYSTEM_MS);
            Indicate(port,WDI_SAE_INDICATION_TYPE_CONFIRM_REQUEST_RESEND_REQUEST,nullptr,0,
                WDI_SAE_STATUS_CONFIRM_MESSAGE_RESEND_REQUEST);
        } else {
            Fail(port,WDI_ASSOC_STATUS_NO_AUTH_RESPONSE,AIC_STATUS_REFUSED,"no confirm from the AP");
        }
        return;
    case AIC_SAE::Leaving:
        Fail(port,WDI_ASSOC_STATUS_FAILURE,AIC_STATUS_REFUSED,"the confirm does not leave");
        return;
    case AIC_SAE::WaitCommit: missing=WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_COMMIT_REQUEST; break;
    case AIC_SAE::WaitConfirm: missing=WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_CONFIRM_REQUEST; break;
    default: missing=WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_STATUS; break;
    }
    Indicate(port,WDI_SAE_INDICATION_TYPE_ERROR,nullptr,0,missing);
    Fail(port,WDI_ASSOC_STATUS_FAILURE,AIC_STATUS_REFUSED,"no answer from the system");
}

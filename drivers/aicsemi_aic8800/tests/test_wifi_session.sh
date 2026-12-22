#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sed -n '/^static VOID FailSession/,/^static VOID Reader/{ /^static VOID Reader/!p; }' "$root/wifi/session.cpp" > "$tmp/receive.inc"
sed -n '/^NTSTATUS AicExchange/,$p' "$root/wifi/session.cpp" > "$tmp/exchange.inc"
sed -n '/^static USHORT Le16/,/^static VOID Store16/{ /^static VOID Store16/!p; }; /^NTSTATUS AicParseEvent/,$p' "$root/wire.c" > "$tmp/parse.inc"
cat > "$tmp/test.cpp" <<'CPP'
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
using VOID=void; using UCHAR=uint8_t; using PUCHAR=UCHAR*; using USHORT=uint16_t; using ULONG=uint32_t; using LONG=int32_t; using NTSTATUS=int32_t; using BOOLEAN=bool; using KIRQL=int; using PVOID=void*;
struct LARGE_INTEGER { int64_t QuadPart; }; struct AIC_USB {};
struct AIC_EVENT { USHORT Id,Destination,Source,Length; const UCHAR *Payload; };
struct AIC_SESSION { AIC_USB *Bus; PVOID Owner; void (*Frame)(PVOID,UCHAR,const UCHAR*,ULONG); int SubmitLock,ReplyLock,ReplyEvent,Users; volatile LONG Closing; BOOLEAN Pending; USHORT Expected,Source; PUCHAR Output; ULONG Capacity,Length; NTSTATUS Result; };
#define STATUS_SUCCESS 0
#define STATUS_TIMEOUT 258
#define STATUS_IO_TIMEOUT (-1)
#define STATUS_DEVICE_NOT_CONNECTED (-2)
#define STATUS_INVALID_PARAMETER (-3)
#define STATUS_INVALID_BUFFER_SIZE (-4)
#define STATUS_BUFFER_TOO_SMALL (-5)
#define STATUS_NOT_SUPPORTED (-6)
#define STATUS_DEVICE_DATA_ERROR (-7)
#define NT_SUCCESS(x) ((x)>=0)
#define FALSE false
#define TRUE true
#define IO_NO_INCREMENT 0
#define Executive 0
#define KernelMode 0
#define RtlCopyMemory std::memcpy
#define RtlZeroMemory(ptr, size) std::memset(ptr, 0, size)
enum class WaitMode { Timeout, Disconnect, Reply, ReplyAtTimeout, DisconnectAtTimeout, RoutedReply };
static int signals, sends;
static WaitMode waitMode;
static NTSTATUS writeResult;
static AIC_SESSION *active;
static const UCHAR confirm[] = {16,0,0x11,0,5,0,100,0,0,0,4,0,0,0,0,0,1,2,3,4};
static LONG InterlockedExchange(volatile LONG *p,LONG n) { LONG old=*p; *p=n; return old; }
static void KeAcquireSpinLock(int *lock,KIRQL *i){assert(!*lock);*lock=1;*i=0;}
static void KeReleaseSpinLock(int *lock,KIRQL){assert(*lock);*lock=0;}
static void KeSetEvent(int *e,int,BOOLEAN){assert(active->ReplyLock);*e=1;++signals;}
static void KeClearEvent(int *e){assert(active->ReplyLock);*e=0;}
static bool ExAcquireRundownProtection(int*){return true;} static void ExReleaseRundownProtection(int*){}
static void KeReleaseMutex(int*,BOOLEAN){}
static NTSTATUS AicUsbCommand(AIC_USB*,USHORT,USHORT,const VOID*,USHORT){++sends;return writeResult;}
#include "parse.inc"
#include "receive.inc"
static NTSTATUS KeWaitForSingleObject(void *obj,int,int,BOOLEAN,LARGE_INTEGER *timeout) {
    if(!timeout)return STATUS_SUCCESS;
    assert(obj==&active->ReplyEvent && !active->ReplyEvent);
    assert(!active->ReplyLock);
    switch(waitMode) {
    case WaitMode::Timeout:
        return STATUS_TIMEOUT;
    case WaitMode::Disconnect:
    case WaitMode::DisconnectAtTimeout:
        FailSession(active,STATUS_DEVICE_NOT_CONNECTED);
        break;
    case WaitMode::RoutedReply: {
        // The wire format matches confirmations by ID, destination and source task.
        const unsigned routingOffsets[] = {4, 6, 8};
        for(unsigned offset:routingOffsets) {
            UCHAR other[sizeof(confirm)];
            std::memcpy(other,confirm,sizeof(other));
            ++other[offset];
            assert(Receive(active,other,sizeof(other))==STATUS_SUCCESS);
            assert(active->Pending && !active->ReplyEvent);
        }
        assert(Receive(active,confirm,sizeof(confirm))==STATUS_SUCCESS);
        break;
    }
    case WaitMode::Reply:
    case WaitMode::ReplyAtTimeout:
        assert(Receive(active,confirm,sizeof(confirm))==STATUS_SUCCESS);
        break;
    }
    assert(active->ReplyEvent);
    return waitMode==WaitMode::ReplyAtTimeout || waitMode==WaitMode::DisconnectAtTimeout
        ? STATUS_TIMEOUT : STATUS_SUCCESS;
}
#include "exchange.inc"
static void Check(WaitMode mode, NTSTATUS writeStatus, ULONG capacity, NTSTATUS expected, BOOLEAN closed)
{
    AIC_USB bus;
    AIC_SESSION session{};
    session.Bus=&bus;
    active=&session;
    UCHAR reply[8]={};
    ULONG length=99;
    waitMode=mode;
    writeResult=writeStatus;
    signals=sends=0;

    assert(AicExchange(&session,4,0,nullptr,0,5,reply,capacity,&length)==expected);
    assert(session.Closing==closed && !session.Pending && !session.Output && !session.Capacity);
    assert(sends==1 && signals==1);
    assert(length==(expected==STATUS_SUCCESS || expected==STATUS_BUFFER_TOO_SMALL ? 4u : 0u));
    if(expected==STATUS_SUCCESS)assert(std::memcmp(reply,confirm+16,length)==0);
    else assert(reply[0]==0);
    if(closed) {
        assert(Receive(&session,confirm,sizeof(confirm))==STATUS_SUCCESS);
        assert(reply[0]==0);
        assert(AicExchange(&session,4,0,nullptr,0,5,reply,sizeof(reply),&length)==STATUS_DEVICE_NOT_CONNECTED);
        assert(sends==1);
    } else {
        waitMode=WaitMode::Reply;
        assert(AicExchange(&session,4,0,nullptr,0,5,reply,sizeof(reply),&length)==STATUS_SUCCESS);
        assert(sends==2 && length==4 && std::memcmp(reply,confirm+16,length)==0);
    }
}
int main()
{
    Check(WaitMode::Timeout,STATUS_SUCCESS,8,STATUS_IO_TIMEOUT,TRUE);
    Check(WaitMode::Disconnect,STATUS_SUCCESS,8,STATUS_DEVICE_NOT_CONNECTED,TRUE);
    Check(WaitMode::DisconnectAtTimeout,STATUS_SUCCESS,8,STATUS_DEVICE_NOT_CONNECTED,TRUE);
    Check(WaitMode::ReplyAtTimeout,STATUS_SUCCESS,8,STATUS_SUCCESS,FALSE);
    Check(WaitMode::ReplyAtTimeout,STATUS_SUCCESS,2,STATUS_BUFFER_TOO_SMALL,FALSE);
    Check(WaitMode::Reply,STATUS_DEVICE_DATA_ERROR,8,STATUS_DEVICE_DATA_ERROR,TRUE);
    Check(WaitMode::RoutedReply,STATUS_SUCCESS,8,STATUS_SUCCESS,FALSE);
    puts("PASS: production reply, disconnect, timeout, send failure and confirmation routing");
}
CPP
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -fsanitize=undefined -I "$tmp" "$tmp/test.cpp" -o "$tmp/test"
"$tmp/test"

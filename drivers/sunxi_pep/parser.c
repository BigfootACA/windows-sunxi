/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pep.h"
#include <string.h>
#define BAD STATUS_ACPI_INVALID_DATA
#define MAX_COMPONENTS 16
#define MAX_ACTIONS 32
static BOOLEAN Letter(WCHAR c) {return (c>='A' && c<='Z') || c=='_';}
BOOLEAN CanonicalPath(PCUNICODE_STRING in,WCHAR *out)
{
    ULONG i=1,n=1,p=0,length;
    if(!in || !in->Buffer || in->Length%2 || in->Length>in->MaximumLength) return FALSE;
    length=in->Length/sizeof(WCHAR);
    if(length<2 || in->Buffer[0]!=L'\\') return FALSE;
    out[0]=L'\\';
    while(i<=length) {
        WCHAR c=i==length?L'.':in->Buffer[i];
        if(c==L'.') {
            if(!p || n+5>=MAX_PATH_CHARS) return FALSE;
            while(p++<4) out[n++]=L'_';
            if(i<length)out[n++]=L'.';
            p=0;
        } else {
            if(n>=MAX_PATH_CHARS-1 || p>=4 || !(Letter(c)||(p && c>='0' && c<='9')))return FALSE;
            out[n++]=c;++p;
        }
        ++i;
    }
    out[n]=0;
    return TRUE;
}
static BOOLEAN Path(SUNXI_ARG a,WCHAR *out)
{
    PCSTR s;
    WCHAR temp[MAX_PATH_CHARS]={0};
    UNICODE_STRING u;
    ULONG i;
    if(!NT_SUCCESS(SunxiString(a,&s)) || a->DataLength>MAX_PATH_CHARS)return FALSE;
    for(i=0;i<a->DataLength;++i)temp[i]=(UCHAR)s[i];
    RtlInitUnicodeString(&u,temp);
    return CanonicalPath(&u,out);
}
static BOOLEAN Number(SUNXI_ARG a,ULONGLONG max,ULONGLONG *out)
{
    return NT_SUCCESS(SunxiInteger(a,out)) && *out<=max;
}
static BOOLEAN Args(SUNXI_ARG p,ULONG count,SUNXI_ARG *args)
{
    ULONG i;
    SUNXI_ARG extra;
    for(i=0;i<count;++i) if(!NT_SUCCESS(SunxiElement(p,i,&args[i])))return FALSE;
    return SunxiElement(p,count,&extra)==STATUS_NO_MORE_ENTRIES;
}
typedef struct {ULONG Type; ULONGLONG Address,Mask; WCHAR Path[MAX_PATH_CHARS]; PCSTR Rail;} ACTION;
static BOOLEAN Decode(SUNXI_ARG entry,ACTION *a)
{
    SUNXI_ARG v[4];
    PCSTR tag;
    ULONGLONG value;
    ULONG i;
    if(!NT_SUCCESS(SunxiElement(entry,0,v)) || !NT_SUCCESS(SunxiString(v[0],&tag)))return FALSE;
    if(!strcmp(tag,"PD")) {
        a->Type=1;
        return Args(entry,3,v) && Number(v[1],MAXULONG,&a->Address) && Number(v[2],1,&value);
    }
    if(!strcmp(tag,"CLK") || !strcmp(tag,"RST")) {
        a->Type=2;
        return Args(entry,4,v) && Number(v[1],MAXULONGLONG,&a->Address) && !(a->Address&3) &&
            Number(v[2],MAXULONG,&a->Mask) && a->Mask && Number(v[3],1,&value);
    }
    if(strcmp(tag,"REG") || !Args(entry,4,v) || !Path(v[1],a->Path) ||
        !NT_SUCCESS(SunxiString(v[2],&a->Rail)) || v[2]->DataLength<2 || v[2]->DataLength>64 ||
        !Number(v[3],MAXULONG,&value))return FALSE;
    a->Type=3;
    for(i=0;a->Rail[i];++i) {
        CHAR c=a->Rail[i];
        if(!((c>='A' && c<='Z') || (c>='a' && c<='z') || (c>='0' && c<='9') ||
            c=='_' || c=='-' || c=='.'))return FALSE;
    }
    return TRUE;
}
static BOOLEAN SameTarget(const ACTION *a,const ACTION *b)
{
    if(a->Type!=b->Type)return FALSE;
    if(a->Type==3)return !wcscmp(a->Path,b->Path) && !strcmp(a->Rail,b->Rail);
    return a->Address==b->Address && (a->Type==1 || (a->Mask & b->Mask)!=0);
}
static BOOLEAN Actions(SUNXI_ARG list,ACTION *scratch)
{
    ULONG i,j;
    SUNXI_ARG a;
    NTSTATUS s;
    for(i=0;i<=MAX_ACTIONS;++i) {
        s=SunxiElement(list,i,&a);
        if(s==STATUS_NO_MORE_ENTRIES)return TRUE;
        if(i==MAX_ACTIONS || !NT_SUCCESS(s) || !Decode(a,&scratch[i]))return FALSE;
        for(j=0;j<i;++j)if(SameTarget(&scratch[i],&scratch[j]))return FALSE;
    }
    return FALSE;
}
static BOOLEAN Device(SUNXI_ARG dev,MANAGED_DEVICE *d,ACTION *scratch)
{
    SUNXI_ARG a,c,v[3];
    ULONGLONG count,index;
    ULONG i;
    if(!NT_SUCCESS(SunxiElement(dev,0,&a)) || !Path(a,d->Path) ||
        !NT_SUCCESS(SunxiElement(dev,1,&a)) || !Number(a,MAX_COMPONENTS,&count) || !count)return FALSE;
    for(i=0;i<count;++i) {
        if(!NT_SUCCESS(SunxiElement(dev,i+2,&c)) || !Args(c,3,v) || !Number(v[0],MAX_COMPONENTS,&index) ||
            index!=i || !Actions(v[1],scratch) || !Actions(v[2],scratch))return FALSE;
    }
    d->Components=(ULONG)count;
    return SunxiElement(dev,i+2,&a)==STATUS_NO_MORE_ENTRIES;
}
NTSTATUS ParseDevs(SUNXI_DSD out,DEVICE_TABLE *table)
{
    ULONG i,j;
    const ULONG header = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
    const UCHAR *p, *end;
    ACTION *scratch;
    NTSTATUS s=BAD;

    if (out->Count == 0) {
        // ACPI can return an empty DEVS package with storage for the placeholder.
        if (out->Length != header && out->Length != sizeof(*out))
            return BAD;
        table->Count = 0;
        return STATUS_SUCCESS;
    }

    if(out->Count>MAX_DEVICES || out->Length<header)return BAD;
    p=(const UCHAR *)out->Argument;
    end=(const UCHAR *)out+out->Length;

    scratch=ExAllocatePool2(POOL_FLAG_PAGED,sizeof(ACTION)*MAX_ACTIONS,'apxS');
    if(!scratch)return STATUS_INSUFFICIENT_RESOURCES;
    for(i=0;i<out->Count;++i) {
        SUNXI_ARG d=(SUNXI_ARG)p;
        ULONG length;
        if((SIZE_T)(end-p)<FIELD_OFFSET(ACPI_METHOD_ARGUMENT,Data))goto Exit;
        length=ACPI_METHOD_ARGUMENT_LENGTH(d->DataLength);
        if(length>(SIZE_T)(end-p) || !Device(d,&table->Items[i],scratch))goto Exit;
        for(j=0;j<i;++j)if(!wcscmp(table->Items[i].Path,table->Items[j].Path))goto Exit;
        p+=length;
    }
    if(p==end){table->Count=out->Count;s=STATUS_SUCCESS;}
Exit:
    ExFreePool(scratch);
    return s;
}



/* Separately authorized A7Z bus-gate words and their kernel client (sunxi_pwm).
   No AML value may choose another address, width, clock bit, or reset bit:
   DEV2 only selects rows of this table. Every row uses the same PWM power
   control contract (pep_pwm2_contract.h); PoFx tells the devices apart by
   handle. Main-CCU base 0x02002000 and R_CCU base 0x07010000 come from the
   sun60iw2p1 DT; bit 0 = bus gate, bit 16 = reset (A733 UM, *_BGR_REG). */
#include "pep_pwm2_contract.h"
static const GUID Pwm2Component = SUNXI_PEP_PWM2_COMPONENT_GUID;
static const GUID Pwm2Enroll = SUNXI_PEP_PWM2_ENROLL_GUID;
static const GUID Pwm2Disarm = SUNXI_PEP_PWM2_DISARM_GUID;
static const GUID Pwm2Fault = SUNXI_PEP_PWM2_CLOCK_FAULT_GUID;
static const GATE_PROFILE GateProfiles[] = {
    /* R_PWM (s_pwm0, v204): S_PWM_BGR_REG, R_CCU + 0x13C */
    {L"\\_SB_.PWM2", "RADXA130", "r-pwm2-bus-clock", 2, 0x0701013c, 1u, 1u << 16,
     &Pwm2Component, &Pwm2Enroll, &Pwm2Disarm, &Pwm2Fault,
     SUNXI_PEP_PWM2_F1_LATENCY, SUNXI_PEP_PWM2_F1_RESIDENCY},
    /* PWM0 (v203): PWM0_BGR_REG, CCU + 0x784 (PWM1, the fan, is + 0x78C) */
    {L"\\_SB_.PWM0", "RADXA130", "pwm0-bus-clock", 0, 0x02002784, 1u, 1u << 16,
     &Pwm2Component, &Pwm2Enroll, &Pwm2Disarm, &Pwm2Fault,
     SUNXI_PEP_PWM2_F1_LATENCY, SUNXI_PEP_PWM2_F1_RESIDENCY},
    /* D-state rows: no driver contract, the gate follows D3/D0 of the device.
       UART1 (sunxi_uart, SerCx2): UART1_BGR_REG, CCU + 0xE04 (own word). */
    {L"\\_SB_.UAR1", "RADXA120", "uart1-bus-clock", 1, 0x02002e04, 1u, 1u << 16,
     NULL, NULL, NULL, NULL, 0, 0, SUNXI_GATE_MODE_DX},
    /* R_TWI1 (s_twi1, no PMIC; sunxi_i2c S0 idle via _DSD sunxi,runtime-idle):
       shared R_TWI_BGR_REG, R_CCU + 0x19C, gate bit 1, reset bit 17. R_TWI0
       carries the PMIC and is never gated. Every gate access runs under
       StateLock and the read-back check ignores only this row's own bit, so
       rows sharing a word stay exact. */
    {L"\\_SB_.TWI1", "RADXA110", "r-twi1-bus-clock", 1, 0x0701019c, 1u << 1, 1u << 17,
     NULL, NULL, NULL, NULL, 0, 0, SUNXI_GATE_MODE_DX},
    {0}
};

static BOOLEAN TextIs(SUNXI_ARG arg, PCSTR expected)
{
    PCSTR actual;
    return NT_SUCCESS(SunxiString(arg, &actual)) && strcmp(actual, expected) == 0;
}

/* One six-field entry -> one profile row, or STATUS_NOT_SUPPORTED for an
   unknown (well-formed) entry, which is skipped. */
static NTSTATUS Dev2Entry(SUNXI_ARG entry, MANAGED_DEVICE *candidate)
{
    SUNXI_ARG v[6];
    ULONGLONG uid, number, fstates;
    PCSTR hid, resource;
    if (!Args(entry, RTL_NUMBER_OF(v), v) || !Path(v[0], candidate->Path))
        return BAD;
    if (!NT_SUCCESS(SunxiString(v[1], &hid)) || v[1]->DataLength != 9 ||
        !Number(v[2], MAXULONG, &uid) || !Number(v[3], 0, &number) ||
        !NT_SUCCESS(SunxiString(v[4], &resource)) || v[4]->DataLength < 2 ||
        v[4]->DataLength > 64 || !Number(v[5], 2, &fstates) || fstates < 1)
        return BAD;

    for (ULONG i = 0; GateProfiles[i].Path; ++i) {
        const GATE_PROFILE *profile = &GateProfiles[i];
        if (wcscmp(profile->Path, candidate->Path) == 0 &&
            TextIs(v[1], profile->HardwareId) && uid == profile->Uid &&
            TextIs(v[4], profile->ResourceId) && fstates == SUNXI_GATE_FSTATES(profile)) {
            candidate->Components = 1;
            candidate->Profile = profile;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_SUPPORTED;
}

/* DEV2 = Package { 2, Package { entry, ... } }. A malformed package or a
   duplicate path rejects all of DEV2; an unknown entry is skipped. Appends
   the recognized entries to table (which holds no DEVS devices here). */
NTSTATUS ParseDev2(SUNXI_DSD out, DEVICE_TABLE *table)
{
    const SIZE_T outHeader = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
    const SIZE_T header = FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
    const UCHAR *cursor = (const UCHAR *)out->Argument;
    const UCHAR *end = (const UCHAR *)out + out->Length;
    SUNXI_ARG root[2], entry;
    ULONGLONG number;
    ULONG count = 0;
    NTSTATUS status;
    if (out->Length < outHeader || out->Count != RTL_NUMBER_OF(root) || table->Count)
        return BAD;

    for (ULONG i = 0; i < RTL_NUMBER_OF(root); ++i) {
        if ((SIZE_T)(end - cursor) < header) return BAD;
        root[i] = (SUNXI_ARG)cursor;
        SIZE_T size = ACPI_METHOD_ARGUMENT_LENGTH(root[i]->DataLength);
        if (size > (SIZE_T)(end - cursor)) return BAD;
        cursor += size;
    }
    if (cursor != end || !Number(root[0], 2, &number) || number != 2)
        return BAD;

    for (ULONG i = 0; (status = SunxiElement(root[1], i, &entry)) != STATUS_NO_MORE_ENTRIES; ++i) {
        MANAGED_DEVICE candidate = {0};
        if (!NT_SUCCESS(status) || i >= MAX_DEVICES)
            goto Reject;
        status = Dev2Entry(entry, &candidate);
        if (status == STATUS_NOT_SUPPORTED)
            continue;
        if (!NT_SUCCESS(status))
            goto Reject;
        for (ULONG j = 0; j < count; ++j)
            if (!wcscmp(table->Items[j].Path, candidate.Path) || table->Items[j].Profile == candidate.Profile)
                goto Reject;
        table->Items[count++] = candidate;
    }
    if (!count)
        return STATUS_NOT_SUPPORTED;
    table->Count = count;
    return STATUS_SUCCESS;

Reject:
    RtlZeroMemory(table->Items, count * sizeof(table->Items[0]));
    return BAD;
}

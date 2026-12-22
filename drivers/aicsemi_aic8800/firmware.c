/* SPDX-License-Identifier: GPL-2.0-or-later */
// Narrow USB reference profile from Radxa 5562c254: D80 U02, non-H, non-IPC.
// No arbitrary path, address, upload IOCTL or kernel callback from user mode.
#include "aic_usb_transport.h"
#include <bcrypt.h>
typedef struct { PCWSTR Name; ULONG Size; UCHAR Digest[32]; } IMAGE_SPEC;
static const IMAGE_SPEC Images[] = {
#include "firmware_hashes.inc"
};
enum { Adid, Patch, Extension, Table, Fmac };
typedef struct { UCHAR *Bytes[RTL_NUMBER_OF(Images)]; } IMAGE_SET;
typedef struct {
    AIC_USB *Bus;
    ULONGLONG Deadline;
    UCHAR Response[4096];
    struct { ULONG Address, Count; UCHAR Bytes[1024]; } Block;
} PROGRAMMER;

static ULONG Word(const UCHAR *p)
{
    ULONG value;
    RtlCopyMemory(&value,p,sizeof(value));
    return value;
}

static NTSTATUS LoadImage(HANDLE directory, ULONG index, UCHAR **result)
{
    const IMAGE_SPEC *spec = &Images[index];
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING name;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    HANDLE file = NULL;
    UCHAR *bytes = NULL, digest[32];
    NTSTATUS status;
    RtlInitUnicodeString(&name,spec->Name);
    InitializeObjectAttributes(&attributes,&name,OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE|OBJ_DONT_REPARSE,directory,NULL);
    status = ZwCreateFile(&file,FILE_READ_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,&attributes,&io,NULL,
        FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,FILE_OPEN,FILE_NON_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
    if (!NT_SUCCESS(status)) return status;
    status = ZwQueryInformationFile(file,&io,&info,sizeof(info),FileStandardInformation);
    if (!NT_SUCCESS(status)) goto done;
    if (info.EndOfFile.QuadPart != spec->Size) { status = STATUS_INVALID_IMAGE_FORMAT; goto done; }
    bytes = ExAllocatePool2(POOL_FLAG_PAGED,spec->Size,'fUiA');
    if (!bytes) { status = STATUS_INSUFFICIENT_RESOURCES; goto done; }
    status = ZwReadFile(file,NULL,NULL,NULL,&io,bytes,spec->Size,NULL,NULL);
    if (!NT_SUCCESS(status)) goto done;
    if (io.Information != spec->Size) { status = STATUS_END_OF_FILE; goto done; }
    status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE,NULL,0,bytes,spec->Size,digest,sizeof(digest));
    if (!NT_SUCCESS(status)) goto done;
    if (RtlCompareMemory(digest,spec->Digest,sizeof(digest)) != sizeof(digest)) {
        status = STATUS_INVALID_IMAGE_HASH;
        goto done;
    }
    *result = bytes;
    bytes = NULL;
done:
    if (bytes) ExFreePool(bytes);
    ZwClose(file);
    return status;
}

static NTSTATUS Confirm(PROGRAMMER *p, USHORT id, const VOID *params, USHORT length,
                        ULONG *words, ULONG wordCount)
{
    ULONG received = 0, used = 0;
    AIC_EVENT e = {0};
    NTSTATUS status;
    if (KeQueryInterruptTime() >= p->Deadline) return STATUS_IO_TIMEOUT;
    status = AicUsbCommand(p->Bus,id,1,params,length);
    if (NT_SUCCESS(status)) status = AicUsbRead(p->Bus,TRUE,p->Response,sizeof(p->Response),&received);
    if (NT_SUCCESS(status)) status = AicParseEvent(p->Response,received,&e,&used);
    if (!NT_SUCCESS(status)) return status;
    if (e.Id != id+1 || e.Source != 1 || e.Destination != 100 || e.Length != wordCount*4)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlCopyMemory(words,e.Payload,e.Length);
    return STATUS_SUCCESS;
}
static NTSTATUS WriteWord(PROGRAMMER *p, ULONG addr, ULONG val)
{
    ULONG req[2] = {addr,val}, reply[2] = {0};
    NTSTATUS s = Confirm(p,0x402,req,sizeof(req),reply,2);
    if (NT_SUCCESS(s) && (reply[0] != addr || reply[1] != val)) return STATUS_DEVICE_DATA_ERROR;
    return s;
}
static NTSTATUS ReadExpected(PROGRAMMER *p, ULONG addr, ULONG val)
{
    ULONG reply[2] = {0};
    NTSTATUS s = Confirm(p,0x400,&addr,sizeof(addr),reply,2);
    if (NT_SUCCESS(s) && (reply[0] != addr || reply[1] != val)) return STATUS_DEVICE_DATA_ERROR;
    return s;
}
static NTSTATUS Upload(PROGRAMMER *p, ULONG index, const IMAGE_SET *set)
{
    // Destinations are fixed by the authenticated U02 patch table and FMAC ABI.
    static const ULONG base[] = {0x201940,0x1e0000,0x20b43c,0,0x120000};
    ULONG offset = 0;
    if (index >= RTL_NUMBER_OF(base) || !base[index]) return STATUS_INVALID_PARAMETER;
    while (offset < Images[index].Size) {
        ULONG count = min(1024,Images[index].Size - offset), result = MAXULONG;
        NTSTATUS status;
        RtlZeroMemory(&p->Block,sizeof(p->Block));
        p->Block.Address = base[index] + offset;
        p->Block.Count = count;
        RtlCopyMemory(p->Block.Bytes,set->Bytes[index]+offset,count);
        status = Confirm(p,0x40b,&p->Block,sizeof(p->Block),&result,1);
        if (!NT_SUCCESS(status)) return status;
        if (result) return STATUS_DEVICE_DATA_ERROR;
        offset += count;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS ApplyTable(PROGRAMMER *p, const UCHAR *bytes)
{
    static const ULONG counts[] = {6,27,57,18,3,31,8};
    static const ULONG mode[] = {1,MAXULONG,0,5,1,1500000,1,0,0x6f2f};
    ULONG at = 16;
    if (RtlCompareMemory(bytes,"AICBT_PT_TAG",12) != 12) return STATUS_INVALID_IMAGE_FORMAT;
    for (ULONG type=0; type<RTL_NUMBER_OF(counts); type++) {
        ULONG n = counts[type];
        if (at + 24 + 8*n > Images[Table].Size ||
            Word(bytes+at+16) != type || Word(bytes+at+20) != n) return STATUS_INVALID_IMAGE_FORMAT;
        at += 24;
        for (ULONG i=0; i<n; i++) {
            ULONG addr = Word(bytes+at), val = Word(bytes+at+4);
            NTSTATUS s;
            at += 8;
            // Last two PINF pairs describe the extension, and version is ASCII.
            if ((type==0 && i>=4) || type==6) continue;
            if ((addr&3) || !((addr>=0x1e0000 && addr<0x220000) ||
                (addr>=0x40500000 && addr<0x40510000) ||
                (addr>=0x40680000 && addr<0x406a0000))) return STATUS_INVALID_IMAGE_FORMAT;
            if (type==3 && i<RTL_NUMBER_OF(mode)) val = mode[i];
            s = WriteWord(p,addr,val);
            if (!NT_SUCCESS(s)) return s;
        }
        if (type==4) {
            LARGE_INTEGER settle;
            settle.QuadPart = -1000000; // BSP specifies 100 ms after power-on.
            KeDelayExecutionThread(KernelMode,FALSE,&settle);
        }
    }
    return at==Images[Table].Size ? STATUS_SUCCESS : STATUS_INVALID_IMAGE_FORMAT;
}
static NTSTATUS ConfigureFmac(PROGRAMMER *p)
{
    // Image SHA-256 fixes these embedded ABI pointers. Verify the device copy.
    static const ULONG expected[][2] = {
        {0x12001c,0x06090101}, {0x120198,0x177158},
        {0x1201a0,0x177c00}, {0x1201a4,0x17d318}
    };
    static const ULONG layout[][2] = {
        {0x177c00,0x48435450}, {0x177c08,0x50544348}, {0x177c04,0x17d318}, {0x177c0c,3},
        {0x17d318,0x177158+0xb4}, {0x17d31c,0xf3010000},
        {0x17d320,0x177158+0x170}, {0x17d324,0x1000a},
        {0x17d328,0x177158+0x188}, {0x17d32c,1},
        {0x177c30,0},{0x177c34,0},{0x177c38,0},{0x177c3c,0}
    };
    for (ULONG i=0;i<RTL_NUMBER_OF(expected);i++) {
        NTSTATUS s=ReadExpected(p,expected[i][0],expected[i][1]);
        if (!NT_SUCCESS(s)) return s;
    }
    for (ULONG i=0;i<RTL_NUMBER_OF(layout);i++) {
        NTSTATUS s=WriteWord(p,layout[i][0],layout[i][1]);
        if (!NT_SUCCESS(s)) return s;
    }
    return STATUS_SUCCESS;
}
NTSTATUS AicBootLoad(WDFDEVICE device,AIC_USB *bus,ULONG identity,BOOLEAN *attempted)
{
    WDFKEY key;
    DECLARE_CONST_UNICODE_STRING(profile,L"UsbD80FirmwareProfile");
    ULONG selected=0;
    HANDLE directory=NULL;
    IMAGE_SET set={0};
    PROGRAMMER *p=NULL;
    WDF_USB_DEVICE_INFORMATION info;
    NTSTATUS s;
    s=WdfDeviceOpenRegistryKey(device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key);
    if (!NT_SUCCESS(s)) return s;
    s=WdfRegistryQueryULong(key,&profile,&selected);
    WdfRegistryClose(key);
    if (s==STATUS_OBJECT_NAME_NOT_FOUND || (NT_SUCCESS(s) && !selected)) return STATUS_SUCCESS;
    if (!NT_SUCCESS(s)) return s;
    if (selected!=1 || bus->Product!=0x8d80 || ((identity>>16)&255)!=3) return STATUS_NOT_SUPPORTED;
    if (*attempted) return STATUS_DEVICE_NOT_READY;
    WDF_USB_DEVICE_INFORMATION_INIT(&info);
    s=WdfUsbTargetDeviceRetrieveInformation(bus->Usb,&info);
    if (!NT_SUCCESS(s)) return s;
    if (!(info.Traits & WDF_USB_DEVICE_TRAIT_AT_HIGH_SPEED)) return STATUS_NOT_SUPPORTED;
    s=IoGetDriverDirectory(WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(device)),DriverDirectoryImage,0,&directory);
    if (!NT_SUCCESS(s)) return s;
    for (ULONG i=0;i<RTL_NUMBER_OF(Images);i++) {
        s=LoadImage(directory,i,&set.Bytes[i]);
        if (!NT_SUCCESS(s)) goto done;
    }
    p=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*p),'pUiA');
    if (!p) { s=STATUS_INSUFFICIENT_RESOURCES; goto done; }
    p->Bus=bus;
    p->Deadline=KeQueryInterruptTime()+1200000000ULL;
    *attempted=TRUE;
    for (ULONG i=Adid;i<=Extension;i++) {
        s=Upload(p,i,&set);
        if (!NT_SUCCESS(s)) goto done;
    }
    s=ApplyTable(p,set.Bytes[Table]);
    if (NT_SUCCESS(s)) s=Upload(p,Fmac,&set);
    if (NT_SUCCESS(s)) s=ConfigureFmac(p);
    if (NT_SUCCESS(s)) {
        const ULONG start[]={0x120000,1};
        // ROM START_APP_AUTO has no CFM. Only subsequent USB PnP proves handoff.
        s=AicUsbCommand(bus,0x40d,1,start,sizeof(start));
    }
done:
    if (p) ExFreePool(p);
    for (ULONG i=0;i<RTL_NUMBER_OF(Images);i++) if (set.Bytes[i]) ExFreePool(set.Bytes[i]);
    ZwClose(directory);
    return s;
}

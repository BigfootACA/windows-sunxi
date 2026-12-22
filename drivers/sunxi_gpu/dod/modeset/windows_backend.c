/* SPDX-License-Identifier: GPL-2.0-or-later */
// Unpublished passive-level WDM primitives. No PnP entry point or registry binding.
#include "windows_backend.h"
static const ULONGLONG Addresses[]={0x05000000,0x05510000,0x05730000,0x05520000};
static const ULONG Sizes[]={0x400000,0x1000,0x1000,0x100000};
VOID ModeUnmap(MODE_WINDOWS_MMIO *m)
{
    for(ULONG i=0;i<4;i++)if(m->mapping[i]){
        MmUnmapIoSpace(m->mapping[i],m->length[i]);m->mapping[i]=NULL;
    }
}
// Caller owns physical-device lifetime, all four apertures and interrupts.
// Non-memory CM descriptors can exist. Match every translated memory and GSIV.
_Use_decl_annotations_
NTSTATUS ModeMap(PCM_RESOURCE_LIST raw,PCM_RESOURCE_LIST translated,MODE_WINDOWS_MMIO *m)
{
    const ULONG gsiv[]={82,66,89,93};ULONG n=0,irq=0;
    if(!raw||!translated||!m||raw->Count!=1||translated->Count!=1)return STATUS_INVALID_PARAMETER;
    PCM_PARTIAL_RESOURCE_LIST a=&raw->List[0].PartialResourceList,b=&translated->List[0].PartialResourceList;
    if(a->Count!=b->Count)return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(ULONG i=0;i<a->Count;i++){
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r=&a->PartialDescriptors[i],t=&b->PartialDescriptors[i];
        if(r->Type!=t->Type)return STATUS_DEVICE_CONFIGURATION_ERROR;
        if(t->Type==CmResourceTypeMemory){
            if(n==4||irq||r->u.Memory.Start.QuadPart!=(LONGLONG)Addresses[n]||
               t->u.Memory.Start.QuadPart!=(LONGLONG)Addresses[n]||
               r->u.Memory.Length!=Sizes[n]||t->u.Memory.Length!=Sizes[n]||
               (t->Flags&CM_RESOURCE_MEMORY_READ_ONLY))return STATUS_DEVICE_CONFIGURATION_ERROR;
            n++;
        }else if(t->Type==CmResourceTypeInterrupt){
            if(n!=4||irq==4||r->u.Interrupt.Vector!=gsiv[irq]||
               r->ShareDisposition!=CmResourceShareDeviceExclusive||
               (r->Flags&CM_RESOURCE_INTERRUPT_LATCHED))return STATUS_DEVICE_CONFIGURATION_ERROR;
            irq++;
        }
    }
    if(n!=4||irq!=4)return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(ULONG i=0;i<4;i++)if(m->mapping[i])return STATUS_INVALID_DEVICE_STATE;
    for(ULONG i=0;i<4;i++){
        PHYSICAL_ADDRESS address;address.QuadPart=(LONGLONG)Addresses[i];m->length[i]=Sizes[i];
        m->mapping[i]=MmMapIoSpaceEx(address,Sizes[i],PAGE_READWRITE|PAGE_NOCACHE);
        if(!m->mapping[i]){ModeUnmap(m);return STATUS_INSUFFICIENT_RESOURCES;}
    }
    return STATUS_SUCCESS;
}
BOOLEAN ModeWrite(MODE_WINDOWS_MMIO *m,ULONG block,ULONG off,ULONG mask,ULONG bits)
{
    if(block>=4||!m->mapping[block]||(off&3)||m->length[block]<4||
       off>m->length[block]-4||(bits&~mask))return FALSE;
    volatile ULONG *p=(volatile ULONG *)(m->mapping[block]+off);
    if(mask!=MAXULONG)bits|=READ_REGISTER_ULONG(p)&~mask;
    WRITE_REGISTER_ULONG(p,bits);
    return TRUE;
}
NTSTATUS ModeWaitPll(MODE_WINDOWS_MMIO *m,BOOLEAN (*stillCurrent)(PVOID),PVOID context)
{
    if(!m->mapping[3]||m->length[3]!=Sizes[3]||!stillCurrent)return STATUS_INVALID_PARAMETER;
    ULONGLONG start=KeQueryInterruptTime();LARGE_INTEGER delay;delay.QuadPart=-100;
    while(KeQueryInterruptTime()-start<200000){
        if(!stillCurrent(context))return STATUS_CANCELLED;
        if(READ_REGISTER_ULONG((volatile ULONG *)(m->mapping[3]+0xe0040))&1){
            KeStallExecutionProcessor(20);
            if(!stillCurrent(context))return STATUS_CANCELLED;
            return (READ_REGISTER_ULONG((volatile ULONG *)(m->mapping[3]+0xe0040))&1)?STATUS_SUCCESS:STATUS_IO_TIMEOUT;
        }
        KeDelayExecutionThread(KernelMode,FALSE,&delay);
    }
    return STATUS_IO_TIMEOUT;
}
NTSTATUS ModeAllocate(ULONG pitch,ULONG width,ULONG height,MODE_BUFFER *buffer)
{
    if(!buffer||buffer->pixels||!width||!height||width>MAXULONG/4||pitch<width*4||
       (pitch&3)||height>MAXULONG/pitch)return STATUS_INVALID_PARAMETER;
    SIZE_T bytes=(SIZE_T)pitch*height;
    PHYSICAL_ADDRESS low={0},high={0},boundary={0};high.QuadPart=MAXULONG;
    PVOID pixels=MmAllocateContiguousMemorySpecifyCache(bytes,low,high,boundary,MmWriteCombined);
    if(!pixels)return STATUS_INSUFFICIENT_RESOURCES;
    PHYSICAL_ADDRESS pa=MmGetPhysicalAddress(pixels);
    if(pa.QuadPart<=0 || (ULONGLONG)pa.QuadPart>0x100000000ULL-bytes){
        MmFreeContiguousMemory(pixels);return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlZeroMemory(pixels,bytes);KeMemoryBarrier();
    buffer->pixels=pixels;buffer->address=pa;buffer->bytes=bytes;return STATUS_SUCCESS;
}
// Release only after verified scanout retirement and draining all CPU users.
VOID ModeFree(MODE_BUFFER *buffer)
{
    if(buffer->pixels){MmFreeContiguousMemory(buffer->pixels);RtlZeroMemory(buffer,sizeof(*buffer));}
}
BOOLEAN ModeHdmiByte(MODE_WINDOWS_MMIO *m,ULONG off,UCHAR value)
{
    // Only the frame-composer timing range and AVI VIC are writable here.
    if(!m->mapping[3]||m->length[3]!=Sizes[3]||(!((off>=0x1001)&&(off<=0x100d))&&off!=0x101c))return FALSE;
    WRITE_REGISTER_UCHAR(m->mapping[3]+off,value);return TRUE;
}
NTSTATUS ModePhyWord(MODE_WINDOWS_MMIO *m,UCHAR index,USHORT value,BOOLEAN (*current)(PVOID),PVOID ctx)
{
    // Called after the owner has put the PHY into programming state and selected
    // JTAG PHY I2C. This master is distinct from connector DDC.
    if(!m->mapping[3] || m->length[3]!=Sizes[3] || !current)return STATUS_INVALID_PARAMETER;
    PUCHAR h=m->mapping[3];
    if(!current(ctx))return STATUS_CANCELLED;
    WRITE_REGISTER_UCHAR(h+0x3020,0x69);
    WRITE_REGISTER_UCHAR(h+0x0108,3);
    WRITE_REGISTER_UCHAR(h+0x3021,index);
    WRITE_REGISTER_UCHAR(h+0x3022,(UCHAR)(value>>8));WRITE_REGISTER_UCHAR(h+0x3023,(UCHAR)value);
    WRITE_REGISTER_UCHAR(h+0x3026,0x10);
    ULONGLONG start=KeQueryInterruptTime();LARGE_INTEGER delay;delay.QuadPart=-100;
    while(KeQueryInterruptTime()-start<50000){
        if(!current(ctx))return STATUS_CANCELLED;
        UCHAR status=READ_REGISTER_UCHAR(h+0x0108)&3;
        if(status){
            WRITE_REGISTER_UCHAR(h+0x0108,status);
            return status==2?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR;
        }
        KeDelayExecutionThread(KernelMode,FALSE,&delay);
    }
    return STATUS_IO_TIMEOUT;
}

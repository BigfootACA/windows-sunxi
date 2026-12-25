/* SPDX-License-Identifier: GPL-2.0-or-later */
// Memory for the WDI message library. It calls operator new with the
// AllocationContext of its TLV_CONTEXT and expects zeroed memory or nullptr.
#include <ntddk.h>

void *__cdecl operator new(size_t size,ULONG_PTR context)
{
    UNREFERENCED_PARAMETER(context);
    return size?ExAllocatePool2(POOL_FLAG_NON_PAGED,size,'tciA'):nullptr;
}
void *__cdecl operator new[](size_t size,ULONG_PTR context)
{
    return operator new(size,context);
}
void __cdecl operator delete(void *memory)
{
    if(memory)ExFreePool(memory);
}
void __cdecl operator delete[](void *memory)
{
    if(memory)ExFreePool(memory);
}
void __cdecl operator delete(void *memory,ULONG_PTR context)
{
    UNREFERENCED_PARAMETER(context);
    if(memory)ExFreePool(memory);
}
void __cdecl operator delete[](void *memory,ULONG_PTR context)
{
    UNREFERENCED_PARAMETER(context);
    if(memory)ExFreePool(memory);
}

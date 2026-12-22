/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
static volatile ULONG *MediaMapRange(ULONGLONG tag, ULONG size, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated, ULONG access)
{
    if (!tag || (tag & 3) || !size || !raw || !translated ||
        raw->Count != 1 || translated->Count != 1) return NULL;
    const CM_PARTIAL_RESOURCE_LIST *r = &raw->List[0].PartialResourceList;
    const CM_PARTIAL_RESOURCE_LIST *t = &translated->List[0].PartialResourceList;
    if (r->Count != t->Count) return NULL;
    for (ULONG i = 0; i < r->Count; ++i) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *a = &r->PartialDescriptors[i], *b = &t->PartialDescriptors[i];
        if (a->Type == CmResourceTypeDeviceSpecific || b->Type == CmResourceTypeDeviceSpecific) break;
        if (a->Type == CmResourceTypeMemory && b->Type == CmResourceTypeMemory &&
            (ULONGLONG)a->u.Memory.Start.QuadPart == tag && a->u.Memory.Length == size &&
            b->u.Memory.Length == size && !(b->u.Memory.Start.QuadPart & 3))
            return MmMapIoSpaceEx(b->u.Memory.Start, size, access | PAGE_NOCACHE);
    }
    return NULL;
}
static volatile ULONG *MediaMapRegister(PCSTR property, PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated, ULONG access)
{
    SUNXI_DSD dsd;
    SUNXI_ARG arg;
    ULONGLONG tag = 0;
    if (!pdo || !NT_SUCCESS(SunxiEvaluateDsd(pdo, &dsd))) return NULL;
    if (NT_SUCCESS(SunxiProperty(dsd, property, &arg)) &&
        !NT_SUCCESS(SunxiInteger(arg, &tag))) tag = 0;
    ExFreePool(dsd);
    return MediaMapRange(tag, sizeof(ULONG), raw, translated, access);
}
#define MediaMapClock(key,pdo,raw,translated) MediaMapRegister(key,pdo,raw,translated,PAGE_READWRITE)

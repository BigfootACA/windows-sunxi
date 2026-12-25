/* SPDX-License-Identifier: GPL-2.0-only */
/* The few parts of the WDK that bus/pcie_kmdf.c uses, for test_pcie_card.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, BOOLEAN, KIRQL;
typedef uint16_t USHORT;
typedef uint32_t ULONG;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef size_t SIZE_T;
typedef union { struct { ULONG LowPart; LONG HighPart; }; LONGLONG QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef void *WDFDEVICE, *WDFDMAENABLER, *WDFCOMMONBUFFER, *WDFUSBDEVICE, *WDFUSBPIPE;
#define TRUE 1
#define FALSE 0
#define MAXULONG 0xffffffffu
#define _Use_decl_annotations_
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define C_ASSERT(e) _Static_assert(e, #e)
#define FIELD_OFFSET(t, m) ((LONG)offsetof(t, m))
#define NT_SUCCESS(status) ((status) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xc000009d)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_ADAPTER_HARDWARE_ERROR ((NTSTATUS)0xc00000c2)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xc0000182)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xc0000483)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_DEVICE_PROTOCOL_ERROR ((NTSTATUS)0xc0000186)
#define STATUS_INVALID_IMAGE_HASH ((NTSTATUS)0xc0000428)

#define RtlZeroMemory(p, n) memset(p, 0, n)
#define RtlSecureZeroMemory(p, n) memset(p, 0, n)
#define RtlCopyMemory(d, s, n) memcpy(d, s, n)
#define KeMemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define ReadAcquire(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define InterlockedExchange(p, v) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
#define InterlockedIncrement(p) __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST)
#define InterlockedOr(p, v) __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST)
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG value, LONG old)
{
    __atomic_compare_exchange_n(p, &old, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}

/* Where another processor, an interrupt or a slow thread may come in. */
void fake_passive(void);
#define PAGED_CODE() fake_passive()
typedef struct { int down, users; } EX_RUNDOWN_REF;
void ExInitializeRundownProtection(EX_RUNDOWN_REF *r);
void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r);
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r);
void ExReleaseRundownProtection(EX_RUNDOWN_REF *r);
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r);
typedef struct { int held; } KSPIN_LOCK;
#define KeInitializeSpinLock(l) ((l)->held = 0)
void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *irql);
void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL irql);

typedef struct KDPC KDPC, *PKDPC;
typedef VOID KDEFERRED_ROUTINE(PKDPC, PVOID, PVOID, PVOID);
struct KDPC { KDEFERRED_ROUTINE *routine; PVOID context; int queued; };
typedef struct { KDPC *dpc; ULONGLONG due; } KTIMER;
#define KeInitializeDpc(d, r, c) (*(d) = (KDPC){ r, c, 0 })
#define KeInitializeTimer(t) (*(t) = (KTIMER){ NULL, 0 })
BOOLEAN KeInsertQueueDpc(KDPC *d, PVOID a, PVOID b);
void KeFlushQueuedDpcs(void);
BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d);
BOOLEAN KeCancelTimer(KTIMER *t);
ULONGLONG KeQueryInterruptTime(void);
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *frequency);
void KeStallExecutionProcessor(ULONG us);
enum { KernelMode };
NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *interval);

#define POOL_FLAG_NON_PAGED 0x40
void *ExAllocatePool2(int flags, size_t size, ULONG tag);
void ExFreePoolWithTag(void *p, ULONG tag);

#define PCI_WHICHSPACE_CONFIG 0
typedef struct {
    USHORT Size, Version;
    PVOID Context;
    VOID (*InterfaceReference)(PVOID);
    VOID (*InterfaceDereference)(PVOID);
    ULONG (*SetBusData)(PVOID, ULONG, PVOID, ULONG, ULONG);
    ULONG (*GetBusData)(PVOID, ULONG, PVOID, ULONG, ULONG);
} BUS_INTERFACE_STANDARD;
typedef void *PINTERFACE;
extern const int GUID_BUS_INTERFACE_STANDARD;
typedef struct { UCHAR header[0x2c]; union { struct { USHORT SubVendorID; } type0; } u; } PCI_COMMON_CONFIG;
NTSTATUS WdfFdoQueryForInterface(WDFDEVICE d, const int *guid, PINTERFACE i, USHORT size, USHORT version, PVOID data);
ULONG READ_REGISTER_ULONG(volatile ULONG *r);
void WRITE_REGISTER_ULONG(volatile ULONG *r, ULONG v);
#define PAGE_READWRITE 4
#define PAGE_NOCACHE 0x200
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS a, SIZE_T size, ULONG protect);
void MmUnmapIoSpace(PVOID p, SIZE_T size);

enum { CmResourceTypeInterrupt = 2, CmResourceTypeMemory = 3 };
#define CM_RESOURCE_INTERRUPT_MESSAGE 2
typedef struct {
    UCHAR Type;
    USHORT Flags;
    union { struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory; } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct { ULONG count; CM_PARTIAL_RESOURCE_DESCRIPTOR d[8]; } resource_list, *WDFCMRESLIST;
#define WdfCmResourceListGetCount(l) ((l)->count)
#define WdfCmResourceListGetDescriptor(l, i) (&(l)->d[i])

typedef struct { size_t size; } WDF_OBJECT_ATTRIBUTES;
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, t) ((a)->size = sizeof(t))
typedef struct { void *context; } *WDFINTERRUPT;
typedef BOOLEAN EVT_WDF_INTERRUPT_ISR(WDFINTERRUPT, ULONG);
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(t, name) \
    static inline t *name(WDFINTERRUPT i) { return i->context; }
typedef struct {
    EVT_WDF_INTERRUPT_ISR *isr;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR InterruptRaw, InterruptTranslated;
} WDF_INTERRUPT_CONFIG;
#define WDF_INTERRUPT_CONFIG_INIT(c, i, d) (*(c) = (WDF_INTERRUPT_CONFIG){ i, d, NULL })
NTSTATUS WdfInterruptCreate(WDFDEVICE d, WDF_INTERRUPT_CONFIG *c, WDF_OBJECT_ATTRIBUTES *a, WDFINTERRUPT *i);
enum { WdfDmaProfileScatterGather = 1 };
typedef struct { int profile; size_t size; } WDF_DMA_ENABLER_CONFIG;
#define WDF_DMA_ENABLER_CONFIG_INIT(c, p, s) (*(c) = (WDF_DMA_ENABLER_CONFIG){ p, s })
NTSTATUS WdfDmaEnablerCreate(WDFDEVICE d, WDF_DMA_ENABLER_CONFIG *c, WDF_OBJECT_ATTRIBUTES *a, WDFDMAENABLER *e);
NTSTATUS WdfCommonBufferCreate(WDFDMAENABLER e, size_t size, WDF_OBJECT_ATTRIBUTES *a, WDFCOMMONBUFFER *b);
PHYSICAL_ADDRESS WdfCommonBufferGetAlignedLogicalAddress(WDFCOMMONBUFFER b);
PVOID WdfCommonBufferGetAlignedVirtualAddress(WDFCOMMONBUFFER b);
void WdfObjectDelete(void *object);

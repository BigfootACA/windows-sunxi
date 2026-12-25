/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The few parts of the WDK that bus/sdio_kmdf.c uses, for test_sdio_card.c and
 * test_sdio_stream.c; test_sdio_windows.c has most of it. The layout of packets
 * and arguments is only that of this test. */
#pragma once
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, BOOLEAN, KIRQL;
typedef uint16_t USHORT, WCHAR;
typedef uint32_t ULONG;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef union { LONGLONG QuadPart; } LARGE_INTEGER;
typedef void *PDEVICE_OBJECT, *WDFDEVICE, *WDFUSBDEVICE, *WDFUSBPIPE, *HANDLE, *WDFCMRESLIST;
#define TRUE 1
#define FALSE 0
#define _Use_decl_annotations_
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define C_ASSERT(e) _Static_assert(e, #e)
#define PAGE_SIZE 4096
#define PAGED_CODE() ((void)0)
#define NT_SUCCESS(status) ((status) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_DEVICE_PROTOCOL_ERROR ((NTSTATUS)0xc0000186)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xc0000206)
#define STATUS_INVALID_IMAGE_HASH ((NTSTATUS)0xc0000428)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xc0000483)
#define STATUS_NO_SUCH_DEVICE ((NTSTATUS)0xc000000e)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_NO_MEDIA_IN_DEVICE ((NTSTATUS)0xc0000013)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xc0000056)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009c)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xc000009d)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_DEVICE_DOES_NOT_EXIST ((NTSTATUS)0xc00000c0)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xc0000182)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)0xc0000185)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xc00002b6)

#define RtlZeroMemory(p, n) memset(p, 0, n)
#define RtlSecureZeroMemory(p, n) memset(p, 0, n)
#define RtlCopyMemory(d, s, n) memcpy(d, s, n)
#define InterlockedExchange(p, v) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
#define ReadAcquire(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)

typedef struct { int down, users; } EX_RUNDOWN_REF;
void ExInitializeRundownProtection(EX_RUNDOWN_REF *r);
void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r);
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r);
void ExReleaseRundownProtection(EX_RUNDOWN_REF *r);
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r);

#define POOL_FLAG_NON_PAGED 0x40
void *ExAllocatePool2(int flags, size_t size, ULONG tag);
void ExFreePoolWithTag(void *p, ULONG tag);
typedef struct { UCHAR *data; ULONG length; int built; } MDL, *PMDL;
PMDL IoAllocateMdl(void *data, ULONG length, int secondary, int quota, void *irp);
void MmBuildMdlForNonPagedPool(PMDL mdl);
void IoFreeMdl(PMDL mdl);
#define WdfDeviceWdmGetPhysicalDevice(d) (d)
#define WdfDeviceWdmGetAttachedDevice(d) (d)

#define SDBUS_INTERFACE_VERSION 0x101
#define SDBUS_INTTYPE_DEVICE 0
typedef VOID SDBUS_CALLBACK_ROUTINE(PVOID, ULONG);
typedef struct {
    USHORT Size, SdioFlags;
    PDEVICE_OBJECT TargetObject;
    BOOLEAN DeviceGeneratesInterrupts, CallbackAtDpcLevel;
    SDBUS_CALLBACK_ROUTINE *CallbackRoutine;
    PVOID CallbackRoutineContext;
} SDBUS_INTERFACE_PARAMETERS;
typedef struct {
    USHORT Size, Version;
    PVOID Context;
    VOID (*InterfaceReference)(PVOID);
    VOID (*InterfaceDereference)(PVOID);
    NTSTATUS (*InitializeInterface)(PVOID, SDBUS_INTERFACE_PARAMETERS *);
    NTSTATUS (*AcknowledgeInterrupt)(PVOID);
} SDBUS_INTERFACE_STANDARD;
typedef enum { SDP_FUNCTION_NUMBER = 3, SDP_FUNCTION_BLOCK_LENGTH = 10,
               SDP_FUNCTION_INT_ENABLE = 12 } SDBUS_PROPERTY;
enum { SDRF_GET_PROPERTY, SDRF_SET_PROPERTY, SDRF_DEVICE_COMMAND };
enum { SDCC_STANDARD };
enum { SDTD_READ = 1, SDTD_WRITE };
enum { SDTT_CMD_ONLY = 1, SDTT_SINGLE_BLOCK, SDTT_MULTI_BLOCK,
       SDTT_MULTI_BLOCK_NO_CMD12 };
enum { SDRT_5 = 7 };
enum { SDCMD_IO_RW_DIRECT = 52, SDCMD_IO_RW_EXTENDED = 53 };
typedef struct {
    int RequestFunction;
    ULONG_PTR Information;
    union { UCHAR AsUCHAR[16]; } ResponseData;
    UCHAR ResponseLength;
    struct {
        struct { SDBUS_PROPERTY Property; PVOID Buffer; ULONG Length; } GetSetProperty;
        struct {
            struct { int Cmd, CmdClass, TransferDirection, TransferType, ResponseType; } CmdDesc;
            ULONG Argument;
            PMDL Mdl;
            ULONG Length;
        } DeviceCommand;
    } Parameters;
} SDBUS_REQUEST_PACKET;
typedef struct { union { struct {
    ULONG Data:8, Reserved1:1, Address:17, Reserved2:1, ReadAfterWrite:1,
          Function:3, WriteToDevice:1;
} bits; ULONG AsULONG; } u; } SD_RW_DIRECT_ARGUMENT;
typedef struct { union { struct {
    ULONG Count:9, Address:17, OpCode:1, BlockMode:1, Function:3,
          WriteToDevice:1;
} bits; ULONG AsULONG; } u; } SD_RW_EXTENDED_ARGUMENT;
NTSTATUS SdBusOpenInterface(PDEVICE_OBJECT, SDBUS_INTERFACE_STANDARD *, USHORT, USHORT);
NTSTATUS SdBusSubmitRequest(PVOID, SDBUS_REQUEST_PACKET *);

/* ---- Threads, waits and time: test_sdio_windows.c ----------------------- */

extern int fake_fail_thread, fake_fail_timer; /* the next one */
extern int fake_threads, fake_timers;         /* that exist */
extern const char *fake_hardware_id;          /* '|' for the zeros in between */
/* Lets another thread come first, if there is something to do for it. */
void fake_rest(ULONG microseconds);

#define NT_ASSERT(e) do { if (!(e)) abort(); } while (0)
#define NT_VERIFY(e) NT_ASSERT(e)
typedef struct { pthread_mutex_t mutex; } KSPIN_LOCK;
void KeInitializeSpinLock(KSPIN_LOCK *l);
void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *irql);
void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL irql);
KIRQL KeGetCurrentIrql(void);

typedef struct { int kind, set; ULONGLONG due; } KEVENT;
typedef KEVENT *PEX_TIMER;
typedef struct fake_thread *PKTHREAD;
enum { SynchronizationEvent = 1, WaitAny = 1, Executive = 0, KernelMode = 0,
       IO_NO_INCREMENT = 0, EX_TIMER_HIGH_RESOLUTION = 4,
       LOW_REALTIME_PRIORITY = 16 };
void KeInitializeEvent(KEVENT *e, int type, BOOLEAN set);
LONG KeSetEvent(KEVENT *e, int increment, BOOLEAN wait);
#define STATUS_TIMEOUT 0x102
NTSTATUS KeWaitForSingleObject(PVOID object, int reason, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout);
NTSTATUS KeWaitForMultipleObjects(ULONG count, PVOID objects[], int type, int reason, int mode, BOOLEAN alertable, LARGE_INTEGER *timeout, PVOID blocks);
NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *interval);
void KeStallExecutionProcessor(ULONG microseconds);
ULONGLONG KeQueryInterruptTime(void);
PEX_TIMER ExAllocateTimer(PVOID callback, PVOID context, ULONG attributes);
BOOLEAN ExSetTimer(PEX_TIMER timer, LONGLONG due, LONGLONG period, PVOID parameters);
BOOLEAN ExDeleteTimer(PEX_TIMER timer, BOOLEAN cancel, BOOLEAN wait, PVOID parameters);

typedef VOID KSTART_ROUTINE(PVOID);
typedef struct { ULONG Attributes; } OBJECT_ATTRIBUTES;
#define OBJ_KERNEL_HANDLE 0x200
#define InitializeObjectAttributes(p, n, a, r, s) ((p)->Attributes = (a))
#define THREAD_ALL_ACCESS 0x1fffff
#define SYNCHRONIZE 0x100000
extern PVOID *PsThreadType;
NTSTATUS PsCreateSystemThread(HANDLE *handle, ULONG access, OBJECT_ATTRIBUTES *attributes, HANDLE process, PVOID client, KSTART_ROUTINE *routine, PVOID context);
NTSTATUS PsTerminateSystemThread(NTSTATUS status);
NTSTATUS ObReferenceObjectByHandle(HANDLE handle, ULONG access, PVOID type, int mode, PVOID *object, PVOID information);
void ObDereferenceObject(PVOID object);
NTSTATUS ZwClose(HANDLE handle);
PKTHREAD KeGetCurrentThread(void);
LONG KeSetPriorityThread(PKTHREAD thread, LONG priority);

enum { DevicePropertyHardwareID = 1 };
NTSTATUS WdfDeviceQueryProperty(WDFDEVICE device, int property, ULONG size, PVOID buffer, ULONG *length);

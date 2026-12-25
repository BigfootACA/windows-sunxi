#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the boot driver and of the loading in the Wi-Fi driver: the real
# boot.c, firmware.c, wire.c and chip/, with a stand-in for the WDK, on the
# simulated chip of test_chip.c. Then entry.c, which gives each device to one of the two.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for name in wdf usb usbdlib wdfusb bcrypt; do
    echo '#include "ntddk.h"' > "$tmp/$name.h"
done
cat > "$tmp/TraceLoggingProvider.h" <<'EOC'
#pragma once
/* The test sees the events. */
#define TRACELOGGING_DEFINE_PROVIDER(name, text, id) extern int name
#define TraceLoggingWrite(provider, name, ...) trace_event(name, __VA_ARGS__)
#define TraceLoggingString(value, name) trace_field(name, value, 0)
#define TraceLoggingNTStatus(value, name) trace_field(name, NULL, value)
#define TraceLoggingBoolean(value, name) trace_field(name, NULL, value)
#define TraceLoggingUInt32(value, name) trace_field(name, NULL, (int)(value))
#define TraceLoggingRegister(provider) ((void)0)
#define TraceLoggingUnregister(provider) ((void)0)
int trace_field(const char *name, const char *text, int number);
void trace_event(const char *name, ...);
EOC
cat > "$tmp/ntddk.h" <<'EOC'
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef void VOID, *PVOID, *HANDLE;
typedef int NTSTATUS;
typedef unsigned char UCHAR, BOOLEAN;
typedef uint16_t USHORT, WCHAR;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef const char *PCSTR;
typedef const wchar_t *PCWSTR; /* 16 bits, see the flags */
typedef unsigned long long ULONGLONG;
typedef union { long long QuadPart; } LARGE_INTEGER;
typedef struct { const WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { const UNICODE_STRING *Name; HANDLE Root; int Flags; } OBJECT_ATTRIBUTES;
typedef struct { ULONG Information; } IO_STATUS_BLOCK;
typedef struct { LARGE_INTEGER EndOfFile; } FILE_STANDARD_INFORMATION;
typedef void *WDFDEVICE, *WDFDRIVER, *WDFUSBDEVICE, *WDFUSBPIPE, *WDFKEY;
typedef void *WDFCMRESLIST, *PWDFDEVICE_INIT, *PDRIVER_OBJECT;
typedef void *WDFTIMER, *WDFMEMORY;
typedef int WDF_POWER_DEVICE_STATE;
typedef struct { ULONG Traits; } WDF_USB_DEVICE_INFORMATION;
typedef struct { USHORT idVendor, idProduct, bcdUSB; } USB_DEVICE_DESCRIPTOR;
typedef struct { int ExecutionLevel; void *ParentObject; } WDF_OBJECT_ATTRIBUTES;
typedef NTSTATUS PREPARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS RELEASE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef NTSTATUS INITIALIZE(PDRIVER_OBJECT, PUNICODE_STRING);
typedef VOID UNLOAD(WDFDRIVER);
typedef VOID TICK(WDFTIMER);
typedef struct { ADD *Add; UNLOAD *EvtDriverUnload; } WDF_DRIVER_CONFIG;
typedef struct { TICK *Tick; int AutomaticSerialization; } WDF_TIMER_CONFIG;
#define EVT_WDF_DEVICE_PREPARE_HARDWARE PREPARE
#define EVT_WDF_DEVICE_RELEASE_HARDWARE RELEASE
#define EVT_WDF_DEVICE_D0_ENTRY ENTRY
#define EVT_WDF_DEVICE_D0_EXIT ENTRY
#define EVT_WDF_DRIVER_DEVICE_ADD ADD
#define EVT_WDF_DRIVER_UNLOAD UNLOAD
#define EVT_WDF_TIMER TICK
#define DRIVER_INITIALIZE INITIALIZE
typedef struct {
    PREPARE *EvtDevicePrepareHardware;
    RELEASE *EvtDeviceReleaseHardware;
    ENTRY *EvtDeviceD0Entry, *EvtDeviceD0Exit;
} WDF_PNPPOWER_EVENT_CALLBACKS;

#define NT_SUCCESS(status) ((status) >= 0)
#define NT(value) ((NTSTATUS)(value))
#define STATUS_SUCCESS 0
#define STATUS_PENDING NT(0x103)
#define STATUS_UNSUCCESSFUL NT(0xC0000001)
#define STATUS_INVALID_PARAMETER NT(0xC000000D)
#define STATUS_END_OF_FILE NT(0xC0000011)
#define STATUS_BUFFER_TOO_SMALL NT(0xC0000023)
#define STATUS_OBJECT_NAME_NOT_FOUND NT(0xC0000034)
#define STATUS_OBJECT_PATH_NOT_FOUND NT(0xC000003A)
#define STATUS_SHARING_VIOLATION NT(0xC0000043)
#define STATUS_INVALID_IMAGE_FORMAT NT(0xC000007B)
#define STATUS_INSUFFICIENT_RESOURCES NT(0xC000009A)
#define STATUS_DEVICE_DATA_ERROR NT(0xC000009C)
#define STATUS_DEVICE_NOT_READY NT(0xC00000A3)
#define STATUS_IO_TIMEOUT NT(0xC00000B5)
#define STATUS_NOT_SUPPORTED NT(0xC00000BB)
#define STATUS_DEVICE_PROTOCOL_ERROR NT(0xC0000186)
#define STATUS_INVALID_BUFFER_SIZE NT(0xC0000206)
#define STATUS_INVALID_IMAGE_HASH NT(0xC0000428)
#define TRUE 1
#define FALSE 0
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define RtlCopyMemory memcpy
#define RtlZeroMemory(p, n) memset(p, 0, n)
#define RtlCompareMemory(a, b, n) (memcmp(a, b, n) ? 0 : (n))
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define InterlockedExchange(p, v) (*(p) = (v))
#define DECLARE_CONST_UNICODE_STRING(n, s) const UNICODE_STRING n = { s }
#define RtlInitUnicodeString(u, s) ((u)->Buffer = (s))
#define InitializeObjectAttributes(a, n, f, r, s) \
    ((a)->Name = (n), (a)->Root = (r), (a)->Flags = (f))
enum {
    OBJ_CASE_INSENSITIVE = 0x40, OBJ_KERNEL_HANDLE = 0x200,
    OBJ_DONT_REPARSE = 0x1000, FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2,
    FILE_SHARE_DELETE = 4, FILE_OPEN = 1, FILE_OPEN_IF = 3,
    FILE_DIRECTORY_FILE = 1, FILE_SYNCHRONOUS_IO_NONALERT = 0x20,
    FILE_NON_DIRECTORY_FILE = 0x40, SYNCHRONIZE = 0x100000,
    FILE_LIST_DIRECTORY = 1, FILE_TRAVERSE = 0x20,
    FILE_READ_DATA = 1, FILE_READ_ATTRIBUTES = 0x80, FILE_ATTRIBUTE_NORMAL = 0x80,
    FileStandardInformation = 5, POOL_FLAG_PAGED,
    POOL_FLAG_NON_PAGED, KernelMode, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
    DriverDirectoryImage, DevicePropertyHardwareID, PagedPool,
    DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
    DPFLTR_INFO_LEVEL, WdfExecutionLevelPassive, WdfDeviceFailedNoRestart,
    WDF_USB_DEVICE_TRAIT_AT_HIGH_SPEED = 4
};
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_NO_HANDLE NULL
#define BCRYPT_SHA256_ALG_HANDLE NULL
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type, name) \
    static type *name(WDFDEVICE device) { return device; } \
    extern const unsigned long context_size; \
    const unsigned long context_size = sizeof(type);
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(p) memset(p, 0, sizeof(*(p)))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(p, t) memset(p, 0, sizeof(*(p)))
#define WDF_OBJECT_ATTRIBUTES_INIT(p) memset(p, 0, sizeof(*(p)))
#define WDF_TIMER_CONFIG_INIT(p, f) \
    ((p)->Tick = (f), (p)->AutomaticSerialization = 1)
#define WDF_REL_TIMEOUT_IN_SEC(s) (-10000000LL * (s))
#define WDF_USB_DEVICE_INFORMATION_INIT(p) memset(p, 0, sizeof(*(p)))
#define WDF_DRIVER_CONFIG_INIT(p, add) ((p)->Add = (add))
#define WdfDeviceInitSetPnpPowerEventCallbacks(i, c) ((void)(i), (void)(c))
/* The test passes the memory of the device. */
#define WdfDeviceCreate(i, a, d) ((void)(a), *(d) = *(i), 0)
#define WdfDriverCreate(d, p, a, c, h) ((void)(d), (void)(p), (void)(c), 0)
#define WdfDeviceGetDriver(d) (d)
#define WdfDriverWdmGetDriverObject(d) (d)
#define WdfRegistryClose(k) ((void)(k))
INITIALIZE DriverEntry;
NTSTATUS WdfFdoInitAllocAndQueryProperty(PWDFDEVICE_INIT, int, int, void *, WDFMEMORY *);
void *WdfMemoryGetBuffer(WDFMEMORY, size_t *);
void WdfObjectDelete(void *);
void *ExAllocatePool2(int, size_t, ULONG);
void ExFreePool(void *);
void DbgPrintEx(int, int, const char *, ...);
ULONGLONG KeQueryInterruptTime(void);
void KeDelayExecutionThread(int, int, LARGE_INTEGER *);
NTSTATUS IoGetDriverDirectory(void *, int, int, HANDLE *);
NTSTATUS ZwCreateFile(HANDLE *, int, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *,
                      void *, int, int, int, int, void *, int);
NTSTATUS ZwQueryInformationFile(HANDLE, IO_STATUS_BLOCK *, void *, ULONG, int);
NTSTATUS ZwReadFile(HANDLE, void *, void *, void *, IO_STATUS_BLOCK *, void *,
                    ULONG, void *, void *);
NTSTATUS ZwClose(HANDLE);
NTSTATUS BCryptHash(void *, void *, ULONG, UCHAR *, ULONG, UCHAR *, ULONG);
NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE, int, int, void *, WDFKEY *);
NTSTATUS WdfRegistryQueryULong(WDFKEY, const UNICODE_STRING *, ULONG *);
void WdfUsbTargetDeviceGetDeviceDescriptor(WDFUSBDEVICE, USB_DEVICE_DESCRIPTOR *);
NTSTATUS WdfUsbTargetDeviceRetrieveInformation(WDFUSBDEVICE, WDF_USB_DEVICE_INFORMATION *);
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFTIMER *);
void WdfTimerStart(WDFTIMER, long long);
void WdfTimerStop(WDFTIMER, int);
WDFDEVICE WdfTimerGetParentObject(WDFTIMER);
void WdfDeviceSetFailed(WDFDEVICE, int);
EOC
flags=(-std=c11 -fshort-wchar -Wall -Wextra -Werror -O1 -g -I"$tmp" -I"$root"
    -fsanitize=address,undefined -fno-sanitize-recover=all)
for name in test_boot test_usb_chip; do
    "${CC:-cc}" "${flags[@]}" -Wno-unused-function -Wno-multichar \
        -o "$tmp/$name" \
        "$root/tests/$name.c" "$root/boot.c" "$root/firmware.c" \
        "$root/wire.c" "$root/chip/aic_load.c" \
        "$root/chip/aic_chip.c" "$root/chip/aic_dcdw.c"
    "$tmp/$name"
done
"${CC:-cc}" "${flags[@]}" -o "$tmp/test_entry" "$root/tests/test_entry.c" \
    "$root/entry.c" "$root/chip/aic_chip.c" "$root/chip/aic_dcdw.c"
"$tmp/test_entry"

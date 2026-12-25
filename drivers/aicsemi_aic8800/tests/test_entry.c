/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test: which half of the driver gets a device. Built by test_boot.sh. */
#include "entry.h"
#include <stdio.h>

static const WCHAR *ids;
static size_t ids_bytes;
static NTSTATUS query;
static int boots, wifis, events, freed;

NTSTATUS BootAdd(WDFDRIVER driver, PWDFDEVICE_INIT init) { (void)driver; (void)init; boots++; return 0; }
NTSTATUS AicWifiAdd(WDFDRIVER driver, PWDFDEVICE_INIT init) { (void)driver; (void)init; wifis++; return 0; }
VOID BootEvents(BOOLEAN on) { events += on ? 1 : -1; }
VOID AicWifiEvents(BOOLEAN on) { events += on ? 1 : -1; }
NTSTATUS WdfFdoInitAllocAndQueryProperty(PWDFDEVICE_INIT init, int property, int pool, void *attributes, WDFMEMORY *memory)
{
    (void)init; (void)attributes;
    if (property != DevicePropertyHardwareID || pool != PagedPool) abort();
    *memory = &ids;
    return query;
}
void *WdfMemoryGetBuffer(WDFMEMORY memory, size_t *bytes) { *bytes = ids_bytes; return *(void **)memory; }
void WdfObjectDelete(void *object) { if (object != &ids) abort(); freed++; }

ADD EntryAdd;
UNLOAD EntryUnload;

/* 'b' for the loader, 'w' for Wi-Fi. The bytes are copied, so that reading past them is found. */
#define GIVES(text, half) gives((const WCHAR *)(text), sizeof(text), half, __LINE__)
static void gives(const WCHAR *text, size_t bytes, char half, int line)
{
    WCHAR *copy = malloc(bytes);
    memcpy(copy, text, bytes);
    ids = copy;
    ids_bytes = bytes;
    boots = wifis = freed = 0;
    NTSTATUS status = EntryAdd(NULL, NULL);
    if (status || !freed || boots != (half == 'b') || wifis != (half == 'w')) {
        printf("line %d: boot %d, Wi-Fi %d, status %x\n", line, boots, wifis, (unsigned)status);
        exit(1);
    }
    free(copy);
}

int main(void)
{
    GIVES(L"USB\\VID_A69C&PID_8D80&REV_0100\0USB\\VID_A69C&PID_8D80\0", 'b');
    GIVES(L"usb\\vid_a69c&pid_8d80", 'b');
    GIVES(L"USB\\VID_A69C&PID_8D81&REV_0100&MI_02\0USB\\VID_A69C&PID_8D81&MI_02\0", 'w');
    GIVES(L"SD\\VID_C8A1&PID_0082\0", 'w');
    GIVES(L"USB\\VID_A69C&PID_FFFF\0", 'w');       /* not in the table */
    GIVES(L"ROOT\\USB\\VID_A69C&PID_8D80\0", 'w');  /* only at the start of an ID */
    GIVES(L"OTHER\0USB\\VID_A69C&PID_8D80\0", 'b');
    GIVES(L"USB\\VID_A69C&PID_8D8", 'w');            /* cut off */
    GIVES(L"USB\\VID_A69G&PID_8D80", 'w');
    GIVES(L"", 'w');
    query = STATUS_UNSUCCESSFUL;
    boots = wifis = 0;
    if (EntryAdd(NULL, NULL) != STATUS_UNSUCCESSFUL || boots || wifis) return 1;
    if (DriverEntry(NULL, NULL) || events != 2) return 1;
    EntryUnload(NULL);
    if (events) return 1;
    puts("entry: every device goes to its half of the driver");
    return 0;
}

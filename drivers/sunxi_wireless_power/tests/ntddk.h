/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdint.h>
#include <string.h>

typedef unsigned char BOOLEAN;
typedef unsigned short USHORT;
typedef uint64_t ULONGLONG;
typedef int32_t NTSTATUS;
typedef void *PVOID;

typedef struct {
    USHORT Size, Version;
    PVOID Context;
    void (*InterfaceReference)(PVOID);
    void (*InterfaceDereference)(PVOID);
} INTERFACE, *PINTERFACE;

#define FALSE 0
#define TRUE 1
#define PASSIVE_LEVEL 0
#define DISPATCH_LEVEL 2
#define STATUS_SUCCESS 0
#define STATUS_INVALID_DEVICE_STATE (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define STATUS_DEVICE_PROTOCOL_ERROR (-3)
#define STATUS_DEVICE_BUSY (-4)
#define STATUS_UNSUCCESSFUL (-5)
#define NT_SUCCESS(status) ((status) >= 0)
#define DEFINE_GUID(name, ...) extern const unsigned char name[16]
#define RtlZeroMemory(pointer, bytes) memset((pointer), 0, (bytes))

unsigned KeGetCurrentIrql(void);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include "sunxi_hotplug_snapshot.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SUNXI_HOTPLUG SUNXI_HOTPLUG;

enum {
    SUNXI_HOTPLUG_HDMI0_BYTE_REGS = 0x01,
    SUNXI_HOTPLUG_DDC_EXCLUSIVE = 0x02,
    SUNXI_HOTPLUG_DDC_RETAINED_D0 = 0x04,
    SUNXI_HOTPLUG_DDC_LOCAL_RESET = 0x08,
    SUNXI_HOTPLUG_HDMI_IRQ_MASKED = 0x10,
    SUNXI_HOTPLUG_REQUIRED_FLAGS = 0x1f
};

typedef struct {
    volatile UCHAR *registers;
    SIZE_T length;
    ULONG verified_flags;
} SUNXI_HOTPLUG_HANDOFF;

/* Runs on the passive worker. Do not stop the worker from its own callback.
   A status indication should use the caller's connector UID. */
typedef void (*SUNXI_HOTPLUG_CHANGED)(void *context, UINT64 generation, bool connected);

/* Caller retains the exclusive map and clocks until Stop returns. Serialize
   Start/Stop and drain external Snapshot callers before freeing the handle.
   The optional callback may run as soon as *out is published. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS SunxiHotplugStart(_Outptr_result_nullonfailure_ SUNXI_HOTPLUG **out,
                          _In_ const SUNXI_HOTPLUG_HANDOFF *handoff,
                          _In_opt_ SUNXI_HOTPLUG_CHANGED changed, _In_opt_ void *context);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS SunxiHotplugSnapshot(_Inout_ SUNXI_HOTPLUG *hotplug,
                             _Out_ SUNXI_HOTPLUG_SNAPSHOT *snapshot);

/* Acquire while the adapter's lifecycle lock still protects the handle.
   A referenced caller may wait for the already-running descriptor acquisition. */
_IRQL_requires_(PASSIVE_LEVEL)
BOOLEAN SunxiHotplugReference(_Inout_ SUNXI_HOTPLUG *hotplug);

_IRQL_requires_(PASSIVE_LEVEL)
void SunxiHotplugDereference(_Inout_ SUNXI_HOTPLUG *hotplug);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS SunxiHotplugReadDescriptor(_Inout_ SUNXI_HOTPLUG *hotplug,
    SIZE_T offset, SIZE_T length, _Out_writes_bytes_(length) void *buffer);

_IRQL_requires_(PASSIVE_LEVEL)
void SunxiHotplugStop(_In_ _Post_ptr_invalid_ SUNXI_HOTPLUG *hotplug);

#ifdef __cplusplus
}
#endif

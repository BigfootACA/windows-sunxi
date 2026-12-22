/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntifs.h>
#include "sunxi_hotplug_windows.h"
#include "sunxi_hotplug.h"

#define HP_TAG 'pHXS'
#define HP_POLL_INTERVAL_MS 50
#define HP_INITIAL_WAIT_MS 250
#define HP_DESCRIPTOR_WAIT_MS 3600

struct SUNXI_HOTPLUG {
    volatile UCHAR *registers;
    HANDLE thread;
    KEVENT start;
    KEVENT stop;
    KEVENT snapshot_changed;
    EX_RUNDOWN_REF queries;
    KSPIN_LOCK snapshot_lock;
    volatile LONG force_low;
    UINT64 revoked_generation;
    unsigned long long descriptor_generation;
    SUNXI_HOTPLUG_CHANGED changed;
    void *context;
    SUNXI_HOTPLUG_ENGINE engine;
    SUNXI_HOTPLUG_SNAPSHOT snapshot;
};

static volatile LONG64 epochs;

static uint8_t read_reg(void *context, unsigned offset)
{
    SUNXI_HOTPLUG *hotplug = context;
    if (offset == SUNXI_HDMI_PHY_STATUS && InterlockedExchange(&hotplug->force_low, 0))
        return 0;
    return READ_REGISTER_UCHAR(hotplug->registers + offset);
}

static void write_reg(void *context, unsigned offset, uint8_t value)
{
    SUNXI_HOTPLUG *hotplug = context;
    WRITE_REGISTER_UCHAR(hotplug->registers + offset, value);
}

static uint64_t clock_ms(void *context)
{
    UNREFERENCED_PARAMETER(context);
    ULONG64 qpc_timestamp;
    return KeQueryInterruptTimePrecise(&qpc_timestamp) / 10000;
}

static bool cancelled(void *context)
{
    SUNXI_HOTPLUG *hotplug = context;
    return KeReadStateEvent(&hotplug->stop) != 0;
}

static void wait_ms(void *context, unsigned milliseconds)
{
    SUNXI_HOTPLUG *hotplug = context;
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL * milliseconds;
    (void)KeWaitForSingleObject(&hotplug->stop, Executive, KernelMode, FALSE, &interval);
}

static void publish(void *context, const SUNXI_HOTPLUG_SNAPSHOT *snapshot)
{
    SUNXI_HOTPLUG *hotplug = context;
    KIRQL old_irql;
    KeAcquireSpinLock(&hotplug->snapshot_lock, &old_irql);
    if (snapshot->connected && snapshot->generation <= hotplug->revoked_generation) {
        KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
        return;
    }
    bool connection_changed = hotplug->snapshot.connected != snapshot->connected;
    hotplug->snapshot = *snapshot;
    KeSetEvent(&hotplug->snapshot_changed, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
    if (connection_changed && hotplug->changed && !cancelled(hotplug))
        hotplug->changed(hotplug->context, snapshot->generation, snapshot->connected);
}

static KSTART_ROUTINE poll_thread;
static void poll_thread(void *context)
{
    SUNXI_HOTPLUG *hotplug = context;
    SUNXI_HOTPLUG_IO io = {
        hotplug, read_reg, write_reg, clock_ms, cancelled, wait_ms, publish
    };

    (void)KeWaitForSingleObject(&hotplug->start, Executive, KernelMode, FALSE, NULL);
    while (!cancelled(hotplug)) {
        SunxiHotplugEnginePoll(&hotplug->engine, &io);
        wait_ms(hotplug, HP_POLL_INTERVAL_MS);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

_Use_decl_annotations_
NTSTATUS SunxiHotplugStart(SUNXI_HOTPLUG **out, const SUNXI_HOTPLUG_HANDOFF *handoff,
                          SUNXI_HOTPLUG_CHANGED changed, void *context)
{
    *out = NULL;
    if (!handoff->registers || handoff->length < SUNXI_HDMI_DDC_MIN_MMIO)
        return STATUS_INVALID_PARAMETER;
    if (handoff->verified_flags != SUNXI_HOTPLUG_REQUIRED_FLAGS)
        return STATUS_NOT_SUPPORTED;

    LONG64 epoch = InterlockedIncrement64(&epochs);
    if (epoch <= 0 || (uint64_t)epoch >= UINT32_MAX)
        return STATUS_INTEGER_OVERFLOW;

    SUNXI_HOTPLUG *hotplug = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*hotplug), HP_TAG);
    if (!hotplug)
        return STATUS_INSUFFICIENT_RESOURCES;
    hotplug->registers = handoff->registers;
    hotplug->changed = changed;
    hotplug->context = context;
    KeInitializeSpinLock(&hotplug->snapshot_lock);
    KeInitializeEvent(&hotplug->start, NotificationEvent, FALSE);
    KeInitializeEvent(&hotplug->stop, NotificationEvent, FALSE);
    KeInitializeEvent(&hotplug->snapshot_changed, NotificationEvent, FALSE);
    ExInitializeRundownProtection(&hotplug->queries);

    uint64_t base = (uint64_t)epoch << 32;
    SunxiHotplugEngineInit(&hotplug->engine, base, base + UINT32_MAX);
    hotplug->snapshot = hotplug->engine.snapshot;

    SUNXI_HOTPLUG_IO io = {
        hotplug, read_reg, write_reg, clock_ms, cancelled, wait_ms, publish
    };
    SunxiHotplugEnginePoll(&hotplug->engine, &io);
    if (hotplug->engine.unavailable) {
        ExFreePoolWithTag(hotplug, HP_TAG);
        return STATUS_DEVICE_NOT_READY;
    }
    bool initial_high = hotplug->engine.link.raw;
    KeClearEvent(&hotplug->snapshot_changed);

    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS status = PsCreateSystemThread(&hotplug->thread, SYNCHRONIZE, &attributes,
                                           NULL, NULL, poll_thread, hotplug);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(hotplug, HP_TAG);
        return status;
    }

    *out = hotplug;
    KeSetEvent(&hotplug->start, IO_NO_INCREMENT, FALSE);
    if (initial_high) {
        LARGE_INTEGER interval;
        interval.QuadPart = -10000LL * HP_INITIAL_WAIT_MS;
        (void)KeWaitForSingleObject(&hotplug->snapshot_changed, Executive,
                                    KernelMode, FALSE, &interval);
    }
    return STATUS_SUCCESS;
}

/* Called under snapshot_lock with a retained D0 mapping. Latch any observed
   low even if the pin rises again before the worker gets another timeslice. */
static void invalidate_if_lost(SUNXI_HOTPLUG *hotplug)
{
    if (!hotplug->snapshot.connected)
        return;

    UCHAR phy = READ_REGISTER_UCHAR(hotplug->registers + SUNXI_HDMI_PHY_STATUS);
    UCHAR mute = READ_REGISTER_UCHAR(hotplug->registers + SUNXI_HDMI_IH_MUTE);
    if (phy != UINT8_MAX && mute != UINT8_MAX && (mute & 3u) == 3u &&
        (phy & SUNXI_HDMI_PHY_HPD))
        return;

    hotplug->revoked_generation = hotplug->snapshot.generation;
    hotplug->descriptor_generation = 0;
    RtlZeroMemory(&hotplug->snapshot, sizeof(hotplug->snapshot));
    InterlockedExchange(&hotplug->force_low, 1);
    KeSetEvent(&hotplug->snapshot_changed, IO_NO_INCREMENT, FALSE);
}

_Use_decl_annotations_
NTSTATUS SunxiHotplugSnapshot(SUNXI_HOTPLUG *hotplug, SUNXI_HOTPLUG_SNAPSHOT *snapshot)
{
    KIRQL old_irql;
    KeAcquireSpinLock(&hotplug->snapshot_lock, &old_irql);
    if (cancelled(hotplug)) {
        RtlZeroMemory(snapshot, sizeof(*snapshot));
        KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
        return STATUS_DELETE_PENDING;
    }
    invalidate_if_lost(hotplug);
    *snapshot = hotplug->snapshot;
    KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN SunxiHotplugReference(SUNXI_HOTPLUG *hotplug)
{
    return ExAcquireRundownProtection(&hotplug->queries);
}

_Use_decl_annotations_
void SunxiHotplugDereference(SUNXI_HOTPLUG *hotplug)
{
    ExReleaseRundownProtection(&hotplug->queries);
}

_Use_decl_annotations_
NTSTATUS SunxiHotplugReadDescriptor(SUNXI_HOTPLUG *hotplug, SIZE_T offset,
                                    SIZE_T length, void *buffer)
{
    if (!buffer || !length)
        return STATUS_INVALID_PARAMETER;

    UCHAR data[SUNXI_EDID_BYTES];
    uint64_t start_ms = clock_ms(NULL);
    for (;;) {
        KIRQL old_irql;
        KeAcquireSpinLock(&hotplug->snapshot_lock, &old_irql);
        if (cancelled(hotplug)) {
            KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
            return STATUS_DEVICE_NOT_READY;
        }
        invalidate_if_lost(hotplug);
        enum SUNXI_EDID_RESULT result = SunxiHotplugTakeEdid(&hotplug->snapshot,
            &hotplug->descriptor_generation, offset, length, data);
        if (result == SunxiEdidPending)
            KeClearEvent(&hotplug->snapshot_changed);
        KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
        switch (result) {
        case SunxiEdidOk:
            if (cancelled(hotplug))
                return STATUS_DEVICE_NOT_READY;
            RtlCopyMemory(buffer, data, length);
            return STATUS_SUCCESS;
        case SunxiEdidEnd:
            return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
        case SunxiEdidInvalid:
            return STATUS_INVALID_PARAMETER;
        case SunxiEdidAbsent:
            return STATUS_MONITOR_NO_DESCRIPTOR;
        case SunxiEdidPending:
            break;
        }

        uint64_t elapsed = clock_ms(NULL) - start_ms;
        if (elapsed >= HP_DESCRIPTOR_WAIT_MS)
            return STATUS_MONITOR_NO_DESCRIPTOR;
        LARGE_INTEGER interval;
        interval.QuadPart = -10000LL * (LONGLONG)(HP_DESCRIPTOR_WAIT_MS - elapsed);
        if (KeWaitForSingleObject(&hotplug->snapshot_changed, Executive,
                                  KernelMode, FALSE, &interval) == STATUS_TIMEOUT)
            return STATUS_MONITOR_NO_DESCRIPTOR;
    }
}

_Use_decl_annotations_
void SunxiHotplugStop(SUNXI_HOTPLUG *hotplug)
{
    KeSetEvent(&hotplug->stop, IO_NO_INCREMENT, FALSE);
    /* The descriptor waiter clears this event under the snapshot lock. */
    KIRQL old_irql;
    KeAcquireSpinLock(&hotplug->snapshot_lock, &old_irql);
    KeSetEvent(&hotplug->snapshot_changed, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&hotplug->snapshot_lock, old_irql);
    ExWaitForRundownProtectionRelease(&hotplug->queries);
    (void)ZwWaitForSingleObject(hotplug->thread, FALSE, NULL);
    ZwClose(hotplug->thread);
    ExFreePoolWithTag(hotplug, HP_TAG);
}

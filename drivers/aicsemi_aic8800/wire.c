/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "aic_usb_transport.h"

static USHORT Le16(const UCHAR *p)
{
    return (USHORT)(p[0] | ((USHORT)p[1] << 8));
}
static VOID Store16(UCHAR *p, USHORT v)
{
    p[0] = (UCHAR)v;
    p[1] = (UCHAR)(v >> 8);
}
ULONG AicBuildCommand(UCHAR *frame, ULONG capacity, USHORT id, USHORT destination, const VOID *payload, USHORT length)
{
    ULONG size = 16u + length;
    if (length > 4095 - 12 || size > capacity || (length && !payload)) return 0;
    RtlZeroMemory(frame, 16);
    Store16(frame, (USHORT)(size - 4));
    frame[2] = 0x11;
    Store16(frame + 8, id);
    Store16(frame + 10, destination);
    Store16(frame + 12, 100); // Host task
    Store16(frame + 14, length);
    if (length) RtlCopyMemory(frame + 16, payload, length);
    return size;
}
NTSTATUS AicUsbCommand(AIC_USB *bus, USHORT id, USHORT destination, const VOID *payload, USHORT length)
{
    NTSTATUS status;
    ULONG size;
    UCHAR *frame = ExAllocatePool2(POOL_FLAG_NON_PAGED, 4095 + 4, 'cUiA');
    if (!frame) return STATUS_INSUFFICIENT_RESOURCES;
    size = AicBuildCommand(frame, 4095 + 4, id, destination, payload, length);
    status = size ? AicUsbWrite(bus, TRUE, frame, size) : STATUS_INVALID_PARAMETER;
    ExFreePool(frame);
    return status;
}
NTSTATUS AicParseEvent(const UCHAR *buf, ULONG available, AIC_EVENT *event, ULONG *consumed)
{
    ULONG body, size, padded;
    if (!buf || !event || !consumed) return STATUS_INVALID_PARAMETER;
    *consumed = 0;
    RtlZeroMemory(event,sizeof(*event));
    if (available < 4) return STATUS_BUFFER_TOO_SMALL;
    if ((buf[2] & 0x7f) != 0x11) return STATUS_NOT_SUPPORTED;
    body = Le16(buf);
    size = 4 + body;
    if (body < 12 || size > available) return STATUS_INVALID_BUFFER_SIZE;
    if (Le16(buf + 10) > body - 12) return STATUS_DEVICE_DATA_ERROR;
    padded = (size + 3) & ~3u;
    if (size != available && padded > available) return STATUS_INVALID_BUFFER_SIZE;
    event->Id = Le16(buf + 4);
    // Valid from the boot ROM only; the running firmware leaves garbage here.
    event->Destination = Le16(buf + 6);
    event->Source = Le16(buf + 8);
    event->Length = Le16(buf + 10);
    event->Payload = buf + 16;
    *consumed = size == available ? size : padded;
    return STATUS_SUCCESS;
}

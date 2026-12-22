/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// GPU KMD debug messages go to ETW (TraceLogging provider WindowsSunxi.Driver
// {683e834b-e81c-4186-9817-3345f4de2081}, event "GpuLog", field "Message")
// instead of DbgPrintEx: with KDNET attached every DbgPrint is sent to the
// debugger synchronously and slows the board down. Callable at
// IRQL <= DISPATCH_LEVEL; narrow-string format specifiers only.
#include <ntddk.h>
#include <ntstrsafe.h>
#include "../../../lib/sunxi_common/sunxi_log.h"

static inline void SunxiGpuLog(_Printf_format_string_ const char *format, ...)
{
    if (!TraceLoggingProviderEnabled(SunxiTrace, 0, 0))
        return;
    char buffer[256];
    va_list args;
    va_start(args, format);
    (void)RtlStringCbVPrintfA(buffer, sizeof(buffer), format, args);
    va_end(args);
    TraceLoggingWrite(SunxiTrace, "GpuLog", TraceLoggingString(buffer, "Message"));
}

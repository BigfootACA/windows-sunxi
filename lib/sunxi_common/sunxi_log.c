/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_log.h"
TRACELOGGING_DEFINE_PROVIDER(SunxiTrace, "WindowsSunxi.Driver",
    (0x683e834b,0xe81c,0x4186,0x98,0x17,0x33,0x45,0xf4,0xde,0x20,0x81));
NTSTATUS SunxiLogRegister(VOID) { return TraceLoggingRegister(SunxiTrace); }
VOID SunxiLogUnregister(VOID) { TraceLoggingUnregister(SunxiTrace); }

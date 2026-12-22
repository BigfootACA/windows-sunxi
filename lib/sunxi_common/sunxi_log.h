/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <TraceLoggingProvider.h>
TRACELOGGING_DECLARE_PROVIDER(SunxiTrace);
// DriverEntry/unload at PASSIVE_LEVEL. Each driver image registers its own instance.
NTSTATUS SunxiLogRegister(VOID);
VOID SunxiLogUnregister(VOID);
#define WPP_CONTROL_GUIDS WPP_DEFINE_CONTROL_GUID(SunxiControl,(ab2a84a6,103e,4ca2,acaa,9e262c3113a5),WPP_DEFINE_BIT(SUNXI_DRIVER))
#define SunxiLogBinding(compatible, version) TraceLoggingWrite(SunxiTrace,"DeviceBinding",TraceLoggingString(compatible,"Compatible"),TraceLoggingUInt64(version,"InterfaceVersion"))

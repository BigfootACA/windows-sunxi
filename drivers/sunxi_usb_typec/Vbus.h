/* SPDX-License-Identifier: GPL-2.0-or-later */
/*++

Module Name:

    Vbus.h

Abstract:

    Source VBUS through an external load switch. The TCPC (ET7304 on the A7Z)
    has no source path of its own; the board gates a 5 V switch with a GPIO
    that the firmware describes as the first GpioIo (OutputOnly) in _CRS.

Environment:

    Kernel-mode Driver Framework

--*/

#pragma once

// PASSIVE_LEVEL. Finds the GpioIo; absent means "cannot source VBUS".
NTSTATUS VbusInitialize(_In_ PDEVICE_CONTEXT DeviceContext, _In_ WDFCMRESLIST ResourcesTranslated);

// PASSIVE_LEVEL. Opens the GPIO target and drives the switch off.
NTSTATUS VbusOpen(_In_ PDEVICE_CONTEXT DeviceContext);

// PASSIVE_LEVEL. Drives the switch; updates DeviceContext->VbusSourcing.
NTSTATUS VbusSet(_In_ PDEVICE_CONTEXT DeviceContext, _In_ BOOLEAN On);

// PASSIVE_LEVEL. Switch off, then close the target.
VOID VbusClose(_In_ PDEVICE_CONTEXT DeviceContext);

// Any IRQL. TRUE when the switch exists.
inline BOOLEAN VbusAvailable(_In_ PDEVICE_CONTEXT DeviceContext)
{
    return DeviceContext->VbusConnectionId.QuadPart != 0;
}

// Any IRQL. TRUE when the external VBUS source switch is driven on.
inline BOOLEAN VbusIsSourcing(_In_ PDEVICE_CONTEXT DeviceContext)
{
    return InterlockedCompareExchange(&DeviceContext->VbusSourcing, 0, 0) != 0;
}

EVT_WDF_WORKITEM EvtWorkItemSetVbusCommand;

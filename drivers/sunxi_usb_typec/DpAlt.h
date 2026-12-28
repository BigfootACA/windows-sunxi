/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * USB-C DisplayPort Alternate Mode provider: publishes GUID_SUNXI_DP_ALT_INTERFACE
 * (sunxi_dp_alt_interface.h) for sunxi_gpu's DP pipeline and turns UcmTcpciCx's
 * alternate-mode notifications into SUNXI_DP_ALT_STATE updates.
 *
 * UcmTcpciCx runs USB PD and the DisplayPort VDMs (Discover / Enter Mode /
 * DP Configure / Status Update) itself and tells the client through
 * IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED / _EXITED,
 * _DISPLAYPORT_CONFIGURED, _DISPLAYPORT_HPD_STATUS_CHANGED and
 * _DISPLAYPORT_DISPLAY_OUT_STATUS_CHANGED. Callbacks to the consumer run at
 * PASSIVE_LEVEL from a work item, whatever IRQL the IOCTL arrived at.
 *
 * On a role-locked port (Passive) no IOCTL arrives and the state stays
 * PinAssignment = SunxiDpAltPinNone, HpdHigh = FALSE, as the ABI requires.
 */

/* EvtDeviceAdd, after WdfDeviceCreate: interface, locks, work item. */
NTSTATUS DpAltCreate(_In_ WDFDEVICE Device);

/* IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_CONTROL, TCPC Control: plug orientation (0 CC1, 1 CC2). */
VOID DpAltSetPlugOrientation(_In_ WDFDEVICE Device, _In_ BOOLEAN Cc2);

/* True for the five alternate-mode IOCTLs. */
BOOLEAN DpAltIsIoctl(_In_ ULONG IoControlCode);

/* Handles one of them and completes the request. */
VOID DpAltHandleIoctl(_In_ WDFREQUEST Request, _In_ WDFDEVICE Device, _In_ ULONG IoControlCode);

/* Port stopped (D0Exit / port controller stop): safe state, consumers told. */
VOID DpAltReset(_In_ WDFDEVICE Device);

/* PASSIVE_LEVEL. Waits for any queued notification callback to finish. */
VOID DpAltFlush(_In_ WDFDEVICE Device);

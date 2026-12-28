/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>

/* G2D clock levels for sunxi_g2d (g2d_clock.c). Attach at every START (raw /
 * translated: the PEP's resources); QueryInterface answers
 * GUID_SUNXI_G2D_CLOCK_INTERFACE, STATUS_NOT_SUPPORTED for anything else. */
VOID G2dClockInitialize(VOID);
VOID G2dClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated);
VOID G2dClockDetach(VOID);
NTSTATUS G2dClockQueryInterface(PIO_STACK_LOCATION stack);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
VOID PepNpuClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated);
VOID PepNpuClockDetach(VOID);
NTSTATUS PepNpuClockQuery(PIO_STACK_LOCATION stack);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
VOID PepVeClockAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated);
VOID PepVeClockDetach(VOID);
NTSTATUS PepVeClockQuery(PIO_STACK_LOCATION stack);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
enum { DmcLittle, DmcBig, DmcVe, DmcNpu, DmcGpu, DmcVeDec, DmcClients };
VOID DmcAttach(PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated);
VOID DmcDetach(BOOLEAN surprise);
VOID DmcInitialize(VOID);
VOID DmcVote(ULONG client, ULONG level, ULONG maximum);
BOOLEAN DmcParameter(PCWSTR name,ULONG *value);

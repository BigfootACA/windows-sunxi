/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <pepfx.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "clock_gate.h"

#define MAX_PATH_CHARS 128
#define MAX_DEVICES 64

typedef struct {
    PCWSTR Path;
    PCSTR HardwareId;
    PCSTR ResourceId;
    ULONG Uid;
    ULONG Address;
    ULONG GateBit;
    ULONG RequiredBits;
    const GUID *Component;
    const GUID *EnrollControl;
    const GUID *DisarmControl;
    const GUID *FaultControl;
    ULONGLONG F1Latency;
    ULONGLONG F1Residency;
    ULONG Mode;                 /* SUNXI_GATE_MODE_*; 0 (Fx) for the PWM rows */
} GATE_PROFILE;

/* Fx: component F1 under the PWM power-control contract (pep_pwm2_contract.h).
   Dx: no driver contract; the bus gate follows the device D-state (off after
   D3 completes, restored and verified before D0 starts). Component, control
   GUIDs and F1 limits are unused (NULL / 0) for Dx rows. */
#define SUNXI_GATE_MODE_FX 0u
#define SUNXI_GATE_MODE_DX 1u
#define SUNXI_GATE_FSTATES(profile) ((profile)->Mode == SUNXI_GATE_MODE_DX ? 1u : 2u)

typedef enum {
    SunxiD0ProofUnavailable,
    SunxiD0ProofPending,
    SunxiD0ProofClient
} SUNXI_D0_PROOF_STATE;

typedef struct {
    WCHAR Path[MAX_PATH_CHARS];
    ULONG Components;
    const GATE_PROFILE *Profile;
    BOOLEAN Prepared;
    BOOLEAN ControlReceived;
    BOOLEAN FaultWorkerRequested;
    BOOLEAN D0ExitPending;
    SUNXI_D0_PROOF_STATE D0Proof;
    PEPHANDLE Token;
    POHANDLE KernelHandle;
    SUNXI_GATE_STATE Gate;
    PULONG Clock;               /* mapped profile word; NULL until START maps it or after detach */
    PEP_WORK_INFORMATION *RestoreInfo;
    PEP_WORK_INFORMATION *FaultInfo;
} MANAGED_DEVICE;

typedef struct {
    ULONG Count;
    MANAGED_DEVICE Items[MAX_DEVICES];
} DEVICE_TABLE;

NTSTATUS ParseDevs(SUNXI_DSD output, DEVICE_TABLE *table);
NTSTATUS ParseDev2(SUNXI_DSD output, DEVICE_TABLE *table);
BOOLEAN CanonicalPath(PCUNICODE_STRING input, WCHAR *output);
VOID PepInitialize(VOID);
NTSTATUS StartPep(PDEVICE_OBJECT fdo, PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw,
    PCM_RESOURCE_LIST translated, _Out_ PBOOLEAN registered);
NTSTATUS CanQuiescePep(void);
NTSTATUS QuiescePep(BOOLEAN surprise, BOOLEAN detach);
NTSTATUS RestartPep(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated);

/* START diagnostics: System event dump words = step, NTSTATUS, count, length, first type, first data length. */
VOID PepStartFailure(PDEVICE_OBJECT Device, ULONG Step, NTSTATUS Status, const ULONG Shape[4]);

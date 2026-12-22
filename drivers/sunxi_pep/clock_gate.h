/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#define SUNXI_GATE_WIDTH 4u

typedef struct {
    void *Context;
    unsigned GateBit;
    unsigned RequiredBits;
    unsigned (*Read)(void *);
    void (*Write)(void *, unsigned);
} SUNXI_GATE_IO;

typedef enum {
    SunxiGateUnchanged,
    SunxiGateComplete,
    SunxiGateRefused,
    SunxiGateRecover,
    SunxiGateFault
} SUNXI_GATE_RESULT;

typedef struct {
    int D0;
    int Started;
    int Enrolled;
    int Blocked;
    int OwnsOff;
    int RestorePending;
    int FaultPending;
    int FaultIssued;
    int Faulted;
} SUNXI_GATE_STATE;

/* Callers serialize and keep the authorized register accessible. */
SUNXI_GATE_RESULT PepGateTransition(SUNXI_GATE_STATE *, const SUNXI_GATE_IO *,
                                  unsigned Fx, int DriverNotified);
SUNXI_GATE_RESULT PepGateRestore(SUNXI_GATE_STATE *, const SUNXI_GATE_IO *);
/* D-state profile: clear the bus gate once the device completed D3 (no
   function-driver contract; the device itself is quiescent in Dx). */
SUNXI_GATE_RESULT PepGateDxOff(SUNXI_GATE_STATE *, const SUNXI_GATE_IO *);

typedef enum {
    SunxiGateNoWork,
    SunxiGateIdleComplete,
    SunxiGateClockFault
} SUNXI_GATE_WORK;

int PepGateQueueRestore(SUNXI_GATE_STATE *);
int PepGateQueueFault(SUNXI_GATE_STATE *);
SUNXI_GATE_WORK PepGateNextWork(SUNXI_GATE_STATE *, const SUNXI_GATE_IO *);
void PepGateRetire(SUNXI_GATE_STATE *);

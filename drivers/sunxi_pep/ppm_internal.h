/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ppm.h"

typedef struct {
    PCSTR Name;
    ULONG CpuCount;
    ULONG Uids[PPM_MAX_CPUS];
    ULONG OppCount;                 /* ascending, P = 0 only */
    ULONG Mhz[PPM_MAX_OPPS];
    UCHAR N[PPM_MAX_OPPS];
    ULONG BootMhz;
    KSPIN_LOCK Lock;
    KTIMER Timer;
    KDPC Dpc;
    LONG PendingOpp;                /* -1 when nothing waits */
    ULONG Retries;
    ULONG CurrentOpp;
    ULONG Requests, Writes, Deferred, Faults;
    /* Voltage scaling (vreg.inc). Uv[] all zero = no voltage data, never clamped. */
    ULONG Uv[PPM_MAX_OPPS];
    ULONG Rail;                     /* index into the vreg rail table */
    ULONG Desired;                  /* last OPP Windows asked for, before the rail clamp */
} PPM_DOMAIN;

extern PPM_DOMAIN Domains[PPM_DOMAINS];

VOID PpmInitCpus(VOID);
VOID PpmRequest(ULONG d, ULONG opp);
ULONG PpmSelectOpp(const PPM_DOMAIN *dom, ULONG minimum, ULONG maximum, ULONG desired);

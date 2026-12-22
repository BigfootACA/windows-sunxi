/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "windows_backend.h"
#include "witness.h"

typedef struct {
    MODE_WINDOWS_MMIO *mmio;
    void *owner;
    BOOLEAN (*still_authorized)(void *,UINT64);
} MODE_WINDOWS_WITNESS;
/* Caller serializes with modeset and power teardown for ticket lifetime. */
_IRQL_requires_(PASSIVE_LEVEL)
BOOLEAN ModeWitnessInitialize(MODE_WINDOWS_WITNESS *,struct witness_io *);

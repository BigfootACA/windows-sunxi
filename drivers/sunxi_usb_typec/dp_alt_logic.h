/* SPDX-License-Identifier: MIT */
/*
 * Portable USB-C DisplayPort Alternate Mode state machine and callback slot
 * registry shared between DpAlt.cpp (KMDF) and host unit tests.
 */
#pragma once

#ifndef SUNXI_TYPEC_PORTABLE_TYPES_DEFINED
#define SUNXI_TYPEC_PORTABLE_TYPES_DEFINED
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  TYPEC_U8;
typedef UINT16 TYPEC_U16;
typedef UINT32 TYPEC_U32;
typedef INT32  TYPEC_I32;
typedef SIZE_T TYPEC_SIZE;
#else
#include <stddef.h>
#include <stdint.h>
typedef uint8_t  TYPEC_U8;
typedef uint16_t TYPEC_U16;
typedef uint32_t TYPEC_U32;
typedef int32_t  TYPEC_I32;
typedef size_t   TYPEC_SIZE;
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DPALT_SVID_DISPLAYPORT  0xFF01u
#define DPALT_MAX_CALLBACKS     2u

/* Values mirror SUNXI_DP_ALT_ORIENTATION in sunxi_dp_alt_interface.h. */
typedef enum _DPALT_ORIENTATION {
    DpAltOrientationNone    = 0,
    DpAltOrientationNormal  = 1,
    DpAltOrientationReverse = 2,
} DPALT_ORIENTATION;

/* Values mirror SUNXI_DP_ALT_PIN_ASSIGNMENT in sunxi_dp_alt_interface.h. */
typedef enum _DPALT_PIN {
    DpAltPinNone = 0,
    DpAltPinC    = 1,
    DpAltPinD    = 2,
    DpAltPinE    = 3,
    DpAltPinF    = 4,
} DPALT_PIN;

/* Portable representation of SUNXI_DP_ALT_STATE fields. */
typedef struct _DPALT_LOGIC_STATE {
    DPALT_ORIENTATION Orientation;
    DPALT_PIN         PinAssignment;
    TYPEC_U8          HpdHigh;
    TYPEC_U8          HpdIrq;
    TYPEC_U8          MultiFunction;
} DPALT_LOGIC_STATE;

typedef struct _DPALT_STATE_MACHINE {
    DPALT_LOGIC_STATE State;
    TYPEC_U8          Cc2;
    TYPEC_U8          Entered;
} DPALT_STATE_MACHINE;

typedef enum _DPALT_CB_STATUS {
    DpAltCbOk = 0,
    DpAltCbInvalid,
    DpAltCbDuplicate,
    DpAltCbFull,
} DPALT_CB_STATUS;

typedef struct _DPALT_CB_SLOT {
    void *Callback;
    void *Context;
} DPALT_CB_SLOT;

typedef struct _DPALT_CB_TABLE {
    DPALT_CB_SLOT Slots[DPALT_MAX_CALLBACKS];
} DPALT_CB_TABLE;

void DpAltSmInit(DPALT_STATE_MACHINE *sm);

/* Returns 1 if consumers should be notified, 0 otherwise. */
int DpAltSmSetPlugOrientation(DPALT_STATE_MACHINE *sm, int cc2);
int DpAltSmAltModeEntered(DPALT_STATE_MACHINE *sm, TYPEC_U16 svid);
int DpAltSmAltModeExited(DPALT_STATE_MACHINE *sm, TYPEC_U16 svid);
int DpAltSmDisplayPortConfigured(DPALT_STATE_MACHINE *sm, DPALT_PIN pin);
int DpAltSmHpdStatusChanged(DPALT_STATE_MACHINE *sm, int hpdHigh);
int DpAltSmDisplayOutStatusChanged(DPALT_STATE_MACHINE *sm, int displayOutOn, DPALT_PIN pin);
int DpAltSmReset(DPALT_STATE_MACHINE *sm);

int DpAltSmIsMultiFunction(DPALT_PIN pin);

void DpAltCbInit(DPALT_CB_TABLE *table);
DPALT_CB_STATUS DpAltCbRegister(DPALT_CB_TABLE *table, void *callback, void *context);
int DpAltCbUnregister(DPALT_CB_TABLE *table, void *callback, void *context);

#ifdef __cplusplus
}
#endif

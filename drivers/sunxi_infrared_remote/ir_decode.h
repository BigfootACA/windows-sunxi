/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "ir_rx.h"
#include "ir_request.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SunxiIrProtoUnknown = 0u,
    SunxiIrProtoNec     = 1u,
    SunxiIrProtoNecExt  = 2u,
    SunxiIrProtoRc5     = 3u
} SUNXI_IR_PROTOCOL;

typedef struct {
    uint32_t Protocol; /* SUNXI_IR_PROTOCOL */
    uint32_t Address;  /* 8-bit or 16-bit address */
    uint32_t Command;  /* 8-bit command code */
    uint32_t Repeat;   /* 1 if NEC repeat frame */
    uint32_t Scancode; /* canonical packed scancode */
} SUNXI_IR_KEY_EVENT;

/* Decode raw pulse/space runs into a structured NEC / NEC-ext / RC5 key event. */
bool SunxiIrDecodeRuns(
    const SUNXI_IR_RX_PROFILE *profile,
    const SUNXI_IR_RX_RUN *runs,
    uint32_t runCount,
    SUNXI_IR_KEY_EVENT *outEvent);

/* Encode a standard 8-bit address + 8-bit command NEC frame into IR_SEGMENT array.
 * Returns number of segments written (67), or 0 if capacity < 67. */
uint32_t SunxiIrEncodeNec(
    uint8_t address,
    uint8_t command,
    IR_SEGMENT *outSegments,
    uint32_t capacity);

#ifdef __cplusplus
}
#endif

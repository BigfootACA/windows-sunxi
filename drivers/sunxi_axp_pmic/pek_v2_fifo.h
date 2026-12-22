/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_PEK_V2_FIFO_H
#define SUNXI_PEK_V2_FIFO_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT64 PEK_V2_U64;
typedef UINT32 PEK_V2_U32;
#else
#include <stdint.h>
typedef uint64_t PEK_V2_U64;
typedef uint32_t PEK_V2_U32;
#endif
#define PEK_V2_VERSION 2u
#define PEK_V2_FIFO_CAPACITY 64u
typedef struct { PEK_V2_U64 Epoch, Sequence; PEK_V2_U32 Pressed, Reserved; } PEK_V2_EVENT;
typedef enum { PekV2Ok, PekV2Empty, PekV2Stopped, PekV2Gap, PekV2Invalid, PekV2Exhausted } PEK_V2_RESULT;
typedef struct { PEK_V2_EVENT Items[PEK_V2_FIFO_CAPACITY]; PEK_V2_U64 Epoch, Sequence; PEK_V2_U32 Head, Count, Active, Gap; } PEK_V2_FIFO;
/* Caller serializes all operations, including request matching and teardown. */
PEK_V2_RESULT PekV2Begin(PEK_V2_FIFO *, PEK_V2_U64 epoch);
PEK_V2_RESULT PekV2Push(PEK_V2_FIFO *, PEK_V2_U32 pressed);
PEK_V2_RESULT PekV2Take(PEK_V2_FIFO *, PEK_V2_EVENT *event);
void PekV2Stop(PEK_V2_FIFO *);
#endif

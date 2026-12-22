/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef BOOLEAN bool;
typedef UINT8 uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#define true TRUE
#define false FALSE
#ifndef UINT64_C
#define UINT64_C(n) n##ULL
#endif
#ifndef UINT32_MAX
#define UINT32_MAX MAXULONG
#endif
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

struct timing {
    uint32_t hz, width, hfront, hsync, hback, height, vfront, vsync, vback, flags, vic;
};
struct scanout {
    uint64_t address, capacity;
    uint32_t pitch;
    bool reserved_wc, exclusive, contiguous, xrgb8888;
};
enum disposition { invalid_timing, unsupported_clock, sink_unconfirmed,
    invalid_surface, replacement_required, same_mode, switch_candidate };
struct mode_plan {
    uint32_t htotal, vtotal, wrapper_n, wrapper_p;
    uint64_t scanout_bytes;
};
enum disposition plan_mode(const struct timing *current,const struct timing *desired,
    const struct timing *sink,size_t count,uint32_t reference_hz,
    const struct scanout *surface,struct mode_plan *out);

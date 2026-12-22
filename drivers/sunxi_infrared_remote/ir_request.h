/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_IR_REQUEST_H
#define SUNXI_IR_REQUEST_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef SIZE_T size_t;
#ifndef UINT32_MAX
#define UINT32_MAX 0xFFFFFFFFu
#endif
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#else
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#endif
typedef struct { bool mark; uint32_t duration_us; } IR_SEGMENT;
typedef struct { bool verified; uint32_t carrier_min_hz,carrier_max_hz,duty_min_permille,duty_max_permille,max_segment_us,max_mark_us; uint64_t max_total_us,max_marks_us; size_t max_segments; } IR_CAPS;
bool IrValidate(const IR_CAPS *caps,uint32_t carrier_hz,uint32_t duty_permille,const IR_SEGMENT *segments,size_t count,uint64_t *total_us);
#endif

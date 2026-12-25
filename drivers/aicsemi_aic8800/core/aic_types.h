/* SPDX-License-Identifier: GPL-2.0-only */
/* Fixed-width types for code shared by the driver and the host tests. */
#pragma once
#include <stddef.h>
#ifdef _KERNEL_MODE
/* The WDK has no stdint.h; the compiler's user-mode one conflicts with it. */
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
#else
#include <stdint.h>
#endif

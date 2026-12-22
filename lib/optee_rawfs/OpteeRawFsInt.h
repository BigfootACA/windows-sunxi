/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Fixed-width integers for OpteeRawFs. A Windows kernel driver build (MSVC,
 * _KERNEL_MODE) cannot include <stdint.h>: it pulls in the user-mode
 * vcruntime.h, whose macros collide with the WDK kernel CRT. Elsewhere this
 * is just <stdint.h>.
 */
#ifndef OPTEE_RAWFS_INT_H_
#define OPTEE_RAWFS_INT_H_

#if defined(_MSC_VER) && defined(_KERNEL_MODE)
typedef unsigned __int8  uint8_t;
typedef unsigned __int16 uint16_t;
typedef unsigned __int32 uint32_t;
typedef unsigned __int64 uint64_t;
typedef __int32          int32_t;
#ifndef UINT32_MAX
#define UINT32_MAX 0xFFFFFFFFu
#endif
#else
#include <stdint.h>
#endif

#endif

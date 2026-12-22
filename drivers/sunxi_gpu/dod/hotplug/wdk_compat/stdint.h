/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/* Project-local, minimal types for the portable EDID sources. The WDK KM CRT
   has no stdint.h and the user-mode VC vcruntime header conflicts with it. */
typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;

#define UINT8_MAX 255u
#define UINT32_MAX 4294967295u
#define UINT64_MAX 18446744073709551615ull

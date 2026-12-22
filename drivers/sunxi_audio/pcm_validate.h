/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_SPDIF_PCM_VALIDATE_H
#define SUNXI_SPDIF_PCM_VALIDATE_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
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
#endif
typedef struct { uint32_t rate,channels,container_bits,valid_bits; uint64_t clock_hz,buffer_bytes; bool pcm,clock_owned,dma_owned,link_verified; } SPDIF_PCM;
bool SpdifValidate(const SPDIF_PCM *format,uint32_t *divider,uint64_t *frames);
#endif

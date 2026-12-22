/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_BLIT_VALIDATE_H
#define SUNXI_BLIT_VALIDATE_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef BOOLEAN bool;
#ifndef true
#define true TRUE
#define false FALSE
#endif
#else
#include <stdint.h>
#include <stdbool.h>
#endif
enum BLIT_FORMAT { BLIT_BGRA8=1, BLIT_RGB565=2 };
typedef struct { const void *backing; uint64_t bytes,offset; uint32_t width,height,stride,format; } BLIT_BUFFER;
typedef struct { uint32_t x,y,width,height; } BLIT_RECT;
typedef struct { BLIT_BUFFER src,dst; BLIT_RECT source,destination; uint32_t flags; } BLIT_REQUEST;
bool BlitValidate(const BLIT_REQUEST *request);
#endif

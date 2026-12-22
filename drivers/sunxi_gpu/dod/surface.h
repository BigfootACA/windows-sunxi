/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#ifdef SUNXI_WDM
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef int int32_t;
typedef unsigned char uint8_t;
#else
#include <stddef.h>
#include <stdint.h>
#endif
typedef struct {uint32_t width,height,pitch;} DOD_LAYOUT;
typedef struct {int32_t left,top,right,bottom;} DOD_RECT;
typedef int (*DOD_CANCEL)(void *context);
enum {DodOk,DodInvalid,DodCancelled};
int DodCanUseGop(int render,int modeset,uint64_t base,DOD_LAYOUT actual,
                 uint32_t format,uint32_t target,uint32_t acpiId);
int DodPostMatches(uint64_t expectedBase,uint64_t actualBase,uint64_t reserved,DOD_LAYOUT expected,DOD_LAYOUT actual,int xrgbCompatible);
int DodSurfaceSize(DOD_LAYOUT layout,size_t *size);
int DodRectValid(DOD_LAYOUT layout,const DOD_RECT *r);
int DodCopyRects(uint8_t *dst,size_t dstBytes,DOD_LAYOUT target,
    const uint8_t *src,size_t srcBytes,DOD_LAYOUT source,const DOD_RECT *rects,
    size_t count,DOD_CANCEL cancel,void *context);

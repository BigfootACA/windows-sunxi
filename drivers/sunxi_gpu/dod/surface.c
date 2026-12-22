/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef SUNXI_WDM
#include <ntddk.h>
#endif
#include "surface.h"
#include <string.h>
int DodSurfaceSize(DOD_LAYOUT layout,size_t *size)
{
    if (!size || !layout.width || !layout.height || layout.width>0xffffffffu/4 ||
        layout.pitch<layout.width*4 || layout.pitch%4 || layout.height>((size_t)-1)/layout.pitch) return DodInvalid;
    *size=(size_t)layout.pitch*layout.height;
    return DodOk;
}
int DodRectValid(DOD_LAYOUT layout,const DOD_RECT *r)
{
    return r && r->left>=0 && r->top>=0 && r->right>=r->left && r->bottom>=r->top &&
           (uint32_t)r->right<=layout.width && (uint32_t)r->bottom<=layout.height;
}
int DodCopyRects(uint8_t *dst,size_t dstBytes,DOD_LAYOUT target,
    const uint8_t *src,size_t srcBytes,DOD_LAYOUT source,const DOD_RECT *rects,
    size_t count,DOD_CANCEL cancel,void *context)
{
    size_t required;
    if (!dst || !src || (!rects && count) || count>((size_t)-1)/sizeof(*rects) ||
        source.width!=target.width || source.height!=target.height ||
        DodSurfaceSize(target,&required)!=DodOk || required>dstBytes ||
        DodSurfaceSize(source,&required)!=DodOk || required>srcBytes) return DodInvalid;
    for(size_t i=0;i<count;i++){
        const DOD_RECT *r=rects+i;
        if(!DodRectValid(source,r)) return DodInvalid;
    }
    for(size_t i=0;i<count;i++){
        const DOD_RECT *r=rects+i;
        size_t x=(size_t)r->left*4;
        for(int32_t y=r->top;y<r->bottom;y++){
            if(cancel && cancel(context))return DodCancelled;
            memcpy(dst+(size_t)y*target.pitch+x,src+(size_t)y*source.pitch+x,(size_t)(r->right-r->left)*4);
        }
    }
    return DodOk;
}
/* A successful acquire may leave the entire POST record empty on a
 * render adapter restart. Never overwrite a partially populated record.
 * The caller still validates the firmware allocation with DodPostMatches. */
int DodCanUseGop(int render,int modeset,uint64_t base,DOD_LAYOUT actual,
                 uint32_t format,uint32_t target,uint32_t acpiId)
{
    return render && modeset && !base && !actual.width && !actual.height &&
           !actual.pitch && !format && target == 0xffffffffu && !acpiId;
}

int DodPostMatches(uint64_t expectedBase,uint64_t actualBase,uint64_t reserved,DOD_LAYOUT expected,DOD_LAYOUT actual,int xrgbCompatible)
{
    size_t needed;
    return expectedBase && expectedBase==actualBase && reserved && expectedBase<0x100000000ULL && reserved<=0x100000000ULL-expectedBase &&
           xrgbCompatible && expected.width==actual.width && expected.height==actual.height &&
           expected.pitch==actual.pitch && DodSurfaceSize(actual,&needed)==DodOk && needed<=reserved;
}

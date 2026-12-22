/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <blit_validate.h>
#ifndef _KERNEL_MODE
#include <stdint.h>
#endif
static bool range(const BLIT_BUFFER *b,const BLIT_RECT *r,uint64_t *start,uint64_t *end)
{
 uint32_t pixel=b->format==BLIT_BGRA8?4:b->format==BLIT_RGB565?2:0;
 uint64_t row,span,first,last;
 if(!b->backing || !pixel || !b->width || !b->height || b->width>7680 || !r->width || !r->height ||
    r->x>=b->width || r->y>=b->height || r->width>b->width-r->x || r->height>b->height-r->y)return false;
 row=(uint64_t)b->width*pixel;
 if(row>b->stride || b->stride%pixel || b->offset%pixel)return false;
 span=(uint64_t)(b->height-1)*b->stride+row;
 if(b->offset>b->bytes || span>b->bytes-b->offset)return false;
 first=(uint64_t)r->y*b->stride+(uint64_t)r->x*pixel;
 last=first+(uint64_t)(r->height-1)*b->stride+(uint64_t)r->width*pixel;
 *start=b->offset+first; *end=b->offset+last; return true;
}
bool BlitValidate(const BLIT_REQUEST *r)
{
 uint64_t a,b,c,d;
 if(!r || r->flags || r->src.format!=r->dst.format || r->source.width!=r->destination.width || r->source.height!=r->destination.height)return false;
 if(!range(&r->src,&r->source,&a,&b) || !range(&r->dst,&r->destination,&c,&d))return false;
 return r->src.backing!=r->dst.backing || b<=c || d<=a;
}

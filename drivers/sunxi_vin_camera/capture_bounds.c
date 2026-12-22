/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <capture_bounds.h>
#ifndef _KERNEL_MODE
#include <stdint.h>
#endif
bool CameraValidatePacked(const CAMERA_LAYOUT *l,uint64_t *required)
{
 uint64_t row,span;
 if(!l || !required)return false;
 *required=0;
 if(!l->width || !l->height || !l->bytes_per_pixel || l->bytes_per_pixel>8 || !l->roi_width || !l->roi_height)return false;
 if(l->roi_x>=l->width || l->roi_y>=l->height || l->roi_width>l->width-l->roi_x || l->roi_height>l->height-l->roi_y)return false;
 row=(uint64_t)l->width*l->bytes_per_pixel;
 if(row>l->stride)return false;
 span=(uint64_t)(l->height-1)*l->stride+row;
 if(l->offset>l->buffer_bytes || span>l->buffer_bytes-l->offset)return false;
 *required=span; return true;
}

bool CameraStreamSpan(uint32_t format,uint32_t width,uint32_t height,uint32_t stride_y,uint32_t stride_c,
                      uint64_t *luma_bytes,uint64_t *total_bytes)
{
 uint64_t row_y,luma,chroma=0;
 bool two_planes;
 if(!luma_bytes || !total_bytes)return false;
 *luma_bytes=0; *total_bytes=0;
 if(!width || !height || width>4096u || height>4096u || stride_y>0xFFFFu || stride_c>0xFFFFu)return false;
 switch(format){
 case 0u: case 3u: case 4u: row_y=(uint64_t)width*2u; two_planes=false; break;   /* YUYV, RGB565, RAW10 */
 case 1u: case 2u: row_y=width; two_planes=true; break;                          /* NV12, NV21 */
 default: return false;
 }
 if(stride_y<row_y)return false;
 luma=(uint64_t)stride_y*height;
 if(two_planes){
  if(stride_c<width)return false;                     /* width/2 interleaved CbCr pairs */
  chroma=(uint64_t)stride_c*((height+1u)/2u);
 }
 *luma_bytes=luma; *total_bytes=luma+chroma; return true;
}

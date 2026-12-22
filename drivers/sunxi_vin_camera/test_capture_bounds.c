/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <capture_bounds.h>
#include <assert.h>
#include <stdint.h>
int main(void) {
 uint64_t n,l,t; CAMERA_LAYOUT x={640,480,1280,2,0,0,640,480,0,614400};
 assert(CameraValidatePacked(&x,&n) && n==614400);
 x.buffer_bytes--; assert(!CameraValidatePacked(&x,&n)); x.buffer_bytes++;
 x.roi_x=639; x.roi_width=2; assert(!CameraValidatePacked(&x,&n));
 x.roi_x=0; x.roi_width=640; x.stride=1279; assert(!CameraValidatePacked(&x,&n));
 x.stride=1280; x.offset=UINT64_MAX; assert(!CameraValidatePacked(&x,&n));
 assert(!CameraValidatePacked(0,&n));
 /* Stream spans: NV12 1280x720 = luma 921600 + chroma 460800. */
 assert(CameraStreamSpan(1u,1280u,720u,1280u,1280u,&l,&t) && l==921600u && t==1382400u);
 assert(CameraStreamSpan(1u,1280u,721u,1280u,1280u,&l,&t) && t==1280u*721u+1280u*361u);   /* odd height */
 assert(!CameraStreamSpan(1u,1280u,720u,1279u,1280u,&l,&t));      /* luma stride short */
 assert(!CameraStreamSpan(2u,1280u,720u,1280u,1279u,&l,&t));      /* chroma stride short */
 assert(CameraStreamSpan(0u,640u,480u,1280u,0u,&l,&t) && l==614400u && t==614400u);        /* YUYV: one plane */
 assert(!CameraStreamSpan(0u,640u,480u,1279u,0u,&l,&t));
 assert(!CameraStreamSpan(4u,4096u,16u,0x10000u,0u,&l,&t));       /* stride field is 16 bits */
 assert(!CameraStreamSpan(3u,0u,480u,1280u,0u,&l,&t));
 assert(!CameraStreamSpan(3u,640u,4097u,1280u,0u,&l,&t));
 assert(!CameraStreamSpan(5u,640u,480u,1280u,0u,&l,&t));          /* unknown format */
 assert(!CameraStreamSpan(0u,640u,480u,1280u,0u,0,&t));
 return 0;
}

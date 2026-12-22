/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <blit_validate.h>
#include <assert.h>
#include <stdint.h>
int main(void) {
 int a,b; BLIT_REQUEST r={{&a,4096,0,16,16,64,BLIT_BGRA8},{&b,4096,0,16,16,64,BLIT_BGRA8},{0,0,16,16},{0,0,16,16},0};
 assert(BlitValidate(&r)); r.dst.backing=&a; assert(!BlitValidate(&r));
 r.dst.backing=&b; r.flags=1; assert(!BlitValidate(&r)); r.flags=0;
 r.dst.bytes=1023; assert(!BlitValidate(&r)); r.dst.bytes=4096; r.source.x=UINT32_MAX; assert(!BlitValidate(&r));
 r.source.x=0; r.src.offset=UINT64_MAX; assert(!BlitValidate(&r)); return 0;
}

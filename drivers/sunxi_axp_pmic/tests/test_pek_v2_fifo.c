/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../pek_v2_fifo.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
 PEK_V2_FIFO q={0}; PEK_V2_EVENT e={0};
 assert(PekV2Begin(&q,1)==PekV2Ok);
 assert(PekV2Push(&q,1)==PekV2Ok && PekV2Push(&q,0)==PekV2Ok);
 assert(PekV2Take(&q,&e)==PekV2Ok && e.Epoch==1 && e.Sequence==1 && e.Pressed==1);
 assert(PekV2Take(&q,&e)==PekV2Ok && e.Sequence==2 && e.Pressed==0);
 assert(PekV2Take(&q,&e)==PekV2Empty);
 for (unsigned i=0;i<PEK_V2_FIFO_CAPACITY;i++) assert(PekV2Push(&q,i&1)==PekV2Ok);
 assert(PekV2Push(&q,1)==PekV2Gap && PekV2Take(&q,&e)==PekV2Gap);
 PekV2Stop(&q); assert(PekV2Take(&q,&e)==PekV2Stopped);
 assert(PekV2Begin(&q,1)==PekV2Invalid && PekV2Begin(&q,2)==PekV2Ok);
 assert(PekV2Push(&q,1)==PekV2Ok && PekV2Take(&q,&e)==PekV2Ok && e.Epoch==2 && e.Sequence==1);
 PekV2Stop(&q); puts("PASS: PEK V2 bounded ordered FIFO, gap and retirement epochs");
}

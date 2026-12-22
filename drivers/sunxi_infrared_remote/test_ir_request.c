/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ir_request.h>
#include <assert.h>
int main(void) {
 IR_CAPS c={true,36000,40000,250,500,1000,800,3000,1500,4}; IR_SEGMENT s[]={{true,500},{false,400},{true,500}}; uint64_t total;
 assert(IrValidate(&c,38000,333,s,3,&total) && total==1400);
 c.verified=false; assert(!IrValidate(&c,38000,333,s,3,&total)); c.verified=true;
 s[1].mark=true; assert(!IrValidate(&c,38000,333,s,3,&total)); s[1].mark=false;
 s[0].duration_us=0; assert(!IrValidate(&c,38000,333,s,3,&total));
 s[0].duration_us=500; assert(!IrValidate(&c,41000,333,s,3,&total)); return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <readiness.h>
#include <assert.h>
int main(void) {
 int i,d; HDMI_SNAPSHOT s={1,sizeof(s),9,&i,&d,true,true,true,true,2,48000,24,32,2};
 assert(HdmiEligible(&s,9)); assert(!HdmiEligible(&s,8)); s.display_provider=0; assert(!HdmiEligible(&s,9));
 s.display_provider=&d; s.eld_verified=false; assert(!HdmiEligible(&s,9)); s.eld_verified=true;
 s.channels=8; assert(!HdmiEligible(&s,9)); s.channels=2;
 s.sample_rate=96000; assert(HdmiEligible(&s,9));
 s.sample_rate=192000; assert(HdmiEligible(&s,9));
 s.sample_rate=12345; assert(!HdmiEligible(&s,9));
 s.sample_rate=48000; HdmiInvalidate(&s); assert(!HdmiEligible(&s,9));
 return 0;
}

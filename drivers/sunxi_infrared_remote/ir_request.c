/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ir_request.h>
#ifndef _KERNEL_MODE
#include <stdint.h>
#endif
bool IrValidate(const IR_CAPS *c,uint32_t carrier,uint32_t duty,const IR_SEGMENT *s,size_t n,uint64_t *total)
{
 uint64_t sum=0,marks=0;
 if(!total)return false;
 *total=0;
 if(!c || !c->verified || !s || !n || n>c->max_segments || !c->carrier_min_hz || c->carrier_min_hz>c->carrier_max_hz || carrier<c->carrier_min_hz || carrier>c->carrier_max_hz || c->duty_min_permille>c->duty_max_permille || duty<c->duty_min_permille || duty>c->duty_max_permille || duty>1000)return false;
 for(size_t i=0;i<n;i++) {
  uint32_t d=s[i].duration_us;
  if(!d || d>c->max_segment_us || s[i].mark!=(i%2==0) || (s[i].mark && d>c->max_mark_us) || UINT64_MAX-sum<d)return false;
  sum+=d; if(s[i].mark){if(UINT64_MAX-marks<d)return false; marks+=d;}
  if(sum>c->max_total_us || marks>c->max_marks_us)return false;
 }
 *total=sum; return true;
}

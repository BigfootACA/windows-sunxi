/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "role_model.h"
#include <assert.h>
struct mock { int writes; bool fail_on, fail_off, fail_detach; };
static bool source(void *p,bool on) { struct mock *m=p; m->writes++; return on ? !m->fail_on : !m->fail_off; }
static bool mode(void *p,enum role r) { struct mock *m=p; m->writes++; return r != ROLE_DETACHED || !m->fail_detach; }
static bool confirm(void *p,enum role r) { (void)p; (void)r; return true; }
int main(void) {
 struct mock m={0}; struct role_state s={0}; struct role_io io={&m,source,mode,confirm};
 struct role_contract c={true,true,true,true,true,false};
 assert(!role_transition(&s,&c,&io,ROLE_HOST) && m.writes==0);
 c.dbg_reserved=false; c.external_vbus_absent=false;
 assert(!role_transition(&s,&c,&io,ROLE_HOST) && m.writes==0);
 c.external_vbus_absent=true;
 assert(!role_transition(&s,&c,&io,(enum role)99) && m.writes==0);
 assert(role_transition(&s,&c,&io,ROLE_HOST) && s.source_on);
 assert(role_transition(&s,&c,&io,ROLE_DEVICE) && !s.source_on);
 m.fail_on=true; m.fail_off=true;
 assert(!role_transition(&s,&c,&io,ROLE_HOST) && s.fault && s.unknown && s.current==ROLE_DETACHED);
 int writes=m.writes; assert(!role_transition(&s,&c,&io,ROLE_DEVICE) && m.writes==writes);
 s=(struct role_state){ROLE_DEVICE,false,false,false}; m=(struct mock){0}; m.fail_on=true; m.fail_detach=true;
 assert(!role_transition(&s,&c,&io,ROLE_HOST) && s.fault && s.unknown && s.current==ROLE_DEVICE && !s.source_on);
 return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "role_model.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum op_kind { OP_SRC_OFF = 1, OP_SRC_ON = 2, OP_MODE = 3, OP_CONFIRM = 4 };

struct mock {
    int writes;
    int source_calls;
    bool fail_on;
    bool fail_off;
    bool fail_detach;
    bool fail_device;
    bool fail_confirm;
    enum op_kind trace[16];
    int trace_len;
};

static void record(struct mock *m, enum op_kind k)
{
    if (m->trace_len < 16) m->trace[m->trace_len++] = k;
}

static bool source(void *p, bool on)
{
    struct mock *m = (struct mock *)p;
    m->writes++;
    m->source_calls++;
    record(m, on ? OP_SRC_ON : OP_SRC_OFF);
    return on ? !m->fail_on : !m->fail_off;
}

static bool mode(void *p, enum role r)
{
    struct mock *m = (struct mock *)p;
    m->writes++;
    record(m, OP_MODE);
    if (r == ROLE_DETACHED && m->fail_detach) return false;
    if (r == ROLE_DEVICE && m->fail_device) return false;
    return true;
}

static bool confirm(void *p, enum role r)
{
    struct mock *m = (struct mock *)p;
    (void)r;
    record(m, OP_CONFIRM);
    return !m->fail_confirm;
}

int main(void)
{
    struct mock m = {0};
    struct role_state s = {0};
    struct role_io io = { &m, source, mode, confirm };
    struct role_contract c = { true, true, true, true, true, false };

    /* 1. Null and contract rejection checks (zero hardware writes) */
    assert(!role_transition(NULL, &c, &io, ROLE_HOST));
    assert(!role_transition(&s, NULL, &io, ROLE_HOST));
    assert(!role_transition(&s, &c, NULL, ROLE_HOST));
    assert(!role_transition(&s, &c, &io, ROLE_HOST) && m.writes == 0);
    c.dbg_reserved = false; c.external_vbus_absent = false;
    assert(!role_transition(&s, &c, &io, ROLE_HOST) && m.writes == 0);
    c.external_vbus_absent = true; c.tcpc_owned = true;
    assert(!role_transition(&s, &c, &io, ROLE_DEVICE) && m.writes == 0);
    c.tcpc_owned = false; c.released = false;
    assert(!role_transition(&s, &c, &io, ROLE_DEVICE) && m.writes == 0);
    c.released = true; c.id_valid = false;
    assert(!role_transition(&s, &c, &io, ROLE_DEVICE) && m.writes == 0);
    c.id_valid = true;
    assert(!role_transition(&s, &c, &io, (enum role)99) && m.writes == 0);

    /* 2. Host -> Device transition enforces VBUS-off before mode switch, and mode+confirm before VBUS-on */
    m.trace_len = 0;
    assert(role_transition(&s, &c, &io, ROLE_HOST) && s.source_on && s.current == ROLE_HOST);
    assert(m.trace_len == 3 && m.trace[0] == OP_MODE && m.trace[1] == OP_CONFIRM && m.trace[2] == OP_SRC_ON);

    m.trace_len = 0;
    assert(role_transition(&s, &c, &io, ROLE_DEVICE) && !s.source_on && s.current == ROLE_DEVICE);
    assert(m.trace_len == 3 && m.trace[0] == OP_SRC_OFF && m.trace[1] == OP_MODE && m.trace[2] == OP_CONFIRM);

    /* 3. Rollback & fault lockout on VBUS failures */
    m.fail_on = true; m.fail_off = true;
    assert(!role_transition(&s, &c, &io, ROLE_HOST) && s.fault && s.unknown && s.current == ROLE_DETACHED);
    int writes = m.writes;
    assert(!role_transition(&s, &c, &io, ROLE_DEVICE) && m.writes == writes);

    /* 4. role_state_reset clears latched fault/unknown (e.g. D3->D0 resume) */
    role_state_reset(&s);
    assert(!s.fault && !s.unknown && !s.source_on && s.current == ROLE_DETACHED);
    m = (struct mock){0};
    assert(role_transition(&s, &c, &io, ROLE_DEVICE) && s.current == ROLE_DEVICE);

    /* 5. Rollback when fail_on + fail_detach leaves unknown=true and old current */
    s = (struct role_state){ ROLE_DEVICE, false, false, false };
    m = (struct mock){0};
    m.fail_on = true; m.fail_detach = true;
    assert(!role_transition(&s, &c, &io, ROLE_HOST) && s.fault && s.unknown && s.current == ROLE_DEVICE && !s.source_on);

    /* 6. Non-VBUS-owned Device switch failure must NOT call source(false) or set unknown=true */
    role_state_reset(&s);
    m = (struct mock){0};
    m.fail_device = true;
    struct role_contract c_no_vbus = { true, true, false, true, false, false };
    assert(!role_transition(&s, &c_no_vbus, &io, ROLE_HOST) && m.writes == 0);
    assert(!role_transition(&s, &c_no_vbus, &io, ROLE_DEVICE));
    assert(s.fault && !s.unknown && s.current == ROLE_DETACHED && !s.source_on && m.source_calls == 0);

    /* 7. Same-role transition reconciles inconsistent source_on or confirm failure */
    m = (struct mock){0};
    s = (struct role_state){ ROLE_DETACHED, true, false, false };
    assert(role_transition(&s, &c, &io, ROLE_DETACHED) && !s.source_on && !s.fault);

    m = (struct mock){0};
    s = (struct role_state){ ROLE_HOST, false, false, false };
    assert(role_transition(&s, &c, &io, ROLE_HOST) && s.source_on && !s.fault);

    m = (struct mock){0};
    m.fail_confirm = true;
    s = (struct role_state){ ROLE_DEVICE, false, false, false };
    assert(!role_transition(&s, &c, &io, ROLE_DEVICE) && s.fault && s.unknown);

    puts("test_role_model PASS");
    return 0;
}

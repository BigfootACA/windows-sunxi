/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "role_model.h"
bool role_transition(struct role_state *s, const struct role_contract *c, const struct role_io *io, enum role next)
{
    bool off, detached;
    if (!s || !c || !io || !io->source || !io->switch_role || !io->confirm ||
        (next != ROLE_DETACHED && next != ROLE_DEVICE && next != ROLE_HOST) ||
        !c->released || !c->id_valid || c->dbg_reserved || c->tcpc_owned || s->fault || s->unknown)
        return false;
    if (next == ROLE_HOST && (!c->vbus_owned || !c->external_vbus_absent)) return false;
    if (s->current == next) {
        if (io->confirm(io->context, next)) return true;
        s->fault = true;
        s->unknown = true;
        return false;
    }
    if (s->source_on) {
        if (!c->vbus_owned || !io->source(io->context, false)) { s->fault = true; s->unknown = true; return false; }
        s->source_on = false;
    }
    if (!io->switch_role(io->context, next) || !io->confirm(io->context, next)) goto fail;
    if (next == ROLE_HOST) {
        if (!io->source(io->context, true)) goto fail;
        s->source_on = true;
    }
    s->current = next;
    return true;
fail:
    off = c->vbus_owned && io->source(io->context, false);
    detached = io->switch_role(io->context, ROLE_DETACHED) && io->confirm(io->context, ROLE_DETACHED);
    if (off) s->source_on = false;
    if (detached) s->current = ROLE_DETACHED;
    s->fault = true;
    s->unknown = !off || !detached;
    return false;
}

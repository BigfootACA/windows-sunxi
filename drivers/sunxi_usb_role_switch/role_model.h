/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_ROLE_MODEL_H
#define SUNXI_ROLE_MODEL_H
#ifdef _KERNEL_MODE
typedef unsigned char bool;
#define true 1
#define false 0
#else
#include <stdbool.h>
#endif
enum role { ROLE_DETACHED, ROLE_DEVICE, ROLE_HOST };
struct role_contract { bool released, id_valid, vbus_owned, external_vbus_absent, dbg_reserved, tcpc_owned; };
struct role_io { void *context; bool (*source)(void *, bool); bool (*switch_role)(void *, enum role); bool (*confirm)(void *, enum role); };
struct role_state { enum role current; bool source_on, fault, unknown; };
void role_state_reset(struct role_state *);
bool role_transition(struct role_state *, const struct role_contract *, const struct role_io *, enum role);
#endif

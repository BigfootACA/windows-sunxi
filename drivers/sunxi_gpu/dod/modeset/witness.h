/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "transaction.h"

enum witness_path { direct_gop, owned_rcq };
enum witness_result { witness_invalid, witness_io_error, witness_lost, witness_timeout,
    witness_observed, witness_verified };
struct witness_io {
    void *context;
    bool (*authorized)(void *,uint64_t); /* same generation, GIC masked, passive exclusive owner */
    bool (*read)(void *,enum block,uint32_t,uint32_t *);
    bool (*ack_de)(void *,uint32_t); /* single W1C write to DE+0x8104; never read/modify/write */
    uint64_t (*now_us)(void *);
    void (*pause_us)(void *,uint32_t);
};
struct witness_ticket {
    uint64_t generation;
    enum witness_path path;
    bool armed;
};
/* Arm under the transaction lock, immediately before issuing the commit. */
enum witness_result witness_arm(const struct witness_io *,uint64_t,enum witness_path,struct witness_ticket *);
/* Consume once after programming. Active-view qualification comes from the
   backend, never from AML or a register echo. */
enum witness_result witness_wait(const struct witness_io *,struct witness_ticket *,
    const struct timing *,const struct scanout *,bool active_geometry_verified);

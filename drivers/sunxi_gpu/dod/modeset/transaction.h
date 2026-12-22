/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../mode_lab/plan.h"

enum block { de352, vo1, tv0, hdmi0 };
struct aperture { uint64_t base; uint32_t bytes; };
enum phase { mute_and_quiesce, program_de, program_tcon, program_hdmi,
    retune_pll, program_phy, verify_frames, unmute_link };
enum outcome { refused, unchanged, applied, restored, recovery_required };
struct authority {
    struct aperture maps[4];
    uint32_t reference_hz;
    bool device_exclusive, clocks_retained, irq_owned, latch_verified, rollback_verified;
};
struct transaction_io {
    void *context;
    // Hold the shared display-transaction lock, pin old surface and drain presents.
    bool (*begin)(void *,const struct timing *,const struct scanout *);
    void (*finish)(void *,enum outcome);
    bool (*sink)(void *,uint64_t generation,unsigned required_bit);
    bool (*write)(void *,enum block,uint32_t offset,uint32_t mask,uint32_t value);
    bool (*hdmi_byte)(void *,uint32_t offset,uint8_t value);
    bool (*phy_word)(void *,uint8_t index,uint16_t value,uint32_t timeout_us);
    bool (*phase)(void *,enum phase,const struct timing *,uint32_t deadline_us);
    // Restore old clocks, timing, scanout and routing, verify old frames before unmute.
    bool (*rollback)(void *,const struct timing *,const struct scanout *,uint32_t deadline_us);
};
bool mode_backend_ready(const struct authority *,const struct transaction_io *);
enum outcome transact(const struct authority *,const struct transaction_io *,uint64_t generation,
    const struct timing *old,const struct timing *next,const struct scanout *retained,const struct scanout *replacement);

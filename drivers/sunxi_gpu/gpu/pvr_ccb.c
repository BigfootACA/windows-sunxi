/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pvr_ccb.h"

static void ZeroMem(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0u; i < n; ++i) b[i] = 0u;
}

static void CopyMem(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

bool PvrCcbInit(
    PVR_CCB_RING *ccb,
    PVR_CCB_CTRL *ctrl_mem,
    uint8_t *ring_mem,
    uint32_t num_slots_log2,
    uint32_t slot_bytes,
    uint32_t ctrl_fw_addr,
    uint32_t ring_fw_addr)
{
    if (!ccb || !ctrl_mem || !ring_mem) return false;
    if (num_slots_log2 < 2u || num_slots_log2 > 12u) return false;
    if (slot_bytes < PVR_CCB_CMD_SLOT_BYTES || (slot_bytes & 3u) != 0u) return false;

    const uint32_t num_slots = 1u << num_slots_log2;
    ZeroMem(ccb, sizeof(*ccb));
    ZeroMem(ring_mem, (size_t)num_slots * slot_bytes);

    ctrl_mem->write_offset = 0u;
    ctrl_mem->read_offset = 0u;
    ctrl_mem->wrap_mask = num_slots - 1u;
    ctrl_mem->cmd_size = slot_bytes;

    ccb->ctrl = ctrl_mem;
    ccb->ring = ring_mem;
    ccb->num_slots = num_slots;
    ccb->slot_bytes = slot_bytes;
    ccb->ctrl_fw_addr = ctrl_fw_addr;
    ccb->ring_fw_addr = ring_fw_addr;
    ccb->next_seq = 1u;
    ccb->initialized = true;
    return true;
}

uint32_t PvrCcbPendingCount(const PVR_CCB_RING *ccb)
{
    if (!ccb || !ccb->initialized) return 0u;
    const uint32_t w = ccb->ctrl->write_offset;
    const uint32_t r = ccb->ctrl->read_offset;
    return (w - r) & ccb->ctrl->wrap_mask;
}

uint32_t PvrCcbFreeSlots(const PVR_CCB_RING *ccb)
{
    if (!ccb || !ccb->initialized) return 0u;
    /* One slot is kept empty to distinguish full from empty. */
    const uint32_t max_usable = ccb->num_slots - 1u;
    const uint32_t used = PvrCcbPendingCount(ccb);
    return (used <= max_usable) ? (max_usable - used) : 0u;
}

bool PvrKccbSubmit(PVR_CCB_RING *kccb, const PVR_KCCB_CMD *cmd, uint32_t *out_slot)
{
    if (!kccb || !kccb->initialized || !cmd) return false;
    if ((cmd->cmd_type & PVR_FWIF_CMD_MAGIC_MASK) != PVR_FWIF_CMD_MAGIC_SHIFTED) return false;
    if (sizeof(*cmd) > kccb->slot_bytes) return false;

    const uint32_t mask = kccb->ctrl->wrap_mask;
    const uint32_t cur_w = kccb->ctrl->write_offset & mask;
    const uint32_t next_w = (cur_w + 1u) & mask;
    if (next_w == (kccb->ctrl->read_offset & mask)) {
        return false; /* Ring full */
    }

    uint8_t *slot_ptr = kccb->ring + (size_t)cur_w * kccb->slot_bytes;
    ZeroMem(slot_ptr, kccb->slot_bytes);
    CopyMem(slot_ptr, cmd, sizeof(*cmd));

    kccb->ctrl->write_offset = next_w;
    if (out_slot) *out_slot = cur_w;
    return true;
}

bool PvrFwccbPop(PVR_CCB_RING *fwccb, PVR_FWCCB_CMD *out_cmd)
{
    if (!fwccb || !fwccb->initialized || !out_cmd) return false;
    const uint32_t mask = fwccb->ctrl->wrap_mask;
    const uint32_t cur_r = fwccb->ctrl->read_offset & mask;
    const uint32_t cur_w = fwccb->ctrl->write_offset & mask;
    if (cur_r == cur_w) return false;

    const uint8_t *slot_ptr = fwccb->ring + (size_t)cur_r * fwccb->slot_bytes;
    CopyMem(out_cmd, slot_ptr, sizeof(*out_cmd));
    fwccb->ctrl->read_offset = (cur_r + 1u) & mask;
    return (out_cmd->cmd_type & PVR_FWIF_CMD_MAGIC_MASK) == PVR_FWIF_CMD_MAGIC_SHIFTED;
}

void PvrKccbBuildHealthCheck(PVR_KCCB_CMD *out, uint32_t seq)
{
    if (!out) return;
    ZeroMem(out, sizeof(*out));
    out->cmd_type = PVR_KCCB_CMD_HEALTH_CHECK;
    out->dm = 0u;
    out->fence_seq = seq;
}

void PvrKccbBuildMmuCacheInval(PVR_KCCB_CMD *out, uint32_t fw_ctx_addr, uint32_t flags, uint32_t seq)
{
    if (!out) return;
    ZeroMem(out, sizeof(*out));
    out->cmd_type = PVR_KCCB_CMD_MMUCACHE;
    out->dm = 0u;
    out->fence_seq = seq;
    out->payload[0] = fw_ctx_addr;
    out->payload[1] = flags;
}

void PvrKccbBuildSlcFlushInval(PVR_KCCB_CMD *out, bool invalidate, uint32_t seq)
{
    if (!out) return;
    ZeroMem(out, sizeof(*out));
    out->cmd_type = PVR_KCCB_CMD_SLCFLUSHINVAL;
    out->dm = 0u;
    out->fence_seq = seq;
    out->payload[0] = invalidate ? 1u : 0u;
}

void PvrKccbBuildKick(
    PVR_KCCB_CMD *out,
    uint32_t dm,
    uint32_t fw_ctx_addr,
    uint32_t client_ccb_woff,
    uint32_t seq)
{
    if (!out) return;
    ZeroMem(out, sizeof(*out));
    out->cmd_type = PVR_KCCB_CMD_KICK;
    out->dm = dm;
    out->fence_seq = seq;
    out->payload[0] = fw_ctx_addr;
    out->payload[1] = client_ccb_woff;
}

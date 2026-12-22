/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pvr_fwif_submit.h"

/* Compile-time ABI verification against upstream pvr_rogue_fwif_check.h */
typedef char pvr_chk_ccbctl[sizeof(PVR_CCB_CTRL) == 144u ? 1 : -1];
typedef char pvr_chk_memctx[sizeof(PVR_FWIF_FWMEMCONTEXT) == 32u ? 1 : -1];
typedef char pvr_chk_cccbctl[sizeof(PVR_FWIF_CCCB_CTL) == 32u ? 1 : -1];
typedef char pvr_chk_comctx[sizeof(PVR_FWIF_FWCOMMONCONTEXT) == 152u ? 1 : -1];
typedef char pvr_chk_geomstate[sizeof(PVR_FWIF_GEOM_CTX_STATE) == 160u ? 1 : -1];
typedef char pvr_chk_fl[sizeof(PVR_FWIF_FREELIST) == 64u ? 1 : -1];
typedef char pvr_chk_rta[sizeof(PVR_FWIF_RTA_CTL) == 32u ? 1 : -1];
typedef char pvr_chk_hwrt_c[sizeof(PVR_FWIF_HWRTDATA_COMMON) == 88u ? 1 : -1];
typedef char pvr_chk_hwrt[sizeof(PVR_FWIF_HWRTDATA) == 384u ? 1 : -1];
typedef char pvr_chk_ccbhdr[sizeof(PVR_FWIF_CCB_CMD_HEADER) == 40u ? 1 : -1];
typedef char pvr_chk_kick[sizeof(PVR_FWIF_KCCB_KICK_DATA) == 32u ? 1 : -1];
typedef char pvr_chk_ckick[sizeof(PVR_FWIF_KCCB_COMBINED_KICK_DATA) == 64u ? 1 : -1];
typedef char pvr_chk_kccb[sizeof(PVR_FWIF_KCCB_CMD) == 88u ? 1 : -1];
typedef char pvr_chk_sync[sizeof(PVR_FWIF_SYNC_CHECKPOINT) == 8u ? 1 : -1];
typedef char pvr_chk_cdmregs[sizeof(PVR_FWIF_CDM_REGS) == 72u ? 1 : -1];
typedef char pvr_chk_cdmcmd[sizeof(PVR_FWIF_CMD_COMPUTE) == 96u ? 1 : -1];

static void ZeroMem(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static void CopyMem(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static uint32_t AlignUpU32(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

bool PvrCccbInit(PVR_CCCB_WRITER *w, PVR_FWIF_CCCB_CTL *ctrl, uint8_t *buf, uint32_t size_bytes)
{
    if (!w || !ctrl || !buf || size_bytes < 4096u || (size_bytes & (size_bytes - 1u)) != 0u) {
        return false;
    }
    ZeroMem(ctrl, sizeof(*ctrl));
    ZeroMem(buf, size_bytes);
    ctrl->write_offset = 0u;
    ctrl->read_offset = 0u;
    ctrl->dep_offset = 0u;
    ctrl->wrap_mask = size_bytes - 1u;

    w->ctrl = ctrl;
    w->buf = buf;
    w->size = size_bytes;
    w->wrap_mask = size_bytes - 1u;
    w->write_offset = 0u;
    w->pending_start = 0u;
    return true;
}

uint32_t PvrCccbFreeSpace(const PVR_CCCB_WRITER *w)
{
    if (!w || !w->ctrl || w->size == 0u) return 0u;
    const uint32_t roff = w->ctrl->read_offset & w->wrap_mask;
    const uint32_t woff = w->write_offset & w->wrap_mask;
    const uint32_t used = (woff - roff) & w->wrap_mask;
    /* Keep at least 16 bytes slack so write_offset never collides with read_offset. */
    if (used + PVR_FW_CCCB_WOFF_ALIGN >= w->size) return 0u;
    return w->size - used - PVR_FW_CCCB_WOFF_ALIGN;
}

bool PvrCccbCmdSeqFits(const PVR_CCCB_WRITER *w, uint32_t seq_bytes)
{
    if (!w || !w->ctrl || seq_bytes == 0u) return false;
    const uint32_t aligned = AlignUpU32(seq_bytes, PVR_FW_CCCB_WOFF_ALIGN);
    const uint32_t rem_to_end = w->size - (w->write_offset & w->wrap_mask);
    /* Account for potential padding command needed to wrap cleanly to offset 0. */
    uint32_t needed = aligned;
    if (aligned > rem_to_end) {
        needed = rem_to_end + aligned;
    } else if (rem_to_end - aligned > 0u && rem_to_end - aligned < sizeof(PVR_FWIF_CCB_CMD_HEADER)) {
        needed = rem_to_end + aligned;
    }
    return needed <= PvrCccbFreeSpace(w);
}

static void WritePaddingToWrap(PVR_CCCB_WRITER *w)
{
    const uint32_t rem = w->size - w->write_offset;
    if (rem == 0u || rem >= w->size) {
        w->write_offset = 0u;
        return;
    }
    if (rem >= sizeof(PVR_FWIF_CCB_CMD_HEADER)) {
        PVR_FWIF_CCB_CMD_HEADER pad;
        ZeroMem(&pad, sizeof(pad));
        pad.cmd_type = PVR_CCCB_CMD_PADDING;
        pad.cmd_size = rem - (uint32_t)sizeof(PVR_FWIF_CCB_CMD_HEADER);
        CopyMem(w->buf + w->write_offset, &pad, sizeof(pad));
        if (pad.cmd_size > 0u) {
            ZeroMem(w->buf + w->write_offset + sizeof(pad), pad.cmd_size);
        }
    } else {
        ZeroMem(w->buf + w->write_offset, rem);
    }
    w->write_offset = 0u;
}

bool PvrCccbAppendCmd(
    PVR_CCCB_WRITER *w,
    uint32_t cmd_type,
    uint32_t ext_job_ref,
    uint32_t int_job_ref,
    const void *payload,
    uint32_t payload_bytes)
{
    if (!w || !w->ctrl || !w->buf) return false;
    if (payload_bytes > 0u && !payload) return false;

    const uint32_t aligned_payload = AlignUpU32(payload_bytes, PVR_FW_CCCB_CMD_ALIGN);
    const uint32_t total = (uint32_t)sizeof(PVR_FWIF_CCB_CMD_HEADER) + aligned_payload;
    if (total + PVR_FW_CCCB_WOFF_ALIGN >= w->size) return false;

    const uint32_t rem = w->size - w->write_offset;
    if (total > rem || (rem - total > 0u && rem - total < sizeof(PVR_FWIF_CCB_CMD_HEADER))) {
        if (rem + total > PvrCccbFreeSpace(w)) return false;
        WritePaddingToWrap(w);
    } else if (total > PvrCccbFreeSpace(w)) {
        return false;
    }

    PVR_FWIF_CCB_CMD_HEADER hdr;
    ZeroMem(&hdr, sizeof(hdr));
    hdr.cmd_type = cmd_type;
    hdr.cmd_size = aligned_payload;
    hdr.ext_job_ref = ext_job_ref;
    hdr.int_job_ref = int_job_ref;

    CopyMem(w->buf + w->write_offset, &hdr, sizeof(hdr));
    if (payload_bytes > 0u) {
        CopyMem(w->buf + w->write_offset + sizeof(hdr), payload, payload_bytes);
    }
    if (aligned_payload > payload_bytes) {
        ZeroMem(w->buf + w->write_offset + sizeof(hdr) + payload_bytes,
                aligned_payload - payload_bytes);
    }
    w->write_offset = (w->write_offset + total) & w->wrap_mask;
    return true;
}

bool PvrCccbAppendFence(PVR_CCCB_WRITER *w, uint32_t ufo_fw_addr, uint32_t expected_val, bool is_pr)
{
    PVR_FWIF_UFO ufo;
    ufo.addr = ufo_fw_addr;
    ufo.value = expected_val;
    return PvrCccbAppendCmd(
        w,
        is_pr ? PVR_CCCB_CMD_FENCE_PR : PVR_CCCB_CMD_FENCE,
        0u, 0u,
        &ufo, (uint32_t)sizeof(ufo));
}

bool PvrCccbAppendFences(PVR_CCCB_WRITER *w, const uint32_t *ufo_fw_addrs, uint32_t count, uint32_t expected_val, bool is_pr)
{
    PVR_FWIF_UFO ufos[16];
    if (!ufo_fw_addrs || count == 0u || count > 16u) return false;
    for (uint32_t i = 0u; i < count; ++i) {
        ufos[i].addr = ufo_fw_addrs[i];
        ufos[i].value = expected_val;
    }
    return PvrCccbAppendCmd(
        w,
        is_pr ? PVR_CCCB_CMD_FENCE_PR : PVR_CCCB_CMD_FENCE,
        0u, 0u,
        ufos, count * (uint32_t)sizeof(ufos[0]));
}

bool PvrCccbAppendUpdate(PVR_CCCB_WRITER *w, uint32_t ufo_fw_addr, uint32_t update_val)
{
    PVR_FWIF_UFO ufo;
    ufo.addr = ufo_fw_addr;
    ufo.value = update_val;
    return PvrCccbAppendCmd(
        w,
        PVR_CCCB_CMD_UPDATE,
        0u, 0u,
        &ufo, (uint32_t)sizeof(ufo));
}

uint32_t PvrCccbFinishSeq(PVR_CCCB_WRITER *w)
{
    if (!w || !w->ctrl) return 0u;
    const uint32_t misalign = w->write_offset & (PVR_FW_CCCB_WOFF_ALIGN - 1u);
    if (misalign != 0u) {
        /* Insert a minimal 8-byte aligned PADDING command so woff becomes 16-byte aligned. */
        const uint32_t pad_payload = (PVR_FW_CCCB_WOFF_ALIGN - ((sizeof(PVR_FWIF_CCB_CMD_HEADER) + misalign) & (PVR_FW_CCCB_WOFF_ALIGN - 1u))) & (PVR_FW_CCCB_WOFF_ALIGN - 1u);
        uint8_t z[16];
        ZeroMem(z, sizeof(z));
        (void)PvrCccbAppendCmd(w, PVR_CCCB_CMD_PADDING, 0u, 0u, z, pad_payload);
    }
    w->pending_start = w->write_offset;
    return w->write_offset;
}

void PvrFwifInitMemContext(PVR_FWIF_FWMEMCONTEXT *ctx, uint64_t pc_phys_addr)
{
    if (!ctx) return;
    ZeroMem(ctx, sizeof(*ctx));
    ctx->pc_dev_paddr = pc_phys_addr;
    ctx->page_cat_base_reg_set = PVR_FW_BIF_INVALID_PCSET;
}

void PvrFwifInitCommonContext(
    PVR_FWIF_FWCOMMONCONTEXT *ctx,
    uint32_t ccbctl_fw_addr,
    uint32_t ccb_fw_addr,
    uint32_t ctx_state_fw_addr,
    uint32_t fw_mem_ctx_fw_addr,
    uint32_t dm,
    uint32_t priority,
    uint32_t server_ctx_id,
    uint32_t max_deadline_ms)
{
    if (!ctx) return;
    ZeroMem(ctx, sizeof(*ctx));
    ctx->ccbctl_fw_addr = ccbctl_fw_addr;
    ctx->ccb_fw_addr = ccb_fw_addr;
    ctx->context_state_addr = ctx_state_fw_addr;
    ctx->priority = priority;
    ctx->dm = dm;
    ctx->max_deadline_ms = max_deadline_ms;   /* 0 = due at once on this firmware: never pass 0 */
    ctx->fw_mem_context_fw_addr = fw_mem_ctx_fw_addr;
    ctx->server_common_context_id = server_ctx_id;
}

void PvrFwifInitFreeList(
    PVR_FWIF_FREELIST *fl,
    uint64_t base_dev_addr,
    uint32_t init_pages,
    uint32_t max_pages,
    uint32_t grow_pages,
    uint32_t freelist_id)
{
    if (!fl) return;
    ZeroMem(fl, sizeof(*fl));
    /* FreeList entries are 32-bit physical page numbers, grown from the high end downward. */
    const uint64_t offset_bytes = (uint64_t)(max_pages - init_pages) * 4ULL;
    fl->freelist_dev_addr = base_dev_addr;
    fl->current_dev_addr = base_dev_addr + offset_bytes;
    fl->current_stack_top = (init_pages > 0u) ? (init_pages - 1u) : 0u;
    fl->max_pages = max_pages;
    fl->grow_pages = grow_pages;
    fl->current_pages = init_pages;
    fl->freelist_id = freelist_id;
}

void PvrFwifInitHwrtData(
    PVR_FWIF_HWRTDATA *rt,
    uint32_t hwrt_common_fw_addr,
    uint32_t local_fl_fw_addr,
    uint32_t global_fl_fw_addr,
    uint64_t pm_mlist_dev_addr,
    uint64_t vheap_table_dev_addr,
    uint64_t tail_ptrs_dev_addr,
    uint64_t macrotile_array_dev_addr,
    uint64_t rgn_header_dev_addr,
    uint64_t rtc_dev_addr,
    uint32_t max_rts)
{
    if (!rt) return;
    ZeroMem(rt, sizeof(*rt));
    rt->pm_mlist_dev_addr = pm_mlist_dev_addr;
    rt->hwrt_data_common_fw_addr = hwrt_common_fw_addr;
    rt->freelists_fw_addr[0] = local_fl_fw_addr;
    rt->freelists_fw_addr[1] = global_fl_fw_addr;
    rt->vheap_table_dev_addr = vheap_table_dev_addr;
    rt->rta_ctl.max_rts = max_rts ? max_rts : 1u;
    rt->tail_ptrs_dev_addr = tail_ptrs_dev_addr;
    rt->macrotile_array_dev_addr = macrotile_array_dev_addr;
    rt->rgn_header_dev_addr = rgn_header_dev_addr;
    rt->rtc_dev_addr = rtc_dev_addr;
    rt->geom_caches_need_zeroing = 1u;
}

static void FillKickData(
    PVR_FWIF_KCCB_KICK_DATA *kd,
    uint32_t ctx_fw_addr,
    uint32_t client_woff,
    uint32_t client_wrap_mask,
    uint32_t hwrt_cleanup_fw_addr)
{
    ZeroMem(kd, sizeof(*kd));
    kd->context_fw_addr = ctx_fw_addr;
    kd->client_woff_update = client_woff;
    kd->client_wrap_mask_update = client_wrap_mask;
    if (hwrt_cleanup_fw_addr != 0u) {
        kd->num_cleanup_ctl = 1u;
        kd->cleanup_ctl_fw_addr[0] = hwrt_cleanup_fw_addr;
    }
}

bool PvrFwKccbBuildKick(
    void *slot,
    uint32_t slot_bytes,
    uint32_t ctx_fw_addr,
    uint32_t client_woff,
    uint32_t client_wrap_mask,
    uint32_t hwrt_cleanup_fw_addr)
{
    if (!slot || slot_bytes < sizeof(PVR_FWIF_KCCB_CMD) || ctx_fw_addr == 0u) return false;
    ZeroMem(slot, slot_bytes);
    PVR_FWIF_KCCB_CMD *cmd = (PVR_FWIF_KCCB_CMD *)slot;
    cmd->cmd_type = PVR_KCCB_CMD_KICK;
    FillKickData(&cmd->data.kick, ctx_fw_addr, client_woff, client_wrap_mask, hwrt_cleanup_fw_addr);
    return true;
}

bool PvrFwKccbBuildCombinedGeomFragKick(
    void *slot,
    uint32_t slot_bytes,
    uint32_t geom_ctx_fw_addr,
    uint32_t geom_woff,
    uint32_t geom_wrap_mask,
    uint32_t frag_ctx_fw_addr,
    uint32_t frag_woff,
    uint32_t frag_wrap_mask,
    uint32_t hwrt_cleanup_fw_addr,
    bool frag_is_pr_only)
{
    if (!slot || slot_bytes < sizeof(PVR_FWIF_KCCB_CMD) ||
        geom_ctx_fw_addr == 0u || frag_ctx_fw_addr == 0u) {
        return false;
    }
    ZeroMem(slot, slot_bytes);
    PVR_FWIF_KCCB_CMD *cmd = (PVR_FWIF_KCCB_CMD *)slot;
    cmd->cmd_type = PVR_KCCB_CMD_COMBINED_GEOM_FRAG;
    FillKickData(&cmd->data.combined_kick.geom, geom_ctx_fw_addr, geom_woff, geom_wrap_mask, hwrt_cleanup_fw_addr);
    /*
     * expej hwrt-cleanup-accounting.patch:
     * Only attach HWRT cleanup-ctl to fragment kick when it carries a final render
     * (not a partial-render-only fragment kick, which is already retained by geometry).
     */
    FillKickData(&cmd->data.combined_kick.frag, frag_ctx_fw_addr, frag_woff, frag_wrap_mask,
                 frag_is_pr_only ? 0u : hwrt_cleanup_fw_addr);
    return true;
}

bool PvrFwKccbBuildMmuCache(
    void *slot,
    uint32_t slot_bytes,
    uint32_t cache_flags,
    uint32_t mmu_sync_fw_addr,
    uint32_t mmu_sync_val)
{
    if (!slot || slot_bytes < sizeof(PVR_FWIF_KCCB_CMD) || cache_flags == 0u) return false;
    ZeroMem(slot, slot_bytes);
    PVR_FWIF_KCCB_CMD *cmd = (PVR_FWIF_KCCB_CMD *)slot;
    cmd->cmd_type = PVR_KCCB_CMD_MMUCACHE;
    cmd->data.mmu_cache.cache_flags = cache_flags;
    cmd->data.mmu_cache.mmu_cache_sync_fw_addr = mmu_sync_fw_addr;
    cmd->data.mmu_cache.mmu_cache_sync_update_value = mmu_sync_val;
    return true;
}

bool PvrFwKccbBuildCleanup(
    void *slot,
    uint32_t slot_bytes,
    uint32_t cleanup_type,
    uint32_t object_fw_addr)
{
    if (!slot || slot_bytes < sizeof(PVR_FWIF_KCCB_CMD) || object_fw_addr == 0u) return false;
    ZeroMem(slot, slot_bytes);
    PVR_FWIF_KCCB_CMD *cmd = (PVR_FWIF_KCCB_CMD *)slot;
    cmd->cmd_type = PVR_KCCB_CMD_CLEANUP;
    cmd->data.cleanup.cleanup_type = cleanup_type;
    cmd->data.cleanup.fw_addr = object_fw_addr;
    return true;
}

bool PvrFwKccbBuildPowOff(void *slot, uint32_t slot_bytes, bool forced)
{
    if (!slot || slot_bytes < sizeof(PVR_FWIF_KCCB_CMD)) return false;
    ZeroMem(slot, slot_bytes);
    PVR_FWIF_KCCB_CMD *cmd = (PVR_FWIF_KCCB_CMD *)slot;
    cmd->cmd_type = PVR_KCCB_CMD_POW;
    cmd->data.pow.pow_type = PVR_POW_OFF_REQ;
    cmd->data.pow.arg = forced ? 1u : 0u;
    return true;
}

bool PvrFwKccbBuildPowForcedIdle(void *slot, uint32_t slot_bytes, uint32_t req_type)
{
    if (!slot || slot_bytes < sizeof(PVR_FWIF_KCCB_CMD)) return false;
    ZeroMem(slot, slot_bytes);
    PVR_FWIF_KCCB_CMD *cmd = (PVR_FWIF_KCCB_CMD *)slot;
    cmd->cmd_type = PVR_KCCB_CMD_POW;
    cmd->data.pow.pow_type = PVR_POW_FORCED_IDLE_REQ;
    cmd->data.pow.arg = req_type;
    return true;
}

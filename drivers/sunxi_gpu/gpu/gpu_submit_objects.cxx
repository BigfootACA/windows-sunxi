/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_submit_internal.hxx"

namespace sunxi_gpu_submit {

static bool IsSubmitPidDead(HANDLE pid)
{
    if (!pid) return false;
    PEPROCESS proc = nullptr;
    NTSTATUS s = PsLookupProcessByProcessId(pid, &proc);
    if (!NT_SUCCESS(s) || !proc) return true;
    const NTSTATUS exitSt = PsGetProcessExitStatus(proc);
    ObDereferenceObject(proc);
    return (exitSt != STATUS_PENDING);
}

ULONG CountInUse(const SUNXI_GPU_SUBMIT_MGR *m, ULONG kind)
{
    ULONG n = 0u;
    switch (kind) {
    case kStatVm:   for (ULONG i = 0; i < kSunxiGpuMaxFwVms; ++i)     if (m->Vms[i].InUse)       ++n; break;
    case kStatFl:   for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) if (m->FreeLists[i].InUse) ++n; break;
    case kStatHwrt: for (ULONG i = 0; i < kSunxiGpuMaxHwrts; ++i)     if (m->Hwrts[i].InUse)     ++n; break;
    case kStatCtx:  for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i)    if (m->Ctxs[i].InUse)      ++n; break;
    default: break;
    }
    return n;
}

/* Lock held; the new object is already marked in use. */
static VOID NoteCreated(SUNXI_GPU_SUBMIT_MGR *m, ULONG kind)
{
    const ULONG n = CountInUse(m, kind);
    if (n > m->StatPeak[kind]) m->StatPeak[kind] = n;
}

SUNXI_GPU_FW_VM_OBJ *FindVm(SUNXI_GPU_SUBMIT_MGR *m, ULONG vmHandle)
{
    for (ULONG i = 0; i < kSunxiGpuMaxFwVms; ++i) {
        if (m->Vms[i].InUse && m->Vms[i].VmHandle == vmHandle) return &m->Vms[i];
    }
    return nullptr;
}

SUNXI_GPU_FW_FL_OBJ *FindFl(SUNXI_GPU_SUBMIT_MGR *m, ULONG flHandle)
{
    for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) {
        if (m->FreeLists[i].InUse && m->FreeLists[i].Handle == flHandle) return &m->FreeLists[i];
    }
    return nullptr;
}

SUNXI_GPU_FW_HWRT_OBJ *FindHwrt(SUNXI_GPU_SUBMIT_MGR *m, ULONG hwrtHandle)
{
    for (ULONG i = 0; i < kSunxiGpuMaxHwrts; ++i) {
        if (m->Hwrts[i].InUse && m->Hwrts[i].Handle == hwrtHandle) return &m->Hwrts[i];
    }
    return nullptr;
}

SUNXI_GPU_FW_CTX_OBJ *FindCtx(SUNXI_GPU_SUBMIT_MGR *m, ULONG ctxHandle)
{
    for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i) {
        if (m->Ctxs[i].InUse && m->Ctxs[i].CtxHandle == ctxHandle) return &m->Ctxs[i];
    }
    return nullptr;
}

/*
 * Handles are one space for all processes, and an escape may only name the
 * objects of its own process (1.0.0.166). The reaping of exited processes
 * and the hard reset name objects from other contexts: they do not ask.
 */
static volatile LONG g_LogForeignObj = 0;

bool OwnedByCaller(HANDLE ownerPid, const char *what, ULONG handle, HANDLE callerPid)
{
    const HANDLE caller = callerPid ? callerPid : PsGetCurrentProcessId();
    if (ownerPid == caller) return true;
    if (InterlockedIncrement(&g_LogForeignObj) <= 16) {
        SunxiGpuLog("SUNXI_GPU: process %lu named %s %lu of process %lu: refused\n",
                    static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(caller)), what, handle,
                    static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(ownerPid)));
    }
    return false;
}

/*
 * Send KCCB_CMD_CLEANUP after flushing pending MMU updates (expej flush-before-cleanup.patch).
 */
static NTSTATUS SendCleanupCmd(SUNXI_GPU_BACKEND *gpu, ULONG cleanupType, ULONG fwAddr,
                               ULONG maxRetries = kCleanupMaxRetries, ULONG waitMs = kKccbWaitTimeoutMs)
{
    if (!IsFwReady(gpu) || fwAddr == 0u) return STATUS_SUCCESS;

    /* Always flush pending MMU changes before asking FW to inspect/clean an object. */
    (void)SunxiGpuSubmitFlushMmu(gpu);

    PVR_FWIF_KCCB_CMD cmd = {};
    if (!PvrFwKccbBuildCleanup(&cmd, sizeof(cmd), cleanupType, fwAddr)) {
        return STATUS_INVALID_PARAMETER;
    }

    for (ULONG attempt = 0; attempt < maxRetries; ++attempt) {
        ULONG slot = 0u, rtn = 0u;
        KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
        NTSTATUS s = SunxiGpuFwSendKccbCmd(
            &gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked,
            &cmd, sizeof(cmd), waitMs, SunxiKccbWaitRtnSlot, &slot, &rtn);
        KeReleaseMutex(&gpu->SubmitLock, FALSE);

        if (NT_SUCCESS(s) && ((rtn & PVR_KCCB_RTN_CLEANUP_BUSY) == 0u)) {
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(s)) return s;
        /*
         * Busy = the firmware still has work queued on the object. Normally
         * that drains in a few ms. If the GPU is hung it only drains when the
         * watchdog hard-resets it (kSunxiGpuJobStallMs + reboot), so keep
         * asking for about 5 s before giving up: freeing an object the
         * firmware still uses makes the firmware fault.
         */
        DelayMsShort(attempt < 20u ? 5u : 125u);
    }
    SunxiGpuLog("SUNXI_GPU: cleanup type=%lu fw=0x%08lx still busy after %lu attempts; freeing anyway\n",
                cleanupType, fwAddr, maxRetries);
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS InitQueue(
    SUNXI_GPU_BACKEND *gpu,
    SUNXI_GPU_FW_QUEUE *q,
    ULONG dm,
    ULONG ctxOffset,
    ULONG stateBytes)
{
    RtlZeroMemory(q, sizeof(*q));
    q->Dm = dm;
    q->CtxOffset = ctxOffset;

    NTSTATUS s = SunxiGpuFwAllocObj(&gpu->FwRt, sizeof(PVR_FWIF_CCCB_CTL), true, &q->CccbCtrl);
    if (!NT_SUCCESS(s)) return s;

    s = SunxiGpuFwAllocObj(&gpu->FwRt, kSunxiGpuCccbBytes, true, &q->CccbRing);
    if (!NT_SUCCESS(s)) {
        SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbCtrl);
        return s;
    }

    if (stateBytes > 0u) {
        s = SunxiGpuFwAllocObj(&gpu->FwRt, stateBytes, true, &q->CtxState);
        if (!NT_SUCCESS(s)) {
            SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbRing);
            SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbCtrl);
            return s;
        }
    }

    /* Reset both host & shared CCCB offsets to 0 (expej reset-cccb-offset.patch). */
    if (!PvrCccbInit(&q->Writer,
                     reinterpret_cast<PVR_FWIF_CCCB_CTL *>(q->CccbCtrl.Cpu),
                     q->CccbRing.Cpu,
                     kSunxiGpuCccbBytes)) {
        SunxiGpuFwFreeObj(&gpu->FwRt, &q->CtxState);
        SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbRing);
        SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbCtrl);
        return STATUS_INTERNAL_ERROR;
    }

    q->Active = true;
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    return STATUS_SUCCESS;
}

static VOID FreeQueue(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_FW_QUEUE *q)
{
    if (!q || !q->Active) return;
    SunxiGpuFwFreeObj(&gpu->FwRt, &q->CtxState);
    SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbRing);
    SunxiGpuFwFreeObj(&gpu->FwRt, &q->CccbCtrl);
    RtlZeroMemory(q, sizeof(*q));
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
}

static VOID FreeFlSlabs(SUNXI_GPU_FW_FL_OBJ *fl)
{
    if (!fl) return;
    for (ULONG i = 0; i < fl->SlabCount && i < kSunxiGpuMaxFlSlabs; ++i) {
        if (fl->Slabs[i].Cpu) {
            MmFreeContiguousMemory(fl->Slabs[i].Cpu);
            fl->Slabs[i].Cpu = nullptr;
        }
        fl->Slabs[i].Phys.QuadPart = 0;
        fl->Slabs[i].NumPages = 0u;
    }
    fl->SlabCount = 0u;
}

static NTSTATUS AllocAndPopulateFlPages(
    SUNXI_GPU_BACKEND *gpu,
    SUNXI_GPU_FW_FL_OBJ *fl,
    ULONG vmHandle,
    ULONGLONG baseDevAddr,
    ULONG initPages,
    ULONG maxPages)
{
    if (initPages == 0u || initPages > maxPages || initPages > 16384u) {
        return STATUS_INVALID_PARAMETER;
    }

    const SIZE_T pfnBytes = static_cast<SIZE_T>(initPages) * sizeof(ULONG);
    auto *pfns = static_cast<ULONG *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, pfnBytes, 'lFxS'));
    if (!pfns) return STATUS_INSUFFICIENT_RESOURCES;

    ULONG allocated = 0u;
    ULONG slabIdx = 0u;
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFFLL; /* 36-bit physical bus ceiling on A733 */

    while (allocated < initPages && slabIdx < kSunxiGpuMaxFlSlabs) {
        const ULONG rem = initPages - allocated;
        ULONG want = (rem > 256u) ? 256u : rem; /* 1 MiB max contiguous slab */
        PVOID mem = nullptr;
        while (want > 0u) {
            mem = MmAllocateContiguousMemorySpecifyCache(
                static_cast<SIZE_T>(want) * PVR_MMU_PAGE_SIZE,
                low, high, boundary, MmWriteCombined);
            if (mem) break;
            want >>= 1;
        }
        if (!mem || want == 0u) {
            ExFreePoolWithTag(pfns, 'lFxS');
            FreeFlSlabs(fl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
        fl->Slabs[slabIdx].Cpu = static_cast<UCHAR *>(mem);
        fl->Slabs[slabIdx].Phys = pa;
        fl->Slabs[slabIdx].NumPages = want;
        fl->SlabCount = ++slabIdx;

        const ULONGLONG basePfn = static_cast<ULONGLONG>(pa.QuadPart) >> PVR_MMU_PAGE_SHIFT;
        for (ULONG p = 0u; p < want; ++p) {
            pfns[allocated + p] = static_cast<ULONG>(basePfn + p);
        }
        allocated += want;
    }

    if (allocated < initPages) {
        ExFreePoolWithTag(pfns, 'lFxS');
        FreeFlSlabs(fl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    const ULONGLONG tableOffset = static_cast<ULONGLONG>(maxPages - initPages) * sizeof(ULONG);
    NTSTATUS ws = SunxiGpuVmWriteGuestData(&gpu->Mem, vmHandle, baseDevAddr + tableOffset, pfns, pfnBytes);
    ExFreePoolWithTag(pfns, 'lFxS');
    if (!NT_SUCCESS(ws)) {
        FreeFlSlabs(fl);
        return ws;
    }
    return STATUS_SUCCESS;
}

/* The firmware objects of an HWRT data set: one allocation, three views. */
static NTSTATUS AllocHwrtFwObjs(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_FW_HWRT_OBJ *slot)
{
    const ULONG cmnBytes  = (static_cast<ULONG>(sizeof(PVR_FWIF_HWRTDATA_COMMON)) + 63u) & ~63u;
    const ULONG dataBytes = (static_cast<ULONG>(sizeof(PVR_FWIF_HWRTDATA)) + 63u) & ~63u;
    NTSTATUS s = SunxiGpuFwAllocObj(&gpu->FwRt, cmnBytes + 2u * dataBytes, true, &slot->Block);
    if (!NT_SUCCESS(s)) return s;

    const auto view = [slot](SUNXI_GPU_FW_MEM *v, ULONG off, ULONG size) {
        v->Cpu = slot->Block.Cpu + off;
        v->Phys.QuadPart = slot->Block.Phys.QuadPart + off;
        v->Size = size;
        v->FwOffset = slot->Block.FwOffset + off;
        v->FwAddr = slot->Block.FwAddr + off;
    };
    view(&slot->Common, 0u, cmnBytes);
    view(&slot->Data[0], cmnBytes, dataBytes);
    view(&slot->Data[1], cmnBytes + dataBytes, dataBytes);
    return STATUS_SUCCESS;
}

static VOID FreeHwrtFwObjs(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_FW_HWRT_OBJ *slot)
{
    SunxiGpuFwFreeObj(&gpu->FwRt, &slot->Block);
    RtlZeroMemory(&slot->Common, sizeof(slot->Common));
    RtlZeroMemory(slot->Data, sizeof(slot->Data));
}

/*
 * Write the firmware view of an HWRT data set (common block + both buffers)
 * from the creation parameters kept in slot->Req. Used at creation and again
 * after a hard reset, where the firmware forgot all partial-render state.
 */
VOID InitHwrtFwObjs(SUNXI_GPU_FW_HWRT_OBJ *slot, ULONG localFlFwAddr, ULONG globalFlFwAddr)
{
    const SUNXI_GPU_ESC_HWRT_CREATE *req = &slot->Req;
    auto *cmn = reinterpret_cast<PVR_FWIF_HWRTDATA_COMMON *>(slot->Common.Cpu);
    RtlZeroMemory(cmn, sizeof(*cmn));
    cmn->geom_caches_need_zeroing = 1u;
    cmn->screen_pixel_max = req->screen_pixel_max;
    cmn->multi_sample_ctl = req->multi_sample_ctl;
    cmn->flipped_multi_sample_ctl = req->flipped_multi_sample_ctl;
    cmn->tpc_stride = req->tpc_stride;
    cmn->tpc_size = req->tpc_size;
    cmn->te_screen = req->te_screen;
    cmn->mtile_stride = req->mtile_stride;
    cmn->teaa = req->teaa;
    cmn->te_mtile1 = req->te_mtile1;
    cmn->te_mtile2 = req->te_mtile2;
    cmn->isp_merge_lower_x = req->isp_merge_lower_x;
    cmn->isp_merge_lower_y = req->isp_merge_lower_y;
    cmn->isp_merge_upper_x = req->isp_merge_upper_x;
    cmn->isp_merge_upper_y = req->isp_merge_upper_y;
    cmn->isp_merge_scale_x = req->isp_merge_scale_x;
    cmn->isp_merge_scale_y = req->isp_merge_scale_y;
    cmn->rgn_header_size = req->rgn_header_size;
    cmn->isp_mtile_size = req->isp_mtile_size;

    for (ULONG b = 0; b < 2u; ++b) {
        PvrFwifInitHwrtData(
            reinterpret_cast<PVR_FWIF_HWRTDATA *>(slot->Data[b].Cpu),
            slot->Common.FwAddr,
            localFlFwAddr,
            globalFlFwAddr,
            req->pm_mlist_dev_addr[b],
            req->vheap_table_dev_addr,
            req->tail_ptrs_dev_addr,
            req->macrotile_array_dev_addr[b],
            req->rgn_header_dev_addr[b],
            req->rtc_dev_addr,
            req->max_rts);
    }
}

/*
 * Write the firmware common context(s) of a context whose queues already own
 * their client CCB and state buffers. Used at creation and after a hard reset.
 */
VOID InitCtxFwObjs(SUNXI_GPU_FW_CTX_OBJ *slot, ULONG memCtxFwAddr)
{
    slot->Primary.Prio = slot->Secondary.Prio = slot->Priority;
    if (slot->CtxType == 1u) {
        auto *rc = reinterpret_cast<PVR_FWIF_FWRENDERCONTEXT *>(slot->CtxObj.Cpu);
        PvrFwifInitCommonContext(
            &rc->geom_context,
            slot->Primary.CccbCtrl.FwAddr,
            slot->Primary.CccbRing.FwAddr,
            slot->Primary.CtxState.FwAddr,
            memCtxFwAddr,
            PVR_FWIF_DM_GEOM, slot->Priority, slot->CtxHandle, g_SunxiGpuFwDeadlineMs);
        PvrFwifInitCommonContext(
            &rc->frag_context,
            slot->Secondary.CccbCtrl.FwAddr,
            slot->Secondary.CccbRing.FwAddr,
            slot->Secondary.CtxState.FwAddr,
            memCtxFwAddr,
            PVR_FWIF_DM_FRAG, slot->Priority, slot->CtxHandle, g_SunxiGpuFwDeadlineMs);
        if (slot->StaticStateBytes == sizeof(PVR_FWIF_GEOM_REGS_CSWITCH)) {
            RtlCopyMemory(&rc->static_render_state.ctxswitch_regs[0], slot->StaticState,
                          sizeof(PVR_FWIF_GEOM_REGS_CSWITCH));
        }
        if (slot->Primary.CtxState.Cpu && slot->CallstackAddr != 0ULL) {
            auto *gs = reinterpret_cast<PVR_FWIF_GEOM_CTX_STATE *>(slot->Primary.CtxState.Cpu);
            gs->geom_core[0].vdm_call_stack_ptr_init = slot->CallstackAddr;
        }
    } else if (slot->CtxType == 2u) {
        auto *cc = reinterpret_cast<PVR_FWIF_FWCOMPUTECONTEXT *>(slot->CtxObj.Cpu);
        PvrFwifInitCommonContext(
            &cc->cdm_context,
            slot->Primary.CccbCtrl.FwAddr,
            slot->Primary.CccbRing.FwAddr,
            slot->Primary.CtxState.FwAddr,
            memCtxFwAddr,
            PVR_FWIF_DM_CDM, slot->Priority, slot->CtxHandle, g_SunxiGpuFwDeadlineMs);
        if (slot->StaticStateBytes == sizeof(PVR_FWIF_CDM_REGS_CSWITCH)) {
            RtlCopyMemory(&cc->static_compute_state, slot->StaticState,
                          sizeof(PVR_FWIF_CDM_REGS_CSWITCH));
        }
    } else {
        const ULONG dmId = (slot->CtxType == 4u) ? PVR_FWIF_DM_FRAG : PVR_FWIF_DM_TDM;
        auto *tc = reinterpret_cast<PVR_FWIF_FWTDMCONTEXT *>(slot->CtxObj.Cpu);
        PvrFwifInitCommonContext(
            &tc->tdm_context,
            slot->Primary.CccbCtrl.FwAddr,
            slot->Primary.CccbRing.FwAddr,
            slot->Primary.CtxState.FwAddr,
            memCtxFwAddr,
            dmId, slot->Priority, slot->CtxHandle, g_SunxiGpuFwDeadlineMs);
    }
}

/* Rewind a queue's client CCB (both offsets to 0, ring cleared) and clear its saved state. */
VOID RewindQueue(SUNXI_GPU_FW_QUEUE *q)
{
    if (!q || !q->Active) return;
    if (q->CtxState.Cpu && q->CtxState.Size) RtlZeroMemory(q->CtxState.Cpu, q->CtxState.Size);
    (void)PvrCccbInit(&q->Writer,
                      reinterpret_cast<PVR_FWIF_CCCB_CTL *>(q->CccbCtrl.Cpu),
                      q->CccbRing.Cpu,
                      kSunxiGpuCccbBytes);
}

} // namespace sunxi_gpu_submit

using namespace sunxi_gpu_submit;

VOID SunxiGpuSubmitDetachFw(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Submit.Initialized) return;
    auto *m = &gpu->Submit;

    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);

    /*
     * Adapter teardown: the firmware is stopped right after this, so a
     * cleanup that does not complete at once is not waited for. With the
     * default 20 retries x 1 s per object, a desktop full of contexts (every
     * D3D process has several) held PnP stop for minutes and the driver
     * update failed (1.0.0.40 -> .41). One short attempt each, and none at
     * all once the 2 s budget is spent.
     */
    const ULONGLONG deadline = KeQueryInterruptTime() + 2000ull * 10000ull;
    ULONG cleanSent = 0u, cleanSkipped = 0u, cleanFailed = 0u;
    auto teardownCleanup = [&](ULONG type, ULONG fwAddr) {
        if (fwAddr == 0u) return;
        if (KeQueryInterruptTime() >= deadline) { ++cleanSkipped; return; }
        ++cleanSent;
        if (!NT_SUCCESS(SendCleanupCmd(gpu, type, fwAddr, 1u, 50u))) ++cleanFailed;
    };

    for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i) {
        if (!m->Ctxs[i].InUse) continue;
        if (m->Ctxs[i].Primary.Active) {
            teardownCleanup(PVR_CLEANUP_FWCOMMONCONTEXT,
                            m->Ctxs[i].CtxObj.FwAddr + m->Ctxs[i].Primary.CtxOffset);
            FreeQueue(gpu, &m->Ctxs[i].Primary);
        }
        if (m->Ctxs[i].Secondary.Active) {
            teardownCleanup(PVR_CLEANUP_FWCOMMONCONTEXT,
                            m->Ctxs[i].CtxObj.FwAddr + m->Ctxs[i].Secondary.CtxOffset);
            FreeQueue(gpu, &m->Ctxs[i].Secondary);
        }
        SunxiGpuFwFreeObj(&gpu->FwRt, &m->Ctxs[i].CtxObj);
        m->Ctxs[i].InUse = false;
    }

    for (ULONG i = 0; i < kSunxiGpuMaxHwrts; ++i) {
        if (!m->Hwrts[i].InUse) continue;
        for (ULONG b = 0; b < 2u; ++b) {
            teardownCleanup(PVR_CLEANUP_HWRTDATA, m->Hwrts[i].Data[b].FwAddr);
        }
        FreeHwrtFwObjs(gpu, &m->Hwrts[i]);
        m->Hwrts[i].InUse = false;
    }

    for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) {
        if (!m->FreeLists[i].InUse) continue;
        teardownCleanup(PVR_CLEANUP_FREELIST, m->FreeLists[i].FreeList.FwAddr);
        SunxiGpuFwFreeObj(&gpu->FwRt, &m->FreeLists[i].FreeList);
        FreeFlSlabs(&m->FreeLists[i]);
        m->FreeLists[i].InUse = false;
    }

    SunxiGpuLog(
        "SUNXI_GPU: DetachFw cleanups sent=%lu failed=%lu skipped=%lu (2 s budget)\n",
        cleanSent, cleanFailed, cleanSkipped);

    for (ULONG i = 0; i < kSunxiGpuMaxFwVms; ++i) {
        if (!m->Vms[i].InUse) continue;
        SunxiGpuFwFreeObj(&gpu->FwRt, &m->Vms[i].MemCtx);
        m->Vms[i].InUse = false;
    }

    if (m->FencePage.Cpu) {
        SunxiGpuFwFreeObj(&gpu->FwRt, &m->FencePage);
    }

    KeReleaseMutex(&m->Lock, FALSE);

    /* Ask firmware for clean POW_OFF so DEVACTIVE can drop before soft-reset. */
    if (IsFwReady(gpu)) {
        KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
        (void)SunxiGpuFwPowerOff(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked);
        KeReleaseMutex(&gpu->SubmitLock, FALSE);
    }
}

NTSTATUS SunxiGpuSubmitRegisterVm(SUNXI_GPU_BACKEND *gpu, ULONG vmHandle, ULONGLONG pcPhysAddr)
{
    if (!gpu || !gpu->Submit.Initialized || vmHandle == 0u || pcPhysAddr == 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!IsFwMemReady(gpu)) return STATUS_SUCCESS; /* Deferred until FW boots */

    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);

    SUNXI_GPU_FW_VM_OBJ *slot = FindVm(m, vmHandle);
    if (!slot) {
        for (ULONG i = 0; i < kSunxiGpuMaxFwVms; ++i) {
            if (!m->Vms[i].InUse) { slot = &m->Vms[i]; break; }
        }
    }
    if (!slot) {
        ++m->StatTableFull[kStatVm];
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (!slot->InUse) {
        NTSTATUS s = SunxiGpuFwAllocObj(&gpu->FwRt, sizeof(PVR_FWIF_FWMEMCONTEXT), true, &slot->MemCtx);
        if (!NT_SUCCESS(s)) {
            ++m->StatAllocFailed[kStatVm];
            KeReleaseMutex(&m->Lock, FALSE);
            return s;
        }
        slot->InUse = true;
        slot->VmHandle = vmHandle;
        slot->OwnerPid = PsGetCurrentProcessId();
        NoteCreated(m, kStatVm);
    }

    slot->PcPhysAddr = pcPhysAddr;
    PvrFwifInitMemContext(reinterpret_cast<PVR_FWIF_FWMEMCONTEXT *>(slot->MemCtx.Cpu), pcPhysAddr);
    KeMemoryBarrier();
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);

    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitUnregisterVm(SUNXI_GPU_BACKEND *gpu, ULONG vmHandle)
{
    if (!gpu || !gpu->Submit.Initialized || vmHandle == 0u) return STATUS_INVALID_PARAMETER;
    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    if (auto *slot = FindVm(m, vmHandle)) {
        SunxiGpuFwFreeObj(&gpu->FwRt, &slot->MemCtx);
        slot->InUse = false;
        slot->VmHandle = 0u;
        SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    }
    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitCreateFreeList(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_ESC_FREELIST_CREATE *req,
    ULONG *outHandle)
{
    if (!gpu || !req || !outHandle) return STATUS_INVALID_PARAMETER;
    if (!IsFwMemReady(gpu)) return STATUS_DEVICE_NOT_READY;
    if (req->max_pages == 0u || req->init_pages == 0u || req->init_pages > req->max_pages ||
        req->max_pages > 65536u || req->grow_pages > req->max_pages ||
        req->base_dev_addr >= PVR_MMU_VA_MAX || (req->base_dev_addr & 3ULL) != 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }

    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);

    auto *vm = FindVm(m, req->vm_handle);
    if (!vm) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_NOT_FOUND;
    }
    if (!OwnedByCaller(vm->OwnerPid, "address space", req->vm_handle)) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    SUNXI_GPU_FW_FL_OBJ *slot = nullptr;
    for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) {
        if (!m->FreeLists[i].InUse) { slot = &m->FreeLists[i]; break; }
    }
    if (!slot) {
        ++m->StatTableFull[kStatFl];
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS s = SunxiGpuFwAllocObj(&gpu->FwRt, sizeof(PVR_FWIF_FREELIST), true, &slot->FreeList);
    if (!NT_SUCCESS(s)) {
        ++m->StatAllocFailed[kStatFl];
        KeReleaseMutex(&m->Lock, FALSE);
        return s;
    }

    slot->SlabCount = 0u;
    s = AllocAndPopulateFlPages(gpu, slot, req->vm_handle, req->base_dev_addr, req->init_pages, req->max_pages);
    if (!NT_SUCCESS(s)) {
        ++m->StatAllocFailed[kStatFl];
        SunxiGpuFwFreeObj(&gpu->FwRt, &slot->FreeList);
        KeReleaseMutex(&m->Lock, FALSE);
        return s;
    }

    const ULONG h = m->NextFreeListHandle++;
    slot->InUse = true;
    NoteCreated(m, kStatFl);
    slot->Handle = h;
    slot->VmHandle = req->vm_handle;
    slot->OwnerPid = PsGetCurrentProcessId();
    slot->BaseDevAddr = req->base_dev_addr;
    slot->InitPages = req->init_pages;
    slot->MaxPages = req->max_pages;
    slot->GrowPages = req->grow_pages;
    slot->CurPages = req->init_pages;

    PvrFwifInitFreeList(
        reinterpret_cast<PVR_FWIF_FREELIST *>(slot->FreeList.Cpu),
        req->base_dev_addr,
        req->init_pages,
        req->max_pages,
        req->grow_pages,
        h);
    KeMemoryBarrier();
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);

    *outHandle = h;
    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitDestroyFreeList(SUNXI_GPU_BACKEND *gpu, ULONG flHandle)
{
    if (!gpu || flHandle == 0u) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    auto *slot = FindFl(m, flHandle);
    if (!slot) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_NOT_FOUND;
    }
    const ULONG fwAddr = slot->FreeList.FwAddr;
    KeReleaseMutex(&m->Lock, FALSE);

    (void)SendCleanupCmd(gpu, PVR_CLEANUP_FREELIST, fwAddr);

    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    if ((slot = FindFl(m, flHandle)) != nullptr) {
        SunxiGpuFwFreeObj(&gpu->FwRt, &slot->FreeList);
        FreeFlSlabs(slot);
        slot->InUse = false;
        slot->Handle = 0u;
        SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    }
    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitCreateHwrt(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_ESC_HWRT_CREATE *req,
    ULONG *outHandle)
{
    if (!gpu || !req || !outHandle) return STATUS_INVALID_PARAMETER;
    if (!IsFwMemReady(gpu)) return STATUS_DEVICE_NOT_READY;

    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);

    auto *vm = FindVm(m, req->vm_handle);
    if (!vm) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_NOT_FOUND;
    }
    if (!OwnedByCaller(vm->OwnerPid, "address space", req->vm_handle)) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    auto *localFl  = FindFl(m, req->local_freelist_handle);
    auto *globalFl = (req->global_freelist_handle != 0u) ? FindFl(m, req->global_freelist_handle) : nullptr;
    if (!localFl || (req->global_freelist_handle != 0u && !globalFl)) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_NOT_FOUND;
    }
    if (!OwnedByCaller(localFl->OwnerPid, "free list", localFl->Handle) ||
        (globalFl && !OwnedByCaller(globalFl->OwnerPid, "free list", globalFl->Handle))) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    SUNXI_GPU_FW_HWRT_OBJ *slot = nullptr;
    for (ULONG i = 0; i < kSunxiGpuMaxHwrts; ++i) {
        if (!m->Hwrts[i].InUse) { slot = &m->Hwrts[i]; break; }
    }
    if (!slot) {
        ++m->StatTableFull[kStatHwrt];
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS s = AllocHwrtFwObjs(gpu, slot);
    if (!NT_SUCCESS(s)) {
        ++m->StatAllocFailed[kStatHwrt];
        KeReleaseMutex(&m->Lock, FALSE);
        return s;
    }

    slot->Req = *req;
    InitHwrtFwObjs(slot, localFl->FreeList.FwAddr, globalFl ? globalFl->FreeList.FwAddr : 0u);

    const ULONG h = m->NextHwrtHandle++;
    slot->InUse = true;
    NoteCreated(m, kStatHwrt);
    slot->Handle = h;
    slot->VmHandle = req->vm_handle;
    slot->OwnerPid = PsGetCurrentProcessId();
    slot->LocalFlHandle = req->local_freelist_handle;
    slot->GlobalFlHandle = req->global_freelist_handle;
    slot->LastJobFence[0] = 0ULL;
    slot->LastJobFence[1] = 0ULL;

    KeMemoryBarrier();
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    *outHandle = h;
    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitDestroyHwrt(SUNXI_GPU_BACKEND *gpu, ULONG hwrtHandle)
{
    if (!gpu || hwrtHandle == 0u) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    auto *slot = FindHwrt(m, hwrtHandle);
    if (!slot) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_NOT_FOUND;
    }
    const ULONG fw0 = slot->Data[0].FwAddr;
    const ULONG fw1 = slot->Data[1].FwAddr;
    KeReleaseMutex(&m->Lock, FALSE);

    (void)SendCleanupCmd(gpu, PVR_CLEANUP_HWRTDATA, fw0);
    (void)SendCleanupCmd(gpu, PVR_CLEANUP_HWRTDATA, fw1);

    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    if ((slot = FindHwrt(m, hwrtHandle)) != nullptr) {
        FreeHwrtFwObjs(gpu, slot);
        slot->InUse = false;
        slot->Handle = 0u;
        SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    }
    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitRegisterCtx(
    SUNXI_GPU_BACKEND *gpu,
    ULONG ctxHandle,
    ULONG vmHandle,
    ULONG ctxType,
    ULONG priority,
    ULONGLONG callstackAddr,
    const VOID *staticState,
    ULONG staticStateBytes)
{
    if (!gpu || !gpu->Submit.Initialized || ctxHandle == 0u) return STATUS_INVALID_PARAMETER;
    if (!IsFwMemReady(gpu)) return STATUS_SUCCESS; /* Deferred when FW not booted */
    if (staticStateBytes > sizeof(PVR_FWIF_GEOM_REGS_CSWITCH)) return STATUS_INVALID_PARAMETER;
    if (staticStateBytes != 0u && !staticState) return STATUS_INVALID_PARAMETER;

    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);

    auto *vm = FindVm(m, vmHandle);
    if (!vm) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_NOT_FOUND;
    }
    if (!OwnedByCaller(vm->OwnerPid, "address space", vmHandle)) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    SUNXI_GPU_FW_CTX_OBJ *slot = nullptr;
    for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i) {
        if (!m->Ctxs[i].InUse) { slot = &m->Ctxs[i]; break; }
    }
    if (!slot) {
        ++m->StatTableFull[kStatCtx];
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ULONG objBytes = 0u;
    if (ctxType == 1u)      objBytes = sizeof(PVR_FWIF_FWRENDERCONTEXT);
    else if (ctxType == 2u) objBytes = sizeof(PVR_FWIF_FWCOMPUTECONTEXT);
    else if (ctxType == 3u || ctxType == 4u) objBytes = sizeof(PVR_FWIF_FWTDMCONTEXT);
    else {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS s = SunxiGpuFwAllocObj(&gpu->FwRt, objBytes, true, &slot->CtxObj);
    if (!NT_SUCCESS(s)) {
        ++m->StatAllocFailed[kStatCtx];
        KeReleaseMutex(&m->Lock, FALSE);
        return s;
    }

    if (ctxType == 1u) {
        s = InitQueue(gpu, &slot->Primary, PVR_FWIF_DM_GEOM, 0u, sizeof(PVR_FWIF_GEOM_CTX_STATE));
        if (NT_SUCCESS(s)) {
            s = InitQueue(gpu, &slot->Secondary, PVR_FWIF_DM_FRAG,
                          sizeof(PVR_FWIF_FWCOMMONCONTEXT), sizeof(PVR_FWIF_FRAG_CTX_STATE));
        }
    } else if (ctxType == 2u) {
        s = InitQueue(gpu, &slot->Primary, PVR_FWIF_DM_CDM, 0u, sizeof(PVR_FWIF_COMPUTE_CTX_STATE));
    } else {
        const ULONG dmId = (ctxType == 4u) ? PVR_FWIF_DM_FRAG : PVR_FWIF_DM_TDM;
        /* TQ_3D (ctxType == 4) runs on FRAG DM and needs a frag ctx state buffer when FRAG CSW is enabled. */
        const ULONG stateBytes = (ctxType == 4u) ? sizeof(PVR_FWIF_FRAG_CTX_STATE) : 0u;
        s = InitQueue(gpu, &slot->Primary, dmId, 0u, stateBytes);
    }

    if (!NT_SUCCESS(s)) {
        ++m->StatAllocFailed[kStatCtx];
        FreeQueue(gpu, &slot->Secondary);
        FreeQueue(gpu, &slot->Primary);
        SunxiGpuFwFreeObj(&gpu->FwRt, &slot->CtxObj);
        KeReleaseMutex(&m->Lock, FALSE);
        return s;
    }

    slot->CtxHandle = ctxHandle;
    slot->VmHandle = vmHandle;
    slot->OwnerPid = PsGetCurrentProcessId();
    slot->CtxType = ctxType;
    slot->Priority = priority;
    slot->CallstackAddr = (ctxType == 1u) ? callstackAddr : 0ULL;
    slot->StaticStateBytes = 0u;
    RtlZeroMemory(slot->StaticState, sizeof(slot->StaticState));
    if (staticState && staticStateBytes > 0u) {
        const ULONG wantBytes = (ctxType == 1u) ? sizeof(PVR_FWIF_GEOM_REGS_CSWITCH)
                              : (ctxType == 2u) ? sizeof(PVR_FWIF_CDM_REGS_CSWITCH)
                              : 0u;
        if (wantBytes != 0u && staticStateBytes == wantBytes) {
            RtlCopyMemory(slot->StaticState, staticState, wantBytes);
            slot->StaticStateBytes = wantBytes;
        }
    }
    slot->ResetHits = 0u;
    slot->LastHitReset = 0u;
    slot->LastHitTime = 0ULL;
    slot->Faulty = false;
    slot->LastFence = 0ULL;
    slot->LastBehind = false;
    slot->BoostHits = 0u;
    slot->BoostTime = 0ULL;
    InitCtxFwObjs(slot, vm->MemCtx.FwAddr);
    slot->InUse = true;
    NoteCreated(m, kStatCtx);
    KeMemoryBarrier();
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);

    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitUnregisterCtx(SUNXI_GPU_BACKEND *gpu, ULONG ctxHandle)
{
    if (!gpu || !gpu->Submit.Initialized || ctxHandle == 0u) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    auto *m = &gpu->Submit;

    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    auto *slot = FindCtx(m, ctxHandle);
    if (!slot) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_SUCCESS;
    }
    const ULONG priFw = slot->Primary.Active ? (slot->CtxObj.FwAddr + slot->Primary.CtxOffset) : 0u;
    const ULONG secFw = slot->Secondary.Active ? (slot->CtxObj.FwAddr + slot->Secondary.CtxOffset) : 0u;
    KeReleaseMutex(&m->Lock, FALSE);

    if (priFw) (void)SendCleanupCmd(gpu, PVR_CLEANUP_FWCOMMONCONTEXT, priFw);
    if (secFw) (void)SendCleanupCmd(gpu, PVR_CLEANUP_FWCOMMONCONTEXT, secFw);

    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    if ((slot = FindCtx(m, ctxHandle)) != nullptr) {
        if (slot->CtxObj.Cpu) {
            if (slot->CtxType == 1u) {
                const auto *rc = reinterpret_cast<volatile const PVR_FWIF_FWRENDERCONTEXT *>(slot->CtxObj.Cpu);
                if (rc->geom_context.stats_num_stores > 0) m->RetiredGeomStores += static_cast<ULONG>(rc->geom_context.stats_num_stores);
                if (rc->frag_context.stats_num_stores > 0) m->RetiredFragStores += static_cast<ULONG>(rc->frag_context.stats_num_stores);
            } else if (slot->CtxType == 2u) {
                const auto *cc = reinterpret_cast<volatile const PVR_FWIF_FWCOMPUTECONTEXT *>(slot->CtxObj.Cpu);
                if (cc->cdm_context.stats_num_stores > 0) m->RetiredCdmStores += static_cast<ULONG>(cc->cdm_context.stats_num_stores);
            } else if (slot->CtxType == 4u) {
                const auto *tc = reinterpret_cast<volatile const PVR_FWIF_FWTDMCONTEXT *>(slot->CtxObj.Cpu);
                if (tc->tdm_context.stats_num_stores > 0) m->RetiredFragStores += static_cast<ULONG>(tc->tdm_context.stats_num_stores);
            }
        }
        FreeQueue(gpu, &slot->Secondary);
        FreeQueue(gpu, &slot->Primary);
        SunxiGpuFwFreeObj(&gpu->FwRt, &slot->CtxObj);
        slot->InUse = false;
        slot->CtxHandle = 0u;
        slot->CallstackAddr = 0ULL;
        slot->StaticStateBytes = 0u;
        SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    }
    KeReleaseMutex(&m->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitCheckOwner(SUNXI_GPU_BACKEND *gpu, ULONG kind, ULONG handle)
{
    if (!gpu || !gpu->Submit.Initialized) return STATUS_SUCCESS;
    auto *m = &gpu->Submit;
    bool own = true;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    switch (kind) {
    case SunxiGpuSubmitObjVm:
        if (const auto *o = FindVm(m, handle)) own = OwnedByCaller(o->OwnerPid, "address space", handle);
        break;
    case SunxiGpuSubmitObjFreeList:
        if (const auto *o = FindFl(m, handle)) own = OwnedByCaller(o->OwnerPid, "free list", handle);
        break;
    case SunxiGpuSubmitObjHwrt:
        if (const auto *o = FindHwrt(m, handle)) own = OwnedByCaller(o->OwnerPid, "HWRT", handle);
        break;
    case SunxiGpuSubmitObjCtx:
        if (const auto *o = FindCtx(m, handle)) own = OwnedByCaller(o->OwnerPid, "context", handle);
        break;
    default:
        break;
    }
    KeReleaseMutex(&m->Lock, FALSE);
    return own ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;
}

ULONG SunxiGpuSubmitReapDeadPids(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Submit.Initialized) return 0u;
    auto *m = &gpu->Submit;
    ULONG reaped = 0u;

    /* Collect handles belonging to exited processes under Lock, then destroy via normal cleanup paths. */
    ULONG deadCtxs[64] = {}; ULONG nDeadCtxs = 0u;
    ULONG deadHwrts[64] = {}; ULONG nDeadHwrts = 0u;
    ULONG deadFls[64] = {}; ULONG nDeadFls = 0u;
    ULONG deadVms[64] = {}; ULONG nDeadVms = 0u;

    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs && nDeadCtxs < 64u; ++i) {
        if (m->Ctxs[i].InUse && IsSubmitPidDead(m->Ctxs[i].OwnerPid)) deadCtxs[nDeadCtxs++] = m->Ctxs[i].CtxHandle;
    }
    for (ULONG i = 0; i < kSunxiGpuMaxHwrts && nDeadHwrts < 64u; ++i) {
        if (m->Hwrts[i].InUse && IsSubmitPidDead(m->Hwrts[i].OwnerPid)) deadHwrts[nDeadHwrts++] = m->Hwrts[i].Handle;
    }
    for (ULONG i = 0; i < kSunxiGpuMaxFreeLists && nDeadFls < 64u; ++i) {
        if (m->FreeLists[i].InUse && IsSubmitPidDead(m->FreeLists[i].OwnerPid)) deadFls[nDeadFls++] = m->FreeLists[i].Handle;
    }
    for (ULONG i = 0; i < kSunxiGpuMaxFwVms && nDeadVms < 64u; ++i) {
        if (m->Vms[i].InUse && IsSubmitPidDead(m->Vms[i].OwnerPid)) deadVms[nDeadVms++] = m->Vms[i].VmHandle;
    }
    KeReleaseMutex(&m->Lock, FALSE);

    for (ULONG i = 0; i < nDeadCtxs; ++i)  { (void)SunxiGpuSubmitUnregisterCtx(gpu, deadCtxs[i]); ++reaped; }
    for (ULONG i = 0; i < nDeadHwrts; ++i) { (void)SunxiGpuSubmitDestroyHwrt(gpu, deadHwrts[i]); ++reaped; }
    for (ULONG i = 0; i < nDeadFls; ++i)   { (void)SunxiGpuSubmitDestroyFreeList(gpu, deadFls[i]); ++reaped; }
    for (ULONG i = 0; i < nDeadVms; ++i)   { (void)SunxiGpuSubmitUnregisterVm(gpu, deadVms[i]); ++reaped; }
    return reaped;
}

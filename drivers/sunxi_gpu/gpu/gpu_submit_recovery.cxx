/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_submit_internal.hxx"

using namespace sunxi_gpu_submit;

VOID SunxiGpuSubmitDumpDiag(SUNXI_GPU_BACKEND *gpu, const char *reason)
{
    if (!gpu) return;
    const ULONGLONG nextSeq = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0));
    const ULONGLONG doneSeq = SunxiGpuSubmitPollFence(gpu);
    ULONG kRoff = 0u, kWoff = 0u, cmdsExec = 0u;
    if (gpu->FwBooted && gpu->FwRt.KccbCtrl.Cpu) {
        const auto *kctrl = reinterpret_cast<volatile const PVR_CCB_CTRL *>(gpu->FwRt.KccbCtrl.Cpu);
        kRoff = kctrl->read_offset;
        kWoff = kctrl->write_offset;
    }
    if (gpu->FwBooted && gpu->FwRt.OsData.Cpu) {
        const auto *osdata = reinterpret_cast<volatile const PVR_FWIF_OSDATA *>(gpu->FwRt.OsData.Cpu);
        cmdsExec = osdata->kccb_cmds_executed;
    }
    SunxiGpuLog(
        "SUNXI_KMD[%s]: FW booted=%u nextFence=%llu doneFence=%llu kccb(r=%lu w=%lu exec=%lu)\n",
        reason ? reason : "diag",
        gpu->FwBooted ? 1u : 0u,
        nextSeq, doneSeq, kRoff, kWoff, cmdsExec);
    if (gpu->Submit.Initialized && gpu->Submit.FencePage.Cpu && doneSeq < nextSeq) {
        ULONG printed = 0u;
        for (ULONGLONG f = doneSeq + 1ULL; f <= nextSeq && printed < 4u; ++f) {
            const ULONG slot = static_cast<ULONG>(f & (kSunxiGpuFenceSlotCount - 1u));
            const ULONG val = *FenceSlotPtr(&gpu->Submit, slot);
            if (val != PVR_SYNC_STATE_SIGNALED) {
                SunxiGpuLog(
                    "SUNXI_KMD[%s]: pending pvr fence=%llu slot=%lu slotSeq=%llu val=0x%lx\n",
                    reason ? reason : "diag",
                    f, slot, gpu->Submit.FenceSlotSeq[slot], val);
                ++printed;
            }
        }
    }
}

VOID SunxiGpuSubmitGetStats(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_ESC_STATS *out)
{
    if (!gpu || !out) return;
    static const ULONG kLimits[SUNXI_GPU_STATS_KINDS] = {
        kSunxiGpuMaxFwVms, kSunxiGpuMaxFreeLists, kSunxiGpuMaxHwrts, kSunxiGpuMaxFwCtxs,
    };
    auto *m = &gpu->Submit;
    for (ULONG k = 0; k < SUNXI_GPU_STATS_KINDS; ++k) out->limit[k] = kLimits[k];
    if (m->Initialized) {
        KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
        for (ULONG k = 0; k < SUNXI_GPU_STATS_KINDS; ++k) {
            out->in_use[k] = CountInUse(m, k);
            out->peak[k] = m->StatPeak[k];
            out->table_full[k] = m->StatTableFull[k];
            out->alloc_failed[k] = m->StatAllocFailed[k];
        }
        KeReleaseMutex(&m->Lock, FALSE);
    }
    ULONG used = 0u, total = 0u;
    SunxiGpuFwGetHeapPages(&gpu->FwRt, &used, &total);
    out->fw_heap_pages_used = used;
    out->fw_heap_pages_peak = gpu->FwRt.DynPagesPeak;
    out->fw_heap_pages_total = total;
}

VOID SunxiGpuSubmitGetCtxSwitchStats(
    SUNXI_GPU_BACKEND *gpu,
    ULONG *outGeomStores,
    ULONG *outFragStores,
    ULONG *outCdmStores,
    ULONG *outHighPrioCtxs)
{
    ULONG g = 0u, f = 0u, c = 0u, hi = 0u;
    if (gpu && gpu->Submit.Initialized) {
        auto *m = &gpu->Submit;
        KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
        g = m->RetiredGeomStores;
        f = m->RetiredFragStores;
        c = m->RetiredCdmStores;
        for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i) {
            const auto *ctx = &m->Ctxs[i];
            if (!ctx->InUse) continue;
            if (ctx->Priority >= 2u) ++hi;
            if (!ctx->CtxObj.Cpu) continue;
            if (ctx->CtxType == 1u) {
                const auto *rc = reinterpret_cast<volatile const PVR_FWIF_FWRENDERCONTEXT *>(ctx->CtxObj.Cpu);
                if (rc->geom_context.stats_num_stores > 0) g += static_cast<ULONG>(rc->geom_context.stats_num_stores);
                if (rc->frag_context.stats_num_stores > 0) f += static_cast<ULONG>(rc->frag_context.stats_num_stores);
            } else if (ctx->CtxType == 2u) {
                const auto *cc = reinterpret_cast<volatile const PVR_FWIF_FWCOMPUTECONTEXT *>(ctx->CtxObj.Cpu);
                if (cc->cdm_context.stats_num_stores > 0) c += static_cast<ULONG>(cc->cdm_context.stats_num_stores);
            } else if (ctx->CtxType == 4u) {
                const auto *tc = reinterpret_cast<volatile const PVR_FWIF_FWTDMCONTEXT *>(ctx->CtxObj.Cpu);
                if (tc->tdm_context.stats_num_stores > 0) f += static_cast<ULONG>(tc->tdm_context.stats_num_stores);
            }
        }
        KeReleaseMutex(&m->Lock, FALSE);
    }
    if (outGeomStores) *outGeomStores = g;
    if (outFragStores) *outFragStores = f;
    if (outCdmStores) *outCdmStores = c;
    if (outHighPrioCtxs) *outHighPrioCtxs = hi;
}

VOID SunxiGpuSubmitGetCounts(SUNXI_GPU_BACKEND *gpu, ULONG *outVms, ULONG *outCtxs, ULONG *outFls)
{
    ULONG vms = 0u, ctxs = 0u, fls = 0u;
    if (gpu && gpu->Submit.Initialized) {
        auto *m = &gpu->Submit;
        KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
        for (ULONG i = 0; i < kSunxiGpuMaxFwVms; ++i)     if (m->Vms[i].InUse)       ++vms;
        for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i)    if (m->Ctxs[i].InUse)      ++ctxs;
        for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) if (m->FreeLists[i].InUse) ++fls;
        KeReleaseMutex(&m->Lock, FALSE);
    }
    if (outVms)  *outVms  = vms;
    if (outCtxs) *outCtxs = ctxs;
    if (outFls)  *outFls  = fls;
}

/*
 * Put a free list back into its creation state: the page-number table holds
 * the pages populated at creation again, and the firmware structure says that
 * all of them are free. The KMD never grows free lists, so this is the full
 * state. Submit.Lock held.
 */
static NTSTATUS RebuildFreeListLocked(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_FW_FL_OBJ *fl)
{
    /* Every page the list has now (CurPages: the initial ones and what
     * FREELIST_GROW added), not only the initial ones. */
    const ULONG pages = fl ? fl->CurPages : 0u;
    if (!fl || !fl->FreeList.Cpu || pages == 0u || pages > fl->MaxPages) {
        return STATUS_NOT_FOUND;
    }
    const SIZE_T pfnBytes = static_cast<SIZE_T>(pages) * sizeof(ULONG);
    auto *pfns = static_cast<ULONG *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, pfnBytes, 'lFxS'));
    if (!pfns) return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS ws;
    ULONG n = 0u;
    for (ULONG s = 0; s < fl->SlabCount && s < kSunxiGpuMaxFlSlabs; ++s) {
        const ULONGLONG basePfn =
            static_cast<ULONGLONG>(fl->Slabs[s].Phys.QuadPart) >> PVR_MMU_PAGE_SHIFT;
        for (ULONG p = 0; p < fl->Slabs[s].NumPages && n < pages; ++p) {
            pfns[n++] = static_cast<ULONG>(basePfn + p);
        }
    }
    if (n == pages) {
        const ULONGLONG tableOffset =
            static_cast<ULONGLONG>(fl->MaxPages - pages) * sizeof(ULONG);
        ws = SunxiGpuVmWriteGuestData(&gpu->Mem, fl->VmHandle, fl->BaseDevAddr + tableOffset,
                                      pfns, pfnBytes);
    } else {
        ws = STATUS_DATA_ERROR;
    }
    ExFreePoolWithTag(pfns, 'lFxS');

    if (NT_SUCCESS(ws)) {
        PvrFwifInitFreeList(reinterpret_cast<PVR_FWIF_FREELIST *>(fl->FreeList.Cpu),
                            fl->BaseDevAddr, pages, fl->MaxPages, fl->GrowPages, fl->Handle);
    }
    return ws;
}

/*
 * Adds count pages to a free list: new slabs after the existing ones, their
 * page numbers written just below the current top of the table (the list
 * grows from the high end downward, PvrFwifInitFreeList). On failure the new
 * slabs are freed and the list is as before.
 */
static NTSTATUS GrowFreeListLocked(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_FW_FL_OBJ *fl, ULONG count)
{
    if (!fl || count == 0u || fl->CurPages + count > fl->MaxPages) return STATUS_INVALID_PARAMETER;
    const SIZE_T pfnBytes = static_cast<SIZE_T>(count) * sizeof(ULONG);
    auto *pfns = static_cast<ULONG *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, pfnBytes, 'lFxS'));
    if (!pfns) return STATUS_INSUFFICIENT_RESOURCES;

    const ULONG firstNewSlab = fl->SlabCount;
    ULONG allocated = 0u;
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFFLL; /* 36-bit physical bus ceiling on A733 */
    NTSTATUS s = STATUS_SUCCESS;
    while (allocated < count) {
        if (fl->SlabCount >= kSunxiGpuMaxFlSlabs) { s = STATUS_INSUFFICIENT_RESOURCES; break; }
        const ULONG rem = count - allocated;
        ULONG want = (rem > 256u) ? 256u : rem; /* 1 MiB max contiguous slab */
        PVOID mem = nullptr;
        while (want > 0u) {
            mem = MmAllocateContiguousMemorySpecifyCache(static_cast<SIZE_T>(want) * PVR_MMU_PAGE_SIZE,
                                                         low, high, boundary, MmWriteCombined);
            if (mem) break;
            want >>= 1;
        }
        if (!mem) { s = STATUS_INSUFFICIENT_RESOURCES; break; }
        const PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
        SUNXI_GPU_FW_FL_SLAB *slab = &fl->Slabs[fl->SlabCount++];
        slab->Cpu = static_cast<UCHAR *>(mem);
        slab->Phys = pa;
        slab->NumPages = want;
        const ULONGLONG basePfn = static_cast<ULONGLONG>(pa.QuadPart) >> PVR_MMU_PAGE_SHIFT;
        for (ULONG p = 0u; p < want; ++p) pfns[allocated + p] = static_cast<ULONG>(basePfn + p);
        allocated += want;
    }
    if (NT_SUCCESS(s)) {
        const ULONGLONG tableOffset = static_cast<ULONGLONG>(fl->MaxPages - fl->CurPages - count) * sizeof(ULONG);
        s = SunxiGpuVmWriteGuestData(&gpu->Mem, fl->VmHandle, fl->BaseDevAddr + tableOffset, pfns, pfnBytes);
    }
    ExFreePoolWithTag(pfns, 'lFxS');
    if (!NT_SUCCESS(s)) {
        for (ULONG i = firstNewSlab; i < fl->SlabCount; ++i) {
            if (fl->Slabs[i].Cpu) MmFreeContiguousMemory(fl->Slabs[i].Cpu);
            RtlZeroMemory(&fl->Slabs[i], sizeof(fl->Slabs[i]));
        }
        fl->SlabCount = firstNewSlab;
        return s;
    }
    fl->CurPages += count;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuSubmitDebugStall(SUNXI_GPU_BACKEND *gpu, ULONGLONG *outFence)
{
    if (!gpu || !outFence || !gpu->Submit.Initialized) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    if (!IsFwReady(gpu)) return STATUS_DEVICE_NOT_READY;
    if (!gpu->Submit.FencePage.Cpu) {
        NTSTATUS as = SunxiGpuSubmitAttachFw(gpu);
        if (!NT_SUCCESS(as)) return as;
    }
    auto *m = &gpu->Submit;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    const ULONGLONG cand = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0)) + 1ULL;
    const ULONG candSlot = static_cast<ULONG>(cand & (kSunxiGpuFenceSlotCount - 1u));
    (void)AdvanceCompletedFence(gpu);
    if (m->FenceSlotSeq[candSlot] != 0ULL && *FenceSlotPtr(m, candSlot) != PVR_SYNC_STATE_SIGNALED &&
        *FenceSlotPtr(m, candSlot) != PVR_SYNC_STATE_ERRORED) {
        KeReleaseMutex(&m->Lock, FALSE);
        return STATUS_DEVICE_BUSY;
    }
    const ULONGLONG sig = static_cast<ULONGLONG>(InterlockedIncrement64(&gpu->NextFenceSeq));
    const ULONG slot = static_cast<ULONG>(sig & (kSunxiGpuFenceSlotCount - 1u));
    *FenceSlotPtr(m, slot) = PVR_SYNC_STATE_ACTIVE;
    m->FenceSlotCtx[slot] = 0u;
    m->FenceSlotHwrt[slot] = 0u;
    PublishFenceSlot(m, slot, sig);
    KeReleaseMutex(&m->Lock, FALSE);
    SunxiGpuLog("SUNXI_GPU: DEBUG_STALL: fence %llu (slot %lu) will not complete by itself\n", sig, slot);
    *outFence = sig;
    return STATUS_SUCCESS;
}

VOID SunxiGpuSubmitDumpInFlight(SUNXI_GPU_BACKEND *gpu, const char *reason)
{
    if (!gpu || !gpu->Submit.Initialized || !gpu->Submit.FencePage.Cpu) return;
    auto *m = &gpu->Submit;
    const ULONGLONG done = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->CompletedFenceSeq, 0, 0));
    const ULONGLONG next = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0));
    ULONG printed = 0u;
    for (ULONGLONG f = done + 1ULL; f <= next && printed < 8u; ++f) {
        const ULONG slot = static_cast<ULONG>(f & (kSunxiGpuFenceSlotCount - 1u));
        if (m->FenceSlotSeq[slot] != f) continue;
        const ULONG val = *FenceSlotPtr(m, slot);
        if (val == PVR_SYNC_STATE_SIGNALED) continue;
        const ULONG ctxHandle = m->FenceSlotCtx[slot];
        const SUNXI_GPU_FW_CTX_OBJ *ctx = FindCtx(m, ctxHandle);
        ULONG pr = 0u, pw = 0u, pd = 0u, sr = 0u, sw = 0u, sd = 0u;
        if (ctx && ctx->Primary.Active && ctx->Primary.CccbCtrl.Cpu) {
            const auto *c = reinterpret_cast<volatile const PVR_FWIF_CCCB_CTL *>(ctx->Primary.CccbCtrl.Cpu);
            pr = c->read_offset; pw = c->write_offset; pd = c->dep_offset;
        }
        if (ctx && ctx->Secondary.Active && ctx->Secondary.CccbCtrl.Cpu) {
            const auto *c = reinterpret_cast<volatile const PVR_FWIF_CCCB_CTL *>(ctx->Secondary.CccbCtrl.Cpu);
            sr = c->read_offset; sw = c->write_offset; sd = c->dep_offset;
        }
        /* Two lines: SunxiGpuLog cuts at 255 characters. */
        SunxiGpuLog(
            "SUNXI_GPU[%s]: in flight fence=%llu val=0x%lx ctx=%lu type=%lu pid=%lu hits=%lu\n",
            reason ? reason : "diag", f, val, ctxHandle,
            ctx ? ctx->CtxType : 0ul,
            ctx ? static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(ctx->OwnerPid)) : 0ul,
            ctx ? ctx->ResetHits : 0ul);
        SunxiGpuLog(
            "SUNXI_GPU[%s]:   fence=%llu cccb0(r=%lu w=%lu dep=%lu host_w=%lu) cccb1(r=%lu w=%lu dep=%lu host_w=%lu)\n",
            reason ? reason : "diag", f,
            pr, pw, pd, ctx ? static_cast<ULONG>(ctx->Primary.Writer.write_offset) : 0ul,
            sr, sw, sd, ctx ? static_cast<ULONG>(ctx->Secondary.Writer.write_offset) : 0ul);
        ++printed;
    }
}

ULONG SunxiGpuSubmitResetFwObjects(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Submit.Initialized) return 0u;
    auto *m = &gpu->Submit;
    const ULONG gen = static_cast<ULONG>(InterlockedCompareExchange(&m->ResetGen, 0, 0));
    const ULONGLONG now = KeQueryInterruptTime();

    /*
     * 1. Jobs in flight are lost with the firmware state. Charge them to
     *    their contexts, then complete every checkpoint so that neither a
     *    process nor a later firmware FENCE waits for them.
     */
    ULONG dropped = 0u;
    for (ULONG i = 0; i < kSunxiGpuMaxHwrts; ++i) m->Hwrts[i].InFlightAtReset = false;
    for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) m->FreeLists[i].PinnedAtReset = false;
    if (m->FencePage.Cpu) {
        const ULONGLONG done = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->CompletedFenceSeq, 0, 0));
        const ULONGLONG next = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0));
        for (ULONGLONG f = done + 1ULL; f <= next; ++f) {
            const ULONG slot = static_cast<ULONG>(f & (kSunxiGpuFenceSlotCount - 1u));
            if (m->FenceSlotSeq[slot] != f) continue;
            if (*FenceSlotPtr(m, slot) == PVR_SYNC_STATE_SIGNALED) continue;
            ++dropped;
            /* Its render target was caught in the middle of something. */
            if (SUNXI_GPU_FW_HWRT_OBJ *jobRt = FindHwrt(m, m->FenceSlotHwrt[slot])) {
                jobRt->InFlightAtReset = true;
            }
            SUNXI_GPU_FW_CTX_OBJ *ctx = FindCtx(m, m->FenceSlotCtx[slot]);
            if (ctx && ctx->LastHitReset != gen) {
                /*
                 * One hit per reset. Hits count up only while the resets come
                 * in quick succession: a context that keeps hanging the GPU
                 * is back in flight within seconds, while a compositor that
                 * was merely in flight at two unrelated resets is not banned.
                 */
                const bool recent = (ctx->LastHitTime != 0ULL) &&
                                    (now - ctx->LastHitTime) < kSunxiGpuCtxHitWindow100ns;
                ctx->ResetHits = recent ? (ctx->ResetHits + 1u) : 1u;
                ctx->LastHitReset = gen;
                ctx->LastHitTime = now;
                if (ctx->ResetHits >= kSunxiGpuCtxMaxResetHits && !ctx->Faulty) {
                    ctx->Faulty = true;
                    ++m->FaultyCtxs;
                    SunxiGpuLog(
                        "SUNXI_GPU: ctx=%lu (pid %lu) in flight in %lu hard resets in a row: banned\n",
                        ctx->CtxHandle,
                        static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(ctx->OwnerPid)),
                        ctx->ResetHits);
                }
            }
        }
        for (ULONG s = 0; s < kSunxiGpuFenceSlotCount; ++s) {
            if (m->FenceSlotSeq[s] != 0ULL) *FenceSlotPtr(m, s) = PVR_SYNC_STATE_SIGNALED;
        }
        for (ULONG s = 0; s < kSunxiGpuGfSlotCount; ++s) {
            *GfSlotPtr(m, s) = PVR_SYNC_STATE_SIGNALED;
        }
        KeMemoryBarrier();
        m->DroppedJobs += dropped;
    }

    /* 2. Memory contexts: the firmware's page-catalogue bookkeeping starts over. */
    for (ULONG i = 0; i < kSunxiGpuMaxFwVms; ++i) {
        SUNXI_GPU_FW_VM_OBJ *vm = &m->Vms[i];
        if (!vm->InUse || !vm->MemCtx.Cpu) continue;
        PvrFwifInitMemContext(reinterpret_cast<PVR_FWIF_FWMEMCONTEXT *>(vm->MemCtx.Cpu), vm->PcPhysAddr);
    }

    /*
     * 3. HWRT data. A render target that no dropped job was using and that
     *    holds finished geometry waiting for its fragment pass is kept as it
     *    is, and so are the free lists its parameter buffer pages came from.
     *    Every other one goes back to its creation state.
     */
    ULONG rtKept = 0u, rtRebuilt = 0u;
    for (ULONG i = 0; i < kSunxiGpuMaxHwrts; ++i) {
        SUNXI_GPU_FW_HWRT_OBJ *rt = &m->Hwrts[i];
        if (!rt->InUse || !rt->Common.Cpu || !rt->Data[0].Cpu || !rt->Data[1].Cpu) continue;
        SUNXI_GPU_FW_FL_OBJ *localFl = FindFl(m, rt->LocalFlHandle);
        SUNXI_GPU_FW_FL_OBJ *globalFl = (rt->GlobalFlHandle != 0u) ? FindFl(m, rt->GlobalFlHandle) : nullptr;

        bool keep = false;
        if (!rt->InFlightAtReset && localFl) {
            for (ULONG b = 0; b < 2u; ++b) {
                const ULONG st = reinterpret_cast<volatile const PVR_FWIF_HWRTDATA *>(rt->Data[b].Cpu)->state;
                if (st == PVR_RTDATA_STATE_GEOM_FINISHED || st == PVR_RTDATA_STATE_GEOM_OUTOFMEM ||
                    st == PVR_RTDATA_STATE_PARTIALRENDERFINISHED || st == PVR_RTDATA_STATE_FRAG_CONTEXT_STORED) {
                    keep = true;
                }
            }
        }
        if (keep) {
            localFl->PinnedAtReset = true;
            if (globalFl) globalFl->PinnedAtReset = true;
            ++rtKept;
        } else {
            InitHwrtFwObjs(rt, localFl ? localFl->FreeList.FwAddr : 0u, globalFl ? globalFl->FreeList.FwAddr : 0u);
            ++rtRebuilt;
        }
    }

    /* 4. Free lists that no kept render target depends on: all pages free again. */
    ULONG flFailed = 0u, flKept = 0u;
    for (ULONG i = 0; i < kSunxiGpuMaxFreeLists; ++i) {
        SUNXI_GPU_FW_FL_OBJ *fl = &m->FreeLists[i];
        if (!fl->InUse) continue;
        if (fl->PinnedAtReset) { ++flKept; continue; }
        if (!NT_SUCCESS(RebuildFreeListLocked(gpu, fl))) ++flFailed;
    }

    /* 5. Contexts: client CCBs rewound to offset 0, common contexts rewritten. */
    ULONG ctxs = 0u;
    for (ULONG i = 0; i < kSunxiGpuMaxFwCtxs; ++i) {
        SUNXI_GPU_FW_CTX_OBJ *ctx = &m->Ctxs[i];
        if (!ctx->InUse || !ctx->CtxObj.Cpu) continue;
        const SUNXI_GPU_FW_VM_OBJ *vm = FindVm(m, ctx->VmHandle);
        RtlZeroMemory(ctx->CtxObj.Cpu, ctx->CtxObj.Size);
        RewindQueue(&ctx->Primary);
        RewindQueue(&ctx->Secondary);
        InitCtxFwObjs(ctx, vm ? vm->MemCtx.FwAddr : 0u);
        if (!vm) {
            /* Its address space is gone: nothing it submits can run. */
            ctx->Faulty = true;
        }
        ++ctxs;
    }

    KeMemoryBarrier();
    /* The firmware boots with empty MMU caches; the next flush is harmless. */
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);

    SunxiGpuLog(
        "SUNXI_GPU: hard reset #%lu: %lu jobs dropped (%lu total), %lu contexts rewound, %lu contexts banned so far\n",
        gen, dropped, m->DroppedJobs, ctxs, m->FaultyCtxs);
    SunxiGpuLog(
        "SUNXI_GPU: hard reset #%lu: HWRT %lu rebuilt, %lu kept (geometry waiting for its fragment pass); free lists %lu kept, %lu failed\n",
        gen, rtRebuilt, rtKept, flKept, flFailed);
    return dropped;
}

/*
 * Firmware hardware recovery: after a context reset (e.g. GUILTY_LOCKUP on
 * the FRAG DM) the firmware asks the host, through FWCCB
 * FREELISTS_RECONSTRUCTION, to put every listed freelist back into its
 * initial state and waits for KCCB FREELISTS_RECONSTRUCTION_UPDATE. Without
 * the answer the GPU never continues and every later fence stalls (Mesa:
 * VK_ERROR_DEVICE_LOST). The KMD never grows freelists, so the initial state
 * is the pages populated at creation, rewritten into the same table window.
 */
/*
 * Firmware out of parameter memory (FWCCB FREELIST_GROW {freelist_id}): the
 * geometry pass of a render waits ("SPM State = wait for grow") until the
 * host answers with KCCB FREELIST_GROW_UPDATE {freelist fw address, delta
 * pages, new page count, ready pages}. As Linux pvr_free_list_process_grow_req:
 * grow by the list's grow_pages while within max_pages; delta 0 when it
 * cannot, after which the firmware does a partial render instead. Until
 * 1.0.0.186 the request was not answered and the GPU stalled until a hard
 * reset (AIO D3D11 Compute Particles: 131072 points in one draw).
 */
NTSTATUS SunxiGpuSubmitGrowFreeList(SUNXI_GPU_BACKEND *gpu, ULONG freelistId)
{
    if (!gpu || !gpu->Submit.Initialized) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    auto *m = &gpu->Submit;
    ULONG resp[4] = {};
    ULONG delta = 0u;
    NTSTATUS gs = STATUS_NOT_FOUND;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    SUNXI_GPU_FW_FL_OBJ *fl = FindFl(m, freelistId);
    if (fl && fl->FreeList.Cpu) {
        const ULONG want = fl->GrowPages;
        if (want != 0u && fl->CurPages + want <= fl->MaxPages) {
            gs = GrowFreeListLocked(gpu, fl, want);
            if (NT_SUCCESS(gs)) delta = want;
        } else {
            gs = STATUS_QUOTA_EXCEEDED;
        }
        resp[0] = fl->FreeList.FwAddr;
        resp[1] = delta;
        resp[2] = fl->CurPages;
        resp[3] = 0u;   /* no ready pages held back */
    }
    const ULONG cur = fl ? fl->CurPages : 0u;
    const ULONG max = fl ? fl->MaxPages : 0u;
    KeReleaseMutex(&m->Lock, FALSE);
    if (!fl) {
        SunxiGpuLog("SUNXI_GPU: freelist grow: id %lu unknown\n", freelistId);
        return STATUS_NOT_FOUND;
    }
    if (delta) {
        SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
        (void)SunxiGpuSubmitFlushMmu(gpu);
    }

    PVR_FWIF_KCCB_CMD cmd = {};
    cmd.cmd_type = PVR_KCCB_CMD_FREELIST_GROW_UPDATE;
    RtlCopyMemory(cmd.data.raw, resp, sizeof(resp));
    ULONG slot = 0u, rtn = 0u;
    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = SunxiGpuFwSendKccbCmd(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked,
                                       &cmd, sizeof(cmd), 200u, SunxiKccbWaitExecuted, &slot, &rtn);
    KeReleaseMutex(&gpu->SubmitLock, FALSE);
    SunxiGpuLog("SUNXI_GPU: freelist grow: id %lu +%lu pages -> %lu of %lu (grow st=0x%08lx), KCCB update st=0x%08lx\n",
                freelistId, delta, cur, max, static_cast<ULONG>(gs), static_cast<ULONG>(s));
    return s;
}

NTSTATUS SunxiGpuSubmitReconstructFreeLists(SUNXI_GPU_BACKEND *gpu, const ULONG *ids, ULONG count)
{
    if (!gpu || !gpu->Submit.Initialized || !ids) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    auto *m = &gpu->Submit;
    constexpr ULONG kMaxIds = 16u;
    if (count > kMaxIds) count = kMaxIds;

    ULONG resp[1u + kMaxIds] = {};
    ULONG rebuilt = 0u;
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    for (ULONG i = 0; i < count; ++i) {
        ULONG out = ids[i];
        SUNXI_GPU_FW_FL_OBJ *fl = FindFl(m, ids[i]);
        const NTSTATUS ws = fl ? RebuildFreeListLocked(gpu, fl) : STATUS_NOT_FOUND;
        if (NT_SUCCESS(ws)) ++rebuilt;
        if (!NT_SUCCESS(ws)) out |= PVR_FREELISTS_RECONSTRUCTION_FAILED_FLAG;
        resp[1u + i] = out;
    }
    resp[0] = count;
    KeMemoryBarrier();
    KeReleaseMutex(&m->Lock, FALSE);
    SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
    (void)SunxiGpuSubmitFlushMmu(gpu);

    PVR_FWIF_KCCB_CMD cmd = {};
    cmd.cmd_type = PVR_KCCB_CMD_FREELISTS_RECONSTRUCTION_UPDATE;
    RtlCopyMemory(cmd.data.raw, resp, (1u + count) * sizeof(ULONG));
    ULONG slot = 0u, rtn = 0u;
    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = SunxiGpuFwSendKccbCmd(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked,
                                       &cmd, sizeof(cmd), 200u, SunxiKccbWaitExecuted, &slot, &rtn);
    KeReleaseMutex(&gpu->SubmitLock, FALSE);
    SunxiGpuLog(
        "SUNXI_GPU: freelist reconstruction: %lu requested, %lu rebuilt, ids %lx %lx %lx %lx; KCCB update st=0x%08lx\n",
        count, rebuilt, count > 0u ? resp[1] : 0ul, count > 1u ? resp[2] : 0ul, count > 2u ? resp[3] : 0ul,
        count > 3u ? resp[4] : 0ul, static_cast<ULONG>(s));
    return s;
}

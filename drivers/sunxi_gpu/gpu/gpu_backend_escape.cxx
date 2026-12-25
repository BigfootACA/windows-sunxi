/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_backend_internal.hxx"

using namespace sunxi_gpu_backend;

/*
 * Stall detector, for a fence somebody waits for that is not signalled: Mesa
 * reports a lost device when a fence does not complete within 5 s. Log when
 * there was no completion progress for 2 s, so a firmware stall is told
 * apart from a rejected submit.
 */
static VOID NoteFenceNotSignaled(SUNXI_GPU_BACKEND *gpu, ULONGLONG want, ULONGLONG done)
{
    static volatile LONG64 s_lastDone = 0;
    static volatile LONG64 s_lastProgressTime = 0;
    static volatile LONG s_stallLogs = 0;
    const LONG64 now = static_cast<LONG64>(KeQueryInterruptTime());
    if (static_cast<LONG64>(done) != s_lastDone) {
        InterlockedExchange64(&s_lastDone, static_cast<LONG64>(done));
        InterlockedExchange64(&s_lastProgressTime, now);
    } else if (s_lastProgressTime != 0 && now - s_lastProgressTime > 2000LL * 10000LL &&
               (InterlockedIncrement(&s_stallLogs) <= 16 || (s_stallLogs % 256) == 0)) {
        ULONGLONG mmuStatus = 0ULL, reqStatus = 0ULL;
        ULONG eventStatus = 0u, fwccbW = 0u, fwccbR = 0u;
        if (gpu->PowerLeaseHeld) {
            (void)ReadCr64(gpu, PVR_CR_BIF_FAULT_BANK0_MMU_STATUS, &mmuStatus);
            (void)ReadCr64(gpu, PVR_CR_BIF_FAULT_BANK0_REQ_STATUS, &reqStatus);
            (void)ReadCr32(gpu, PVR_CR_EVENT_STATUS, &eventStatus);
        }
        if (gpu->FwRt.FwccbCtrl.Cpu) {
            const auto *fc = reinterpret_cast<volatile PVR_CCB_CTRL *>(gpu->FwRt.FwccbCtrl.Cpu);
            fwccbW = fc->write_offset;
            fwccbR = fc->read_offset;
        }
        /* A stalled checkpoint may be one the firmware errored during
         * a recovery whose notification was missed: scrub them. */
        const ULONG nextVal = SunxiGpuSubmitPeekFence(gpu, done + 1ULL);
        const ULONG scrubbed = SunxiGpuSubmitScrubErroredSyncs(gpu);
        SunxiGpuLog(
            "SUNXI_GPU: fence stall: want=%llu completed=%llu next=%lld for %lld ms (ready=%u fw=%u lease=%u revoked=%ld) mmu_fault=0x%llx req=0x%llx event=0x%lx fwccb w=%lu r=%lu slot(next)=0x%lx scrubbed=%lu errored_total=%ld\n",
            want, done,
            static_cast<LONGLONG>(gpu->NextFenceSeq), (now - s_lastProgressTime) / 10000LL,
            gpu->Ready ? 1u : 0u, gpu->FwBooted ? 1u : 0u, gpu->PowerLeaseHeld ? 1u : 0u,
            gpu->PowerClient.Revoked, mmuStatus, reqStatus, eventStatus, fwccbW, fwccbR,
            nextVal, scrubbed, gpu->ErroredSyncs);
        if (scrubbed != 0u) SunxiGpuSubmitWakeFenceWaiters(gpu, false);
    }
}

static NTSTATUS BackendEscapeImpl(
    SUNXI_GPU_BACKEND *gpu,
    ULONG effectiveFeatureMask,
    PVOID privateData,
    ULONG privateDataSize);

NTSTATUS SunxiGpuBackendEscape(
    SUNXI_GPU_BACKEND *gpu,
    ULONG effectiveFeatureMask,
    PVOID privateData,
    ULONG privateDataSize)
{
    /* Before the backend is initialised there is no reset to wait for. */
    if (!gpu || !gpu->Submit.Initialized) {
        return BackendEscapeImpl(gpu, effectiveFeatureMask, privateData, privateDataSize);
    }

    /*
     * Wait out a hard reset (see SUNXI_GPU_BACKEND::Recovering). The wait is
     * bounded: if a reset ever took longer than this, the escape runs anyway
     * and fails on its own.
     */
    for (ULONG tries = 0u; tries < 2u; ++tries) {
        InterlockedIncrement(&gpu->ActiveEscapes);
        if (InterlockedCompareExchange(&gpu->Recovering, 0, 0) == 0) {
            const NTSTATUS s = BackendEscapeImpl(gpu, effectiveFeatureMask, privateData, privateDataSize);
            InterlockedDecrement(&gpu->ActiveEscapes);
            return s;
        }
        InterlockedDecrement(&gpu->ActiveEscapes);
        LARGE_INTEGER timeout;
        timeout.QuadPart = -10000LL * 10000LL; /* 10 s */
        (void)KeWaitForSingleObject(&gpu->RecoverIdle, Executive, KernelMode, FALSE, &timeout);
    }
    InterlockedIncrement(&gpu->ActiveEscapes);
    const NTSTATUS s = BackendEscapeImpl(gpu, effectiveFeatureMask, privateData, privateDataSize);
    InterlockedDecrement(&gpu->ActiveEscapes);
    return s;
}

static NTSTATUS BackendEscapeImpl(
    SUNXI_GPU_BACKEND *gpu,
    ULONG effectiveFeatureMask,
    PVOID privateData,
    ULONG privateDataSize)
{
    if (!privateData || privateDataSize < sizeof(SUNXI_GPU_ESC_HEADER)) {
        return STATUS_INVALID_PARAMETER;
    }
    auto *hdr = static_cast<SUNXI_GPU_ESC_HEADER *>(privateData);
    if (hdr->magic != SUNXI_GPU_UAPI_MAGIC || hdr->version != SUNXI_GPU_UAPI_VERSION) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * A firmware freelist reconstruction request seen in the DPC is answered
     * here, at PASSIVE_LEVEL, by whichever process escapes first (Mesa polls
     * FenceQuery while it waits, which is exactly when the GPU is stuck).
     */
    if (gpu && gpu->FwBooted) {
        ServiceFlGrow(gpu);
        ServiceFlRecon(gpu);
    }

    if (hdr->op == SunxiGpuEscDevQuery) {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_DEV_QUERY)) return STATUS_BUFFER_TOO_SMALL;
        auto *q = static_cast<SUNXI_GPU_ESC_DEV_QUERY *>(privateData);
        q->arch = gpu ? static_cast<uint32_t>(gpu->Arch) : 0u;
        q->feature_mask = effectiveFeatureMask;
        const bool pmOff = (gpu && InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0);
        q->power_ready = (gpu && gpu->Ready && (gpu->PowerLeaseHeld || pmOff)) ? 1u : 0u;
        q->fw_booted = (gpu && (gpu->FwBooted || pmOff)) ? 1u : 0u;
        q->bvnc = (gpu && gpu->Ready) ? gpu->Profile.packed_bvnc : 0ULL;
        q->core_clock_hz = (gpu && gpu->PowerLeaseHeld) ? gpu->Lease.CoreClockHz
                         : (pmOff ? gpu->PmLastCoreClockHz : 0u);
        q->phys_bus_width = (gpu && gpu->Ready) ? gpu->Profile.phys_bus_width : 40u;
        q->virt_bus_width = (gpu && gpu->Ready) ? gpu->Profile.virt_bus_width : 40u;
        q->slc_cache_line_bytes = (gpu && gpu->Ready) ? gpu->Profile.slc_cache_line_bytes : 64u;
        q->num_clusters = (gpu && gpu->Ready) ? gpu->Profile.num_clusters : 0u;
        q->cache_coherent = (gpu && gpu->PowerLeaseHeld && gpu->Lease.CacheCoherent) ? 1u : 0u;
        RtlZeroMemory(q->core_name, sizeof(q->core_name));
        RtlZeroMemory(q->fw_name, sizeof(q->fw_name));
        if (gpu && gpu->Ready) {
            RtlCopyMemory(q->core_name, gpu->Profile.name, sizeof(q->core_name));
            RtlCopyMemory(q->fw_name, gpu->FwName, sizeof(q->fw_name));
        }
        q->hdr.reserved = SUNXI_GPU_DEV_CAP_TRACK |  /* wddm_render_ddi.cxx TrackHold */
                          SUNXI_GPU_DEV_CAP_WAIT_LIST | SUNXI_GPU_DEV_CAP_BATCH |
                          SUNXI_GPU_DEV_CAP_WAIT_ON_FRAG |
                          (SunxiGpuWddmMpoSupported() ? SUNXI_GPU_DEV_CAP_MPO : 0u) |
                          (g_SunxiGpuFwCtxSwitch != 0u ? SUNXI_GPU_DEV_CAP_CTXSWITCH : 0u) |
                          ((gpu && gpu->PmEnabled) ? SUNXI_GPU_DEV_CAP_RUNTIME_PM : 0u) |
                          SUNXI_GPU_DEV_CAP_SUBMIT_COMPLETED |
                          (g_SunxiGpuScanoutTfbd != 0u ? SUNXI_GPU_DEV_CAP_SCANOUT_TFBD : 0u) |
                          SUNXI_GPU_DEV_CAP_SHARE_FENCE |
                          (SunxiGpuWddmVidMmBoSupported() ? SUNXI_GPU_DEV_CAP_VIDMM_BO : 0u) |
                          SUNXI_GPU_DEV_CAP_DISPLAY_WB |
                          SUNXI_GPU_DEV_CAP_VIDEO_NODES |
                          SUNXI_GPU_DEV_CAP_HW_GAMMA |
                          SUNXI_GPU_DEV_CAP_DISPLAY_EXT |
                          SUNXI_GPU_DEV_CAP_DISPLAY_AWONDER |
                          SUNXI_GPU_DEV_CAP_VIDSCH |
                          SUNXI_GPU_DEV_CAP_MULTINODE_6 |
                          (SunxiGpuWddm32SchedExtSupported() ? SUNXI_GPU_DEV_CAP_WDDM32_HAGS_NF : 0u) |
                          SUNXI_GPU_DEV_CAP_GEOM_FENCE |
                          SUNXI_GPU_DEV_CAP_FENCE_PAGE;
        q->hdr.status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }

    /* Which accelerators are bound: answered in every mode, like DEV_QUERY. */
    if (hdr->op == SunxiGpuEscAccelQuery) {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_QUERY)) return STATUS_BUFFER_TOO_SMALL;
        auto *q = static_cast<SUNXI_GPU_ESC_ACCEL_QUERY *>(privateData);
        SunxiGpuAccelEscQuery(gpu ? gpu->Accel : nullptr, q);
        q->hdr.status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }

    if (hdr->op == SunxiGpuEscAccelDiQuery) {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_DI_QUERY)) return STATUS_BUFFER_TOO_SMALL;
        auto *q = static_cast<SUNXI_GPU_ESC_ACCEL_DI_QUERY *>(privateData);
        SunxiGpuAccelDiQuery(gpu ? gpu->Accel : nullptr, q);
        q->hdr.status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }

    /* All remaining GPU operations require SUNXI_GPU_FEAT_GPU_CORE + mapped backend. */
    if (!SunxiGpuHasFeature(effectiveFeatureMask, SUNXI_GPU_FEAT_GPU_CORE) || !gpu || !gpu->Mapped) {
        hdr->status = static_cast<uint32_t>(STATUS_NOT_SUPPORTED);
        return STATUS_NOT_SUPPORTED;
    }

    NTSTATUS s = STATUS_NOT_SUPPORTED;
    switch (hdr->op) {
    case SunxiGpuEscAccelDiOpen: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_DI_OPEN)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_DI_OPEN *>(privateData);
        auto req = *user;
        req.stream = 0u;
        s = SunxiGpuAccelDiOpen(gpu->Accel, &req);
        user->stream = req.stream;
        break;
    }
    case SunxiGpuEscAccelDiClose: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_DI_CLOSE)) return STATUS_BUFFER_TOO_SMALL;
        const auto req = *static_cast<SUNXI_GPU_ESC_ACCEL_DI_CLOSE *>(privateData);
        s = SunxiGpuAccelDiClose(gpu->Accel, &req);
        break;
    }
    case SunxiGpuEscAccelDi: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_DI)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_DI *>(privateData);
        auto req = *user;
        s = SunxiGpuAccelDiProcess(gpu->Accel, &gpu->Mem, &req);
        user->check = req.check;
        user->irq_status = req.irq_status;
        user->tnr_gain = req.tnr_gain;
        user->elapsed_us = req.elapsed_us;
        user->sequence = req.sequence;
        RtlCopyMemory(user->stats, req.stats, sizeof(user->stats));
        break;
    }
    case SunxiGpuEscBoCreate: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_CREATE)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_CREATE *>(privateData);
        if ((r->flags & SUNXI_GPU_BO_FLAG_BELOW_2G) && (r->flags & SUNXI_GPU_BO_FLAG_VIDMM_TOKEN))
            return STATUS_INVALID_PARAMETER;
        ULONG h = 0u; ULONGLONG pa = 0ULL;
        if (r->flags & SUNXI_GPU_BO_FLAG_VIDMM_TOKEN) {
            s = SunxiGpuWddmCreateBoFromVidMm(
                &gpu->Mem, r->phys_addr, static_cast<SIZE_T>(r->size_bytes), r->flags, &h, &pa);
        } else {
            s = SunxiGpuBoCreate(&gpu->Mem, static_cast<SIZE_T>(r->size_bytes), r->flags, &h, &pa);
            if (s == STATUS_INSUFFICIENT_RESOURCES) {
                (void)SunxiGpuSubmitReapDeadPids(gpu);
                (void)SunxiGpuMemReapDeadPids(&gpu->Mem);
                (void)SunxiGpuMemOrphanSweep();
                s = SunxiGpuBoCreate(&gpu->Mem, static_cast<SIZE_T>(r->size_bytes), r->flags, &h, &pa);
            }
        }
        if (NT_SUCCESS(s)) {
            r->bo_handle = h;
            r->phys_addr = pa;
        } else {
            ULONG nBos = 0u, nVms = 0u, nCtxs = 0u;
            SunxiGpuMemGetCounts(&gpu->Mem, &nBos, &nVms, &nCtxs);
            SunxiGpuLog(
                "SUNXI_GPU: BoCreate FAILED size=%llu flags=0x%x status=0x%08x activeBos=%u\n",
                r->size_bytes, r->flags, static_cast<ULONG>(s), nBos);
            TraceLoggingWrite(SunxiTrace, "GpuBoCreateFail",
                TraceLoggingUInt64(r->size_bytes, "SizeBytes"),
                TraceLoggingHexUInt32(r->flags, "Flags"),
                TraceLoggingNTStatus(s, "Status"),
                TraceLoggingUInt32(nBos, "ActiveBos"));
        }
        break;
    }
    case SunxiGpuEscBoDestroy: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_DESTROY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_DESTROY *>(privateData);
        const ULONGLONG vidMmTok = SunxiGpuBoPeekVidMmToken(&gpu->Mem, r->bo_handle);
        s = SunxiGpuBoDestroy(&gpu->Mem, r->bo_handle);
        if (NT_SUCCESS(s) && vidMmTok != 0ULL) {
            SunxiGpuWddmDetachVidMmBo(vidMmTok, r->bo_handle);
        }
        break;
    }
    case SunxiGpuEscBoExport: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_EXPORT)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_EXPORT *>(privateData);
        s = SunxiGpuBoExport(&gpu->Mem, r->bo_handle, r->share_token);
        break;
    }
    case SunxiGpuEscBoImport: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_IMPORT)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_IMPORT *>(privateData);
        ULONG h = 0u, f = 0u; ULONGLONG size = 0ULL;
        s = SunxiGpuBoImport(&gpu->Mem, r->share_token, &h, &size, &f);
        if (NT_SUCCESS(s)) {
            r->bo_handle = h;
            r->size_bytes = size;
            r->flags = f;
        }
        {
            /* Kernel-owned surfaces (token bit 63): who maps them, uncapped by the UMD's own log. */
            static volatile LONG s_kImport = 0;
            if ((r->share_token >> 63) && InterlockedIncrement(&s_kImport) <= 64)
                SunxiGpuLog("SUNXI_GPU: BoImport token 0x%llx pid %lu: st=0x%08lx bo=%lu size=%llu\n", r->share_token,
                            HandleToULong(PsGetCurrentProcessId()), static_cast<ULONG>(s), h, size);
        }
        break;
    }
    case SunxiGpuEscBoCpuMap: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_CPU_MAP)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_CPU_MAP *>(privateData);
        ULONGLONG va = 0ULL;
        s = SunxiGpuBoCpuMap(&gpu->Mem, r->bo_handle, &va);
        if (NT_SUCCESS(s)) {
            r->user_va = va;
        } else {
            SunxiGpuLog(
                "SUNXI_GPU: BoCpuMap FAILED bo=%u status=0x%08x\n",
                r->bo_handle, static_cast<ULONG>(s));
        }
        break;
    }
    case SunxiGpuEscBoCpuUnmap: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_DESTROY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_DESTROY *>(privateData);
        s = SunxiGpuBoCpuUnmap(&gpu->Mem, r->bo_handle);
        break;
    }
    case SunxiGpuEscBoSync: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_BO_SYNC)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_BO_SYNC *>(privateData);
        s = SunxiGpuBoSync(&gpu->Mem, r->bo_handle, r->offset, r->size);
        break;
    }
    case SunxiGpuEscVmCreate: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_VM_CREATE)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_VM_CREATE *>(privateData);
        ULONG h = 0u; ULONGLONG pc = 0ULL;
        const char *failStage = nullptr;
        for (ULONG attempt = 0u; attempt < 2u; ++attempt) {
            h = 0u; pc = 0ULL; failStage = nullptr;
            s = SunxiGpuVmCreate(&gpu->Mem, &h, &pc);
            if (!NT_SUCCESS(s)) {
                failStage = "MemVmCreate";
            } else {
                NTSTATUS fs = SunxiGpuSubmitRegisterVm(gpu, h, pc);
                if (!NT_SUCCESS(fs)) {
                    (void)SunxiGpuVmDestroy(&gpu->Mem, h);
                    s = fs;
                    failStage = "FwRegisterVm";
                } else {
                    r->vm_handle = h;
                    r->pc_phys_addr = pc;
                    break;
                }
            }
            if (attempt == 0u && s == STATUS_INSUFFICIENT_RESOURCES) {
                ULONG rSub = SunxiGpuSubmitReapDeadPids(gpu);
                ULONG rMem = SunxiGpuMemReapDeadPids(&gpu->Mem);
                TraceLoggingWrite(SunxiTrace, "GpuReap",
                    TraceLoggingUInt32(rSub, "ReapedSubmit"),
                    TraceLoggingUInt32(rMem, "ReapedMem"));
            } else {
                break;
            }
        }
        if (!NT_SUCCESS(s)) {
            ULONG nBos = 0u, nVms = 0u, nCtxs = 0u, nFwVms = 0u, nFwCtxs = 0u, nFwFls = 0u;
            SunxiGpuMemGetCounts(&gpu->Mem, &nBos, &nVms, &nCtxs);
            SunxiGpuSubmitGetCounts(gpu, &nFwVms, &nFwCtxs, &nFwFls);
            TraceLoggingWrite(SunxiTrace, "GpuVmCreateFail",
                TraceLoggingString(failStage ? failStage : "Unknown", "Stage"),
                TraceLoggingNTStatus(s, "Status"),
                TraceLoggingUInt32(nBos, "ActiveBos"),
                TraceLoggingUInt32(nVms, "ActiveVms"),
                TraceLoggingUInt32(nCtxs, "ActiveCtxs"),
                TraceLoggingUInt32(nFwVms, "ActiveFwVms"),
                TraceLoggingUInt32(nFwCtxs, "ActiveFwCtxs"),
                TraceLoggingUInt32(nFwFls, "ActiveFwFls"));
        }
        break;
    }
    case SunxiGpuEscVmDestroy: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_VM_DESTROY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_VM_DESTROY *>(privateData);
        s = SunxiGpuSubmitCheckOwner(gpu, SunxiGpuSubmitObjVm, r->vm_handle);
        if (!NT_SUCCESS(s)) break;
        (void)SunxiGpuSubmitUnregisterVm(gpu, r->vm_handle);
        s = SunxiGpuVmDestroy(&gpu->Mem, r->vm_handle);
        break;
    }
    case SunxiGpuEscVmMap: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_VM_MAP)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_VM_MAP *>(privateData);
        s = SunxiGpuVmMapBo(&gpu->Mem, r->vm_handle, r->bo_handle, r->gpu_va, r->bo_offset, r->size_bytes, r->mmu_flags);
        if (NT_SUCCESS(s)) {
            SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
        } else {
            SunxiGpuLog(
                "SUNXI_GPU: VmMap FAILED vm=%u bo=%u va=0x%llx off=0x%llx sz=%llu status=0x%08x\n",
                r->vm_handle, r->bo_handle, r->gpu_va, r->bo_offset, r->size_bytes, static_cast<ULONG>(s));
        }
        break;
    }
    case SunxiGpuEscVmUnmap: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_VM_MAP)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_VM_MAP *>(privateData);
        s = SunxiGpuVmUnmap(&gpu->Mem, r->vm_handle, r->gpu_va, r->size_bytes);
        if (NT_SUCCESS(s)) {
            if (InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) {
                /* GPU is power-gated OFF; hardware MMU TLBs are cold on next wake. */
                InterlockedExchange(&gpu->Submit.PendingMmuFlushFlags, 0);
            } else {
                SunxiGpuPmScope pmScope(gpu);
                SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
                (void)SunxiGpuSubmitFlushMmu(gpu);
            }
        }
        break;
    }
    case SunxiGpuEscCtxCreate: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_CTX_CREATE)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_CTX_CREATE *>(privateData);
        ULONGLONG callstackAddr = 0ULL;
        const VOID *staticState = nullptr;
        ULONG staticStateBytes = 0u;
        if (privateDataSize >= sizeof(SUNXI_GPU_ESC_CTX_CREATE_EX)) {
            const auto *ex = static_cast<const SUNXI_GPU_ESC_CTX_CREATE_EX *>(privateData);
            callstackAddr = ex->callstack_addr;
            if (ex->static_state_bytes > 0u && ex->static_state_bytes <= sizeof(ex->static_state)) {
                staticState = ex->static_state;
                staticStateBytes = ex->static_state_bytes;
            }
        }
        for (ULONG attempt = 0u; attempt < 2u; ++attempt) {
            ULONG h = 0u;
            s = SunxiGpuCtxCreate(&gpu->Mem, r->vm_handle, r->ctx_type, r->priority, &h);
            if (NT_SUCCESS(s)) {
                NTSTATUS fs = SunxiGpuSubmitRegisterCtx(
                    gpu, h, r->vm_handle, r->ctx_type, r->priority,
                    callstackAddr, staticState, staticStateBytes);
                if (!NT_SUCCESS(fs)) {
                    (void)SunxiGpuCtxDestroy(&gpu->Mem, h);
                    s = fs;
                } else {
                    r->ctx_handle = h;
                    break;
                }
            }
            if (attempt == 0u && s == STATUS_INSUFFICIENT_RESOURCES) {
                (void)SunxiGpuSubmitReapDeadPids(gpu);
                (void)SunxiGpuMemReapDeadPids(&gpu->Mem);
            } else {
                break;
            }
        }
        break;
    }
    case SunxiGpuEscCtxDestroy: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_CTX_DESTROY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_CTX_DESTROY *>(privateData);
        s = SunxiGpuSubmitCheckOwner(gpu, SunxiGpuSubmitObjCtx, r->ctx_handle);
        if (!NT_SUCCESS(s)) break;
        (void)SunxiGpuSubmitUnregisterCtx(gpu, r->ctx_handle);
        s = SunxiGpuCtxDestroy(&gpu->Mem, r->ctx_handle);
        break;
    }
    case SunxiGpuEscFreeListCreate: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_FREELIST_CREATE)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_FREELIST_CREATE *>(privateData);
        ULONG h = 0u;
        s = SunxiGpuSubmitCreateFreeList(gpu, r, &h);
        if (s == STATUS_INSUFFICIENT_RESOURCES) {
            (void)SunxiGpuSubmitReapDeadPids(gpu);
            (void)SunxiGpuMemReapDeadPids(&gpu->Mem);
            (void)SunxiGpuMemOrphanSweep();
            s = SunxiGpuSubmitCreateFreeList(gpu, r, &h);
        }
        if (NT_SUCCESS(s)) r->freelist_handle = h;
        break;
    }
    case SunxiGpuEscFreeListDestroy: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_FREELIST_DESTROY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_FREELIST_DESTROY *>(privateData);
        s = SunxiGpuSubmitCheckOwner(gpu, SunxiGpuSubmitObjFreeList, r->freelist_handle);
        if (NT_SUCCESS(s)) s = SunxiGpuSubmitDestroyFreeList(gpu, r->freelist_handle);
        break;
    }
    case SunxiGpuEscHwrtCreate: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_HWRT_CREATE)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_HWRT_CREATE *>(privateData);
        ULONG h = 0u;
        s = SunxiGpuSubmitCreateHwrt(gpu, r, &h);
        if (s == STATUS_INSUFFICIENT_RESOURCES) {
            (void)SunxiGpuSubmitReapDeadPids(gpu);
            (void)SunxiGpuMemReapDeadPids(&gpu->Mem);
            (void)SunxiGpuMemOrphanSweep();
            s = SunxiGpuSubmitCreateHwrt(gpu, r, &h);
        }
        if (NT_SUCCESS(s)) r->hwrt_handle = h;
        break;
    }
    case SunxiGpuEscHwrtDestroy: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_HWRT_DESTROY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_HWRT_DESTROY *>(privateData);
        s = SunxiGpuSubmitCheckOwner(gpu, SunxiGpuSubmitObjHwrt, r->hwrt_handle);
        if (NT_SUCCESS(s)) s = SunxiGpuSubmitDestroyHwrt(gpu, r->hwrt_handle);
        break;
    }
    case SunxiGpuEscMmuFlush: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_MMU_FLUSH)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_MMU_FLUSH *>(privateData);
        if ((r->cache_flags & ~PVR_MMU_CACHE_FLAG_ALL) != 0u) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        if (InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) {
            InterlockedExchange(&gpu->Submit.PendingMmuFlushFlags, 0);
            s = STATUS_SUCCESS;
        } else {
            SunxiGpuPmScope pmScope(gpu);
            if (r->cache_flags != 0u) {
                SunxiGpuSubmitMarkMmuDirty(gpu, r->cache_flags);
            }
            s = SunxiGpuSubmitFlushMmu(gpu);
        }
        break;
    }
    case SunxiGpuEscSubmit: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_SUBMIT)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_SUBMIT *>(privateData);
        const bool hasWaits = (r->flags & SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST) != 0u;
        const SIZE_T hdrBytes = sizeof(SUNXI_GPU_ESC_SUBMIT) + (hasWaits ? sizeof(SUNXI_GPU_ESC_WAIT_LIST) : 0u);
        /* BATCH: cmd_bytes = several commands of frag_bytes each, no fragment payload. */
        const bool batch = (r->flags & SUNXI_GPU_SUBMIT_FLAG_BATCH) != 0u;
        if (batch && ((r->flags & SUNXI_GPU_SUBMIT_FLAG_COMBINED_GEOM_FRAG) != 0u || r->frag_bytes == 0u ||
                      r->frag_bytes > 4096u || r->cmd_bytes == 0u || r->cmd_bytes % r->frag_bytes != 0u ||
                      r->cmd_bytes > SUNXI_GPU_SUBMIT_BATCH_MAX_BYTES ||
                      r->cmd_bytes / r->frag_bytes > SUNXI_GPU_SUBMIT_BATCH_MAX_CMDS)) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        const SIZE_T payloadNeeded = static_cast<SIZE_T>(r->cmd_bytes) + (batch ? 0u : static_cast<SIZE_T>(r->frag_bytes));
        if ((!batch && (r->cmd_bytes > 4096u || r->frag_bytes > 4096u)) ||
            privateDataSize < hdrBytes + payloadNeeded) {
            s = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        const SUNXI_GPU_ESC_WAIT_LIST *waits = hasWaits ?
            reinterpret_cast<const SUNXI_GPU_ESC_WAIT_LIST *>(static_cast<const UCHAR *>(privateData) + sizeof(*r)) :
            nullptr;
        if (waits && waits->count > SUNXI_GPU_SUBMIT_MAX_WAITS) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        const auto *base = static_cast<const UCHAR *>(privateData) + hdrBytes;
        const UCHAR *cmdPtr  = (r->cmd_bytes > 0u) ? base : nullptr;
        const UCHAR *fragPtr = (!batch && r->frag_bytes > 0u) ? (base + r->cmd_bytes) : nullptr;
        ULONGLONG sig = 0ULL;
        s = SunxiGpuSubmitJob(gpu, r, waits ? waits->fences : nullptr, waits ? waits->count : 0u,
                              cmdPtr, r->cmd_bytes, fragPtr, batch ? 0u : r->frag_bytes, &sig);
        if (NT_SUCCESS(s)) {
            r->signal_fence = sig;
            r->wait_fence = static_cast<ULONGLONG>(ReadAcquire64(&gpu->CompletedFenceSeq));
        }
        break;
    }
    case SunxiGpuEscFenceQuery: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_FENCE_QUERY)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_FENCE_QUERY *>(privateData);
        ULONGLONG done = 0ULL;
        BOOLEAN signaled = FALSE;
        SunxiGpuSubmitQueryFence(gpu, r->fence_seq, &done, &signaled);
        r->completed_seq = done;
        r->signaled = signaled ? 1u : 0u;
        s = STATUS_SUCCESS;
        if (!signaled) NoteFenceNotSignaled(gpu, r->fence_seq, done);
        break;
    }
    case SunxiGpuEscFenceWait: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_FENCE_WAIT)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_FENCE_WAIT *>(privateData);
        ULONGLONG done = 0ULL;
        BOOLEAN signaled = FALSE;
        SunxiGpuSubmitWaitFence(gpu, r->fence_seq, r->timeout_ms, &done, &signaled);
        r->completed_seq = done;
        r->signaled = signaled ? 1u : 0u;
        s = STATUS_SUCCESS;
        if (!signaled) NoteFenceNotSignaled(gpu, r->fence_seq, done);
        break;
    }
    case SunxiGpuEscFenceMap: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_FENCE_MAP)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_FENCE_MAP *>(privateData);
        ULONGLONG uva = 0ULL;
        ULONG bytes = 0u;
        s = SunxiGpuSubmitMapUserFencePage(gpu, &uva, &bytes);
        if (NT_SUCCESS(s)) {
            r->user_va = uva;
            r->map_bytes = bytes;
        }
        break;
    }
    case SunxiGpuEscNopPing: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_NOP_PING)) return STATUS_BUFFER_TOO_SMALL;
        SunxiGpuPmScope pmScope(gpu);
        if (!gpu->Ready || !gpu->PowerLeaseHeld || !gpu->FwBooted) {
            s = STATUS_DEVICE_NOT_READY;
            break;
        }
        auto *r = static_cast<SUNXI_GPU_ESC_NOP_PING *>(privateData);
        KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
        const uint32_t seq = static_cast<uint32_t>(InterlockedIncrement(&gpu->Submit.PingSeq));
        ULONG slot = 0u;
        ULONG rtnVal = 0u;
        s = SunxiGpuFwHealthCheckPing(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked, &slot, &rtnVal);
        r->ping_seq = seq;
        r->kccb_slot = slot;
        r->fw_acked = NT_SUCCESS(s) ? 1u : 0u;
        KeReleaseMutex(&gpu->SubmitLock, FALSE);
        break;
    }
    case SunxiGpuEscFwTrace: {
        /* The data array may be shorter than SUNXI_GPU_FW_TRACE_CHUNK. */
        if (privateDataSize < FIELD_OFFSET(SUNXI_GPU_ESC_FW_TRACE, data)) return STATUS_BUFFER_TOO_SMALL;
        if ((g_SunxiGpuDebugEscapes & 1u) == 0u) {
            s = STATUS_NOT_SUPPORTED;
            break;
        }
        auto *r = static_cast<SUNXI_GPU_ESC_FW_TRACE *>(privateData);
        const bool needWake = (r->set_log_type != 0u);
        if (needWake) {
            s = SunxiGpuPmGet(gpu);
            if (!NT_SUCCESS(s)) break;
        }
        if (!gpu->Ready || (!gpu->FwBooted && InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) == 0) ||
            !gpu->FwRt.TraceBufCtrl.Cpu || !gpu->FwRt.TraceBuf0.Cpu) {
            if (needWake) SunxiGpuPmPut(gpu);
            s = STATUS_DEVICE_NOT_READY;
            break;
        }
        auto *tb = reinterpret_cast<volatile PVR_FWIF_TRACEBUF *>(gpu->FwRt.TraceBufCtrl.Cpu);
        s = STATUS_SUCCESS;
        if (needWake) {
            KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
            s = SunxiGpuFwSetLogType(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked,
                                     r->log_type);
            KeReleaseMutex(&gpu->SubmitLock, FALSE);
            SunxiGpuPmPut(gpu);
        }
        const ULONG size = PVR_FWIF_TRACE_DEFAULT_DWORDS;
        const auto *buf = reinterpret_cast<volatile const ULONG *>(gpu->FwRt.TraceBuf0.Cpu);
        LARGE_INTEGER qpf;
        r->qpc_before = static_cast<uint64_t>(KeQueryPerformanceCounter(&qpf).QuadPart);
        ULONGLONG timer = 0ULL;
        (void)ReadCr64(gpu, PVR_CR_TIMER, &timer);
        r->qpc_after = static_cast<uint64_t>(KeQueryPerformanceCounter(nullptr).QuadPart);
        r->qpc_freq = static_cast<uint64_t>(qpf.QuadPart);
        r->cr_timer = timer;
        r->irq_count = static_cast<uint32_t>(InterlockedCompareExchange(&gpu->IrqCount, 0, 0));
        r->dpc_count = static_cast<uint32_t>(InterlockedCompareExchange(&gpu->DpcCount, 0, 0));
        r->dvfs_changes = gpu->DvfsChanges;
        r->gpu_deci_kelvin = SunxiGpuThermalLastDeciK();
        r->dvfs_floor_khz = g_SunxiGpuDvfsFloorKhz;
        r->core_clock_hz = gpu->Lease.CoreClockHz;
        {
            volatile LONG64 *st[7] = { &gpu->Submit.StatSubN, &gpu->Submit.StatSubBytes, &gpu->Submit.StatSubFlushQpc,
                                       &gpu->Submit.StatSubLockQpc, &gpu->Submit.StatSubBuildQpc,
                                       &gpu->Submit.StatSubKickQpc, &gpu->Submit.StatSubTotalQpc };
            for (ULONG i = 0; i < 7u; ++i) {
                r->sub_stats[i] = static_cast<uint64_t>(r->reset_stats ? InterlockedExchange64(st[i], 0)
                                                                       : InterlockedCompareExchange64(st[i], 0, 0));
            }
        }
        r->log_type = tb->log_type;
        r->size_dwords = size;
        r->trace_pointer = tb->tracebuf[0].trace_pointer;
        const ULONG room = (privateDataSize - FIELD_OFFSET(SUNXI_GPU_ESC_FW_TRACE, data)) / sizeof(ULONG);
        ULONG n = r->count > room ? room : r->count;
        if (r->start >= size) n = 0u;
        else if (n > size - r->start) n = size - r->start;
        for (ULONG i = 0; i < n; ++i) r->data[i] = buf[r->start + i];
        r->count = n;
        break;
    }
    case SunxiGpuEscDebugStall:
    case SunxiGpuEscDebugRecover:
    case SunxiGpuEscResetQuery: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_RESET_INFO)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_RESET_INFO *>(privateData);
        s = STATUS_SUCCESS;
        if (hdr->op != SunxiGpuEscResetQuery) {
            if ((g_SunxiGpuDebugEscapes & 1u) == 0u) {
                s = STATUS_NOT_SUPPORTED;
            } else if (hdr->op == SunxiGpuEscDebugStall) {
                ULONGLONG f = 0ULL;
                s = SunxiGpuSubmitDebugStall(gpu, &f);
                r->fence_seq = f;
            } else {
                InterlockedExchange(&gpu->RecoverRequest, 1);
            }
        }
        r->reset_count = gpu->RecoverCount;
        r->reset_failures = gpu->RecoverFailures;
        r->dropped_jobs = gpu->Submit.DroppedJobs;
        r->banned_contexts = gpu->Submit.FaultyCtxs;
        r->device_lost = gpu->DeviceLost ? 1u : 0u;
        r->job_stall_ms = g_SunxiGpuJobStallMs;
        r->hdr.reserved = static_cast<uint32_t>(InterlockedCompareExchange(&gpu->ErroredSyncs, 0, 0));
        break;
    }
    case SunxiGpuEscStats: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_STATS)) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_STATS *>(privateData);
        ULONG nBos = 0u, nVms = 0u, nCtxs = 0u;
        SunxiGpuSubmitGetStats(gpu, r);
        SunxiGpuMemGetCounts(&gpu->Mem, &nBos, &nVms, &nCtxs);
        r->bos = nBos;
        r->mem_vms = nVms;
        r->mem_ctxs = nCtxs;
        if (privateDataSize >= sizeof(SUNXI_GPU_ESC_STATS) + 6u * sizeof(ULONG)) {
            auto *ext = reinterpret_cast<ULONG *>(static_cast<UCHAR *>(privateData) + sizeof(SUNXI_GPU_ESC_STATS));
            ULONG osFlags = 0u, sysFlags = 0u, gSt = 0u, fSt = 0u, cSt = 0u, hiCtx = 0u;
            if (gpu->FwRt.OsData.Cpu) {
                osFlags = reinterpret_cast<volatile const PVR_FWIF_OSDATA *>(gpu->FwRt.OsData.Cpu)->fw_os_config_flags;
            }
            if (gpu->FwRt.SysData.Cpu) {
                sysFlags = *reinterpret_cast<volatile const ULONG *>(gpu->FwRt.SysData.Cpu);
            }
            SunxiGpuSubmitGetCtxSwitchStats(gpu, &gSt, &fSt, &cSt, &hiCtx);
            ext[0] = osFlags;
            ext[1] = sysFlags;
            ext[2] = gSt;
            ext[3] = fSt;
            ext[4] = cSt;
            ext[5] = hiCtx;
            if (privateDataSize >= sizeof(SUNXI_GPU_ESC_STATS) + 14u * sizeof(ULONG)) {
                const bool hwOff = InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0;
                const ULONG fState = static_cast<ULONG>(InterlockedCompareExchange(&gpu->PmCurrentFState, 0, 0));
                const ULONG pmFlags = (gpu->PmEnabled ? 1u : 0u) |
                    (InterlockedCompareExchange(&gpu->PmPoFxRegistered, 0, 0) ? 2u : 0u) |
                    (InterlockedCompareExchange(&gpu->PmPoFxActive, 0, 0) ? 4u : 0u) |
                    (hwOff ? 8u : 0u) |
                    ((fState & 0xFu) << 4);
                ULONGLONG totalOffUs = gpu->PmTotalOffUs;
                if (hwOff && gpu->PmOffStartTime != 0ULL) {
                    const ULONGLONG now = KeQueryInterruptTime();
                    if (now > gpu->PmOffStartTime) totalOffUs += (now - gpu->PmOffStartTime) / 10ULL;
                }
                ext[6]  = pmFlags;
                ext[7]  = gpu->PmSuspendCount;
                ext[8]  = gpu->PmResumeCount;
                ext[9]  = gpu->PmFailCount;
                ext[10] = gpu->PmLastSuspendUs;
                ext[11] = gpu->PmLastResumeUs;
                ext[12] = static_cast<ULONG>(totalOffUs / 1000ULL);
                ext[13] = (g_SunxiGpuIdleSuspendMs & 0xFFFFu) |
                          ((static_cast<ULONG>(InterlockedCompareExchange(&gpu->PmUseRefs, 0, 0)) & 0xFFFFu) << 16);
            }
        }
        s = STATUS_SUCCESS;
        break;
    }
    case SunxiGpuEscOrphanRelease: {
        /* user_va came with 1.0.0.145: a caller built before that sends the structure without it. */
        if (privateDataSize < static_cast<ULONG>(FIELD_OFFSET(SUNXI_GPU_ESC_ORPHAN_RELEASE, user_va))) return STATUS_BUFFER_TOO_SMALL;
        auto *r = static_cast<SUNXI_GPU_ESC_ORPHAN_RELEASE *>(privateData);
        const ULONGLONG userVa = privateDataSize >= sizeof(SUNXI_GPU_ESC_ORPHAN_RELEASE) ? r->user_va : 0ULL;
        r->released_bytes = SunxiGpuMemOrphanRelease(userVa != 0ULL ? 0u : r->generation, userVa);
        r->current_generation = SunxiGpuMemGeneration();
        r->orphan_bytes = SunxiGpuMemOrphanBytes();
        if (r->released_bytes != 0ULL) {
            static volatile LONG releases = 0;
            const LONG n = InterlockedIncrement(&releases);
            if (userVa == 0ULL || n <= 8 || (n & 255) == 0) {
                SunxiGpuLog("SUNXI_GPU: pid %lu released %llu KiB of mapped BOs (%s, release #%ld); %llu KiB still held\n",
                            static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(PsGetCurrentProcessId())),
                            r->released_bytes / 1024ULL, userVa != 0ULL ? "one mapping" : "a generation", n,
                            r->orphan_bytes / 1024ULL);
            }
        }
        s = STATUS_SUCCESS;
        break;
    }
    case SunxiGpuEscAccelG2d: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_G2D)) return STATUS_BUFFER_TOO_SMALL;
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        const SUNXI_GPU_ESC_ACCEL_G2D req = *static_cast<const SUNXI_GPU_ESC_ACCEL_G2D *>(privateData);
        s = SunxiGpuAccelEscG2d(gpu->Accel, &gpu->Mem, &req);
        break;
    }
    case SunxiGpuEscAccelVeEncode: {
        if (privateDataSize != sizeof(SUNXI_GPU_ESC_VE_ENCODE)) return STATUS_INVALID_BUFFER_SIZE;
        auto *user = static_cast<SUNXI_GPU_ESC_VE_ENCODE *>(privateData);
        SUNXI_GPU_ESC_VE_ENCODE req = *user;
        s = SunxiGpuEncodeNv12(&gpu->Mem,&req);
        user->bitstream_bytes = req.bitstream_bytes;
        user->header_bytes = req.header_bytes;
        break;
    }
    case SunxiGpuEscAccelVeH264: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_H264)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_H264 *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_H264 req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_H264) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeH264(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    case SunxiGpuEscAccelVeHevc: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_HEVC)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_HEVC *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_HEVC req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_HEVC) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeHevc(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_ctbs = req.decoded_ctbs;
        break;
    }
    case SunxiGpuEscAccelVeMpeg12: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_MPEG12)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_MPEG12 *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_MPEG12 req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_MPEG12) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeMpeg12(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    case SunxiGpuEscAccelVeVp8: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_VP8)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_VP8 *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_VP8 req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_VP8) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeVp8(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    case SunxiGpuEscAccelVeMpeg4: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_MPEG4)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_MPEG4 *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_MPEG4 req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_MPEG4) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeMpeg4(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    case SunxiGpuEscAccelVeJpeg: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_JPEG)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_JPEG *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_JPEG req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_JPEG) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeJpeg(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    case SunxiGpuEscAccelVeVp9: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_VP9)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_VP9 *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_VP9 req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_VP9) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeVp9(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    case SunxiGpuEscAccelVeVc1: {
        if (privateDataSize < sizeof(SUNXI_GPU_ESC_ACCEL_VE_VC1)) return STATUS_BUFFER_TOO_SMALL;
        auto *user = static_cast<SUNXI_GPU_ESC_ACCEL_VE_VC1 *>(privateData);
        /* Checked and run on one copy, so the checks and the engine cannot see different values. */
        SUNXI_GPU_ESC_ACCEL_VE_VC1 req = *user;
        const ULONG descBytes = req.desc_bytes;
        if (descBytes == 0u || descBytes > 0x10000u ||
            privateDataSize - sizeof(SUNXI_GPU_ESC_ACCEL_VE_VC1) < descBytes) {
            s = STATUS_INVALID_PARAMETER;
            break;
        }
        PVOID desc = ExAllocatePool2(POOL_FLAG_NON_PAGED, descBytes, 'eVxS');
        if (!desc) {
            s = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(desc, user + 1, descBytes);
        s = SunxiGpuAccelEscVeVc1(gpu->Accel, &gpu->Mem, &req, desc);
        ExFreePoolWithTag(desc, 'eVxS');
        user->check = req.check;
        user->fits = req.fits;
        user->irq_status = req.irq_status;
        user->decoded_mbs = req.decoded_mbs;
        break;
    }
    default:
        s = STATUS_NOT_SUPPORTED;
        break;
    }

    /* Any failed escape (Mesa turns a failed submit into VK_ERROR_DEVICE_LOST). */
    if (!NT_SUCCESS(s)) {
        static volatile LONG s_failLogs = 0;
        const LONG n = InterlockedIncrement(&s_failLogs);
        if (n <= 64 || (n % 256) == 0) {
            SunxiGpuLog(
                "SUNXI_GPU: escape op=%u FAILED 0x%08lx (#%ld, pid %lu, fence next=%lld done=%lld ready=%u fw=%u lease=%u revoked=%ld)\n",
                hdr->op, static_cast<ULONG>(s), n,
                static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(PsGetCurrentProcessId())),
                static_cast<LONGLONG>(gpu->NextFenceSeq), static_cast<LONGLONG>(gpu->CompletedFenceSeq),
                gpu->Ready ? 1u : 0u, gpu->FwBooted ? 1u : 0u, gpu->PowerLeaseHeld ? 1u : 0u,
                gpu->PowerClient.Revoked);
        }
    }

    hdr->status = static_cast<uint32_t>(s);
    return s;
}

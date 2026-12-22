/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_fw_boot_internal.hxx"

namespace sunxi_gpu_fw_boot {

static constexpr ULONG    kKccbLog2         = 7u;     /* 128 slots (ROGUE_FWIF_KCCB_NUMCMDS_LOG2_DEFAULT) */
static constexpr ULONG    kKccbSlotBytes    = PVR_FW_KCCB_CMD_BYTES; /* 88 B: exact sizeof(rogue_fwif_kccb_cmd) */
static constexpr ULONG    kFwccbLog2        = 5u;     /* 32 slots */
static constexpr ULONG    kFwccbSlotBytes   = PVR_FW_KCCB_CMD_BYTES; /* 88 B: exact sizeof(rogue_fwif_fwccb_cmd) */
static constexpr ULONG    kHwrInfoBytes     = 64u * 1024u;
static constexpr ULONG    kSysDataBytes     = 16u * 1024u;
static constexpr LONGLONG kA733GpuBase      = 0x01800000LL;
static constexpr ULONG    kA733GpuMinLen    = 0x00080000u;
static constexpr ULONG    kA733GpuExactLen  = 0x0008FFFFu;

static bool FindGpuResource(PCM_RESOURCE_LIST translated, PHYSICAL_ADDRESS *outPa, ULONG *outLen)
{
    if (!translated || translated->Count != 1u) return false;
    const auto &p = translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < p.Count; ++i) {
        const auto &d = p.PartialDescriptors[i];
        if (d.Type == CmResourceTypeMemory &&
            d.u.Memory.Start.QuadPart == kA733GpuBase &&
            d.u.Memory.Length >= kA733GpuMinLen &&
            !(d.Flags & CM_RESOURCE_MEMORY_READ_ONLY) &&
            d.ShareDisposition == CmResourceShareDeviceExclusive) {
            *outPa = d.u.Memory.Start;
            *outLen = d.u.Memory.Length;
            return true;
        }
    }
    return false;
}

static VOID ZeroFwMem(SUNXI_GPU_FW_MEM *m)
{
    if (m && m->Cpu && m->Size) RtlZeroMemory(m->Cpu, m->Size);
}

/*
 * Boot the firmware. inPlace = false is the first boot: every section and
 * control object is allocated and mapped. inPlace = true is the reboot of a
 * hard reset (the core is already held in soft reset): the runtime keeps its
 * page table and every allocation at the same firmware address, because the
 * client objects (contexts, free lists, HWRT data, the fence page) live in
 * the same firmware heap and refer to each other by address. Only the image
 * and the firmware's own control structures are rebuilt. On failure an
 * in-place boot frees nothing.
 */
static NTSTATUS FwBootImpl(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    ULONGLONG regPhysBase,
    const PVR_CORE_PROFILE *prof,
    ULONG coreClockHz,
    const UCHAR *fwBytes,
    SIZE_T fwSize,
    volatile LONG *revokedFlag,
    bool inPlace)
{
    if (!rt || !regBase || !prof || !fwBytes || fwSize < PVR_FW_BLOCK_SIZE || coreClockHz == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (IsRevoked(revokedFlag)) return STATUS_DEVICE_POWER_FAILURE;

    if (inPlace) {
        if (!rt->PageTable.Cpu || !rt->Code.Cpu || !rt->Data.Cpu || !rt->KccbCtrl.Cpu) {
            return STATUS_DEVICE_NOT_READY;
        }
        rt->Booted = false;
        rt->CoreClockHz = coreClockHz;
    } else {
        RtlZeroMemory(rt, sizeof(*rt));
        rt->CoreClockHz = coreClockHz;
        rt->NextDynOffset = PVR_MIPS_FW_RESERVED_SIZE; /* 0x00100000 */
        rt->KccbSlotCount = (1u << kKccbLog2);
        rt->KccbSlotBytes = kKccbSlotBytes;
        rt->FwccbSlotCount = (1u << kFwccbLog2);
        rt->FwccbSlotBytes = kFwccbSlotBytes;
    }

    /* 1. Validate firmware container & strict BVNC match. */
    PVR_FW_IMAGE fw = {};
    if (!PvrFwParseImage(fwBytes, fwSize, &prof->bvnc, &fw)) {
        TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
            TraceLoggingString("ParseContainer", "Step"),
            TraceLoggingHexUInt64(prof->packed_bvnc, "ExpectedBvnc"),
            TraceLoggingUInt32(static_cast<ULONG>(fwSize), "FwBytes"),
            TraceLoggingNTStatus(STATUS_INVALID_IMAGE_FORMAT, "Status"));
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    uint32_t codeAllocSize = 0u, dataAllocSize = 0u, coreCodeAllocSize = 0u, coreDataAllocSize = 0u;
    PvrFwComputeSectionSizes(&fw, &codeAllocSize, &dataAllocSize, &coreCodeAllocSize, &coreDataAllocSize);

    const PVR_FW_LAYOUT_ENTRY *ePrivData = PvrFwFindSection(&fw, PvrFwSecMipsPrivateData);
    const PVR_FW_LAYOUT_ENTRY *eBootCode = PvrFwFindSection(&fw, PvrFwSecMipsBootCode);
    const PVR_FW_LAYOUT_ENTRY *eBootData = PvrFwFindSection(&fw, PvrFwSecMipsBootData);
    const PVR_FW_LAYOUT_ENTRY *eExcCode  = PvrFwFindSection(&fw, PvrFwSecMipsExceptions);
    const PVR_FW_LAYOUT_ENTRY *eStack    = PvrFwFindSection(&fw, PvrFwSecMipsStack);
    if (!ePrivData || !eBootCode || !eBootData || !eExcCode || !eStack ||
        codeAllocSize == 0u || dataAllocSize == 0u) {
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    rt->BootCodeOff = eBootCode->alloc_offset;
    rt->BootDataOff = eBootData->alloc_offset;
    rt->ExcCodeOff  = eExcCode->alloc_offset;
    rt->StackOff    = eStack->alloc_offset;

    const ULONG busW = prof->phys_bus_width ? prof->phys_bus_width : 36u;
    rt->PhysBusWidth = busW;

    NTSTATUS s = STATUS_SUCCESS;
    if (inPlace) {
        /* Same image as the first boot: the sections must still fit. */
        if (rt->Code.Size < codeAllocSize || rt->Data.Size < dataAllocSize ||
            rt->CoreCode.Size < coreCodeAllocSize || rt->CoreData.Size < coreDataAllocSize) {
            return STATUS_INVALID_IMAGE_FORMAT;
        }
        ZeroFwMem(&rt->Code);
        ZeroFwMem(&rt->Data);
        ZeroFwMem(&rt->CoreCode);
        ZeroFwMem(&rt->CoreData);
    } else {
        /* 2. Allocate 16 KiB MIPS page table (4 x 4 KiB pages). */
        s = AllocFwMem(PVR_MIPS_PT_BYTES, &rt->PageTable);
        if (!NT_SUCCESS(s)) goto fail;

        /* 3. Allocate & map ELF code @ 0x0 and fixed data @ (private_data->base_addr & offset_mask). */
        /* Parameters\FwCachePolicy bit 0 (default 1): firmware code cached
         * by the MIPS; bit 1: its private data and stack too. The host does
         * not touch either after boot. Linux maps everything uncached; on
         * CM-A7 cached code took a CDM job from 168 to 120 us and a 64x64
         * D3D query frame from 519 to 386 us (1.0.0.345, issue 12). Cached
         * data made no further difference. */
        const bool codeUc = (g_SunxiGpuFwCachePolicy & 1u) == 0u;
        const bool dataUc = (g_SunxiGpuFwCachePolicy & 2u) == 0u;
        s = AllocAndMapFixed(rt, 0u, codeAllocSize, busW, codeUc, &rt->Code);
        if (!NT_SUCCESS(s)) goto fail;

        {
            const ULONG dataOff = ePrivData->base_addr & PVR_MIPS_FW_OFFSET_MASK;
            s = AllocAndMapFixed(rt, dataOff, dataAllocSize, busW, dataUc, &rt->Data);
            if (!NT_SUCCESS(s)) goto fail;
        }

        if (coreCodeAllocSize > 0u) {
            s = AllocAndMapDyn(rt, coreCodeAllocSize, busW, codeUc, &rt->CoreCode);
            if (!NT_SUCCESS(s)) goto fail;
        }
        if (coreDataAllocSize > 0u) {
            s = AllocAndMapDyn(rt, coreDataAllocSize, busW, dataUc, &rt->CoreData);
            if (!NT_SUCCESS(s)) goto fail;
        }
    }

    /* 4. Load ELF32 PT_LOAD segments into allocated buffers. */
    if (!PvrFwLoadElfSegments(
            &fw,
            fwBytes, fwSize,
            rt->Code.Cpu, rt->Code.Size,
            rt->Data.Cpu, rt->Data.Size,
            rt->CoreCode.Cpu, rt->CoreCode.Size,
            rt->CoreData.Cpu, rt->CoreData.Size)) {
        s = STATUS_INVALID_IMAGE_FORMAT;
        goto fail;
    }

    /* 5. Fill PVR_MIPS_BOOT_DATA at data_buf + boot_data_entry.alloc_offset. */
    {
        uint64_t ptPages[PVR_MIPS_PT_MAX_PAGES];
        for (ULONG i = 0; i < PVR_MIPS_PT_MAX_PAGES; ++i) {
            ptPages[i] = static_cast<ULONGLONG>(rt->PageTable.Phys.QuadPart) +
                         static_cast<ULONGLONG>(i) * PVR_MIPS_PAGE_SIZE;
        }
        auto *bootData = reinterpret_cast<PVR_MIPS_BOOT_DATA *>(rt->Data.Cpu + rt->BootDataOff);
        const ULONGLONG stackPa = static_cast<ULONGLONG>(rt->Data.Phys.QuadPart) + rt->StackOff;
        if (!PvrMipsFillBootData(bootData, stackPa, regPhysBase, ptPages)) {
            s = STATUS_INTERNAL_ERROR;
            goto fail;
        }
    }

    if (inPlace) {
        /* 6'. Same objects at the same firmware addresses, back to their boot state. */
        ZeroFwMem(&rt->ConnCtl);
        ZeroFwMem(&rt->OsInit);
        ZeroFwMem(&rt->SysInit);
        ZeroFwMem(&rt->KccbCtrl);
        ZeroFwMem(&rt->KccbRing);
        ZeroFwMem(&rt->KccbRtn);
        ZeroFwMem(&rt->FwccbCtrl);
        ZeroFwMem(&rt->FwccbRing);
        ZeroFwMem(&rt->HwrInfo);
        ZeroFwMem(&rt->SysData);
        ZeroFwMem(&rt->OsData);
        ZeroFwMem(&rt->RuntimeCfg);
        ZeroFwMem(&rt->TraceBufCtrl);
        ZeroFwMem(&rt->TraceBuf0);
        ZeroFwMem(&rt->TraceBuf1);
        ZeroFwMem(&rt->GpuUtilFwcb);
        ZeroFwMem(&rt->PowerSync);
        ZeroFwMem(&rt->MmuCacheSync);
    } else {
        /* 6. Allocate & map Config Heap (connection_ctl, osinit, sysinit) + Dynamic FWIF objects. */
        s = AllocAndMapFixed(rt, PVR_MIPS_FWIF_CONN_CTL_OFF, sizeof(PVR_FWIF_CONNECTION_CTL), busW, true, &rt->ConnCtl);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapFixed(rt, PVR_MIPS_FWIF_OSINIT_OFF, sizeof(PVR_FWIF_OSINIT), busW, true, &rt->OsInit);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapFixed(rt, PVR_MIPS_FWIF_SYSINIT_OFF, sizeof(PVR_FWIF_SYSINIT), busW, true, &rt->SysInit);
        if (!NT_SUCCESS(s)) goto fail;

        s = AllocAndMapDyn(rt, sizeof(PVR_CCB_CTRL), busW, true, &rt->KccbCtrl);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, rt->KccbSlotCount * rt->KccbSlotBytes, busW, true, &rt->KccbRing);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, rt->KccbSlotCount * sizeof(ULONG), busW, true, &rt->KccbRtn);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(PVR_CCB_CTRL), busW, true, &rt->FwccbCtrl);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, rt->FwccbSlotCount * rt->FwccbSlotBytes, busW, true, &rt->FwccbRing);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, kHwrInfoBytes, busW, true, &rt->HwrInfo);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, kSysDataBytes, busW, true, &rt->SysData);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(PVR_FWIF_OSDATA), busW, true, &rt->OsData);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(PVR_FWIF_RUNTIME_CFG), busW, true, &rt->RuntimeCfg);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(PVR_FWIF_TRACEBUF), busW, true, &rt->TraceBufCtrl);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, PVR_FWIF_TRACE_DEFAULT_DWORDS * sizeof(ULONG), busW, true, &rt->TraceBuf0);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, PVR_FWIF_TRACE_DEFAULT_DWORDS * sizeof(ULONG), busW, true, &rt->TraceBuf1);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(PVR_FWIF_GPU_UTIL_FWCB), busW, true, &rt->GpuUtilFwcb);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, PVR_MIPS_PAGE_SIZE, busW, true, &rt->FaultPage);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(ULONG), busW, true, &rt->PowerSync);
        if (!NT_SUCCESS(s)) goto fail;
        s = AllocAndMapDyn(rt, sizeof(ULONG), busW, true, &rt->MmuCacheSync);
        if (!NT_SUCCESS(s)) goto fail;
    }

    /* 7. Populate FWIF control structures. */
    {
        auto *kCtrl = reinterpret_cast<PVR_CCB_CTRL *>(rt->KccbCtrl.Cpu);
        kCtrl->write_offset = 0u;
        kCtrl->read_offset = 0u;
        kCtrl->wrap_mask = rt->KccbSlotCount - 1u;
        kCtrl->cmd_size = rt->KccbSlotBytes;

        auto *fCtrl = reinterpret_cast<PVR_CCB_CTRL *>(rt->FwccbCtrl.Cpu);
        fCtrl->write_offset = 0u;
        fCtrl->read_offset = 0u;
        fCtrl->wrap_mask = rt->FwccbSlotCount - 1u;
        fCtrl->cmd_size = rt->FwccbSlotBytes;

        auto *fp = reinterpret_cast<ULONG *>(rt->FaultPage.Cpu);
        for (ULONG i = 0; i < PVR_MIPS_PAGE_SIZE / sizeof(ULONG); ++i) {
            fp[i] = 0xDEADBEE0u;
        }

        auto *osdata = reinterpret_cast<PVR_FWIF_OSDATA *>(rt->OsData.Cpu);
        osdata->power_sync_fw_addr = rt->PowerSync.FwAddr;
        ULONG cswOsFlags = 0u;
        ULONG cswSysFlags = 0u;
        if (g_SunxiGpuFwCtxSwitch == 1u) {
            cswOsFlags = PVR_FWIF_INICFG_OS_CTXSWITCH_GFX_CDM;
            cswSysFlags = PVR_FWIF_INICFG_CTXSWITCH_PROFILE_FAST;
        } else if (g_SunxiGpuFwCtxSwitch != 0u) {
            cswOsFlags = g_SunxiGpuFwCtxSwitch & 0xFFu;
            const ULONG profSel = (g_SunxiGpuFwCtxSwitch >> PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT) & 7u;
            cswSysFlags = (profSel ? profSel : 1u) << PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT;
            cswSysFlags |= (g_SunxiGpuFwCtxSwitch & (PVR_FWIF_INICFG_CTXSWITCH_MODE_RAND | PVR_FWIF_INICFG_CTXSWITCH_SRESET_EN));
        }
        osdata->fw_os_config_flags = cswOsFlags;
        /* rogue_fwif_sysdata::config_flags is at offset 0x00 of SysData. */
        *reinterpret_cast<ULONG *>(rt->SysData.Cpu) = cswSysFlags;

        auto *rcfg = reinterpret_cast<PVR_FWIF_RUNTIME_CFG *>(rt->RuntimeCfg.Cpu);
        rcfg->active_pm_latency_ms = g_SunxiGpuFwApmLatencyMs;
        rcfg->active_pm_latency_persistant = 1u;
        rcfg->core_clock_speed = coreClockHz;
        rcfg->default_dusts_num_init = prof->num_clusters ? prof->num_clusters : 1u;
        rcfg->hcs_deadline_ms = g_SunxiGpuFwHcsDeadlineMs;
        rcfg->wdg_period_us = 0u;

        auto *tbuf = reinterpret_cast<PVR_FWIF_TRACEBUF *>(rt->TraceBufCtrl.Cpu);
        tbuf->log_type = g_SunxiGpuFwLogType;   /* Parameters\\FwLogType, see gpu_backend.cxx */
        tbuf->tracebuf_size_in_dwords = PVR_FWIF_TRACE_DEFAULT_DWORDS;
        tbuf->tracebuf_flags = 0u;
        tbuf->tracebuf[0].trace_buffer_fw_addr = rt->TraceBuf0.FwAddr;
        tbuf->tracebuf[0].trace_buffer_host_ptr = reinterpret_cast<ULONGLONG>(rt->TraceBuf0.Cpu);
        tbuf->tracebuf[1].trace_buffer_fw_addr = rt->TraceBuf1.FwAddr;
        tbuf->tracebuf[1].trace_buffer_host_ptr = reinterpret_cast<ULONGLONG>(rt->TraceBuf1.Cpu);

        auto *util = reinterpret_cast<PVR_FWIF_GPU_UTIL_FWCB *>(rt->GpuUtilFwcb.Cpu);
        util->last_word = 0ULL; /* PVR_FWIF_GPU_UTIL_STATE_IDLE */

        auto *osinit = reinterpret_cast<PVR_FWIF_OSINIT *>(rt->OsInit.Cpu);
        PvrMipsInitOsInit(
            osinit,
            rt->KccbCtrl.FwAddr,
            rt->KccbRing.FwAddr,
            rt->KccbRtn.FwAddr,
            rt->FwccbCtrl.FwAddr,
            rt->FwccbRing.FwAddr,
            rt->HwrInfo.FwAddr,
            rt->OsData.FwAddr);

        auto *sysinit = reinterpret_cast<PVR_FWIF_SYSINIT *>(rt->SysInit.Cpu);
        PvrMipsInitSysInit(
            sysinit,
            static_cast<ULONGLONG>(rt->FaultPage.Phys.QuadPart),
            rt->RuntimeCfg.FwAddr,
            rt->TraceBufCtrl.FwAddr,
            rt->SysData.FwAddr,
            rt->GpuUtilFwcb.FwAddr,
            rt->CoreData.FwAddr,
            coreClockHz);
    }

    KeMemoryBarrier();

    /* 8. Hardware boot sequence (pvr_fw_start + pvr_mips_wrapper_init). */
    {
        bool ok = true;
        const ULONGLONG resetMask = PVR_CR_SOFT_RESET_PBE2_XE_MASK;

        /* Read physical core count if multicore feature present (expej core-count.patch). */
        const ULONG mc = Rd32Safe(regBase, regLength, PVR_CR_MULTICORE_SYSTEM, revokedFlag, &ok);
        rt->CoreCount = (ok && (mc & ~PVR_CR_MULTICORE_SYSTEM_MASK) == 0u && mc > 0u) ? mc : 1u;

        /* Disable default sys_bus_secure protection if present (required on 36.56.104.183). */
        if (prof->has_sys_bus_secure_reset) {
            Wr32Safe(regBase, regLength, PVR_CR_SYS_BUS_SECURE, 0u, revokedFlag, &ok);
            (void)Rd32Safe(regBase, regLength, PVR_CR_SYS_BUS_SECURE, revokedFlag, &ok);
        }

        const bool hasReset2 = (prof->has_xe_tpu2 != 0u);

        /* Assert full soft reset + fence read. */
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, resetMask, revokedFlag, &ok);
        if (hasReset2) {
            Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, PVR_CR_SOFT_RESET2_MASK, revokedFlag, &ok);
        }
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
        if (hasReset2) {
            (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, revokedFlag, &ok);
        }

        /* Release Rascal & Dusts + fence read. */
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, resetMask ^ PVR_CR_SOFT_RESET_RASCALDUSTS, revokedFlag, &ok);
        if (hasReset2) {
            Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, 0ULL, revokedFlag, &ok);
        }
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
        if (hasReset2) {
            (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, revokedFlag, &ok);
        }

        /* Release everything except Garten (MIPS FW processor) + fence read. */
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, PVR_CR_SOFT_RESET_GARTEN, revokedFlag, &ok);
        if (hasReset2) {
            Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, 0ULL, revokedFlag, &ok);
        }
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
        if (hasReset2) {
            (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, revokedFlag, &ok);
        }

        /* Configure SLC misc (512-bit line < 1024 -> bypass burst combiner + PVR_HASH1). */
        ULONG slc = (Rd32Safe(regBase, regLength, PVR_CR_SLC_CTRL_MISC, revokedFlag, &ok) &
                     PVR_CR_SLC_CTRL_MISC_PSG_HAZARD) |
                    PVR_CR_SLC_CTRL_MISC_PVR_HASH1;
        if (prof->slc_cache_line_bytes < 128u) {
            slc |= PVR_CR_SLC_CTRL_MISC_BYPASS_BC;
        }
        Wr32Safe(regBase, regLength, PVR_CR_SLC_CTRL_MISC, slc, revokedFlag, &ok);

        /* Configure MIPS wrapper & REMAP1 (boot code), REMAP2 (boot data), REMAP3 (exceptions). */
        const ULONGLONG bootCodePa = static_cast<ULONGLONG>(rt->Code.Phys.QuadPart) + rt->BootCodeOff;
        const ULONGLONG bootDataPa = static_cast<ULONGLONG>(rt->Data.Phys.QuadPart) + rt->BootDataOff;
        const ULONGLONG excCodePa  = static_cast<ULONGLONG>(rt->Code.Phys.QuadPart) + rt->ExcCodeOff;
        const ULONGLONG remapMask  = 0x000000FFFFFFF000ULL;

        Wr32Safe(regBase, regLength, PVR_CR_MIPS_WRAPPER_CONFIG,
                 (PVR_MIPS_REGISTERS_VBASE >> 16) | PVR_MIPS_WRAPPER_CFG_MICROMIPS, revokedFlag, &ok);

        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP1_CONFIG1,
                 PVR_MIPS_BOOT_REMAP_IN | PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP1_CONFIG2,
                 (bootCodePa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);

        if (prof->has_brn63553) {
            Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP5_CONFIG1, PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
            Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP5_CONFIG2,
                     (bootCodePa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);
        }

        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP2_CONFIG1,
                 PVR_MIPS_DATA_REMAP_IN | PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP2_CONFIG2,
                 (bootDataPa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);

        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP3_CONFIG1,
                 PVR_MIPS_CODE_REMAP_IN | PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP3_CONFIG2,
                 (excCodePa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);

        Wr64Safe(regBase, regLength, PVR_CR_MTS_GARTEN_WRAPPER_CONFIG, 0ULL, revokedFlag, &ok);
        Wr32Safe(regBase, regLength, PVR_CR_MIPS_DEBUG_CONFIG, 0u, revokedFlag, &ok);

        /* AXI-ACE-Lite outer cache configuration before first BIF transaction. */
        Wr64Safe(regBase, regLength, PVR_CR_AXI_ACE_LITE_CONFIG, PVR_CR_AXI_ACE_OUTER_CACHE_VAL, revokedFlag, &ok);

        if (!ok) {
            s = STATUS_DEVICE_POWER_FAILURE;
            goto fail;
        }

        /* Release MIPS firmware processor out of soft reset. */
        KeStallExecutionProcessor(5u);
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, 0ULL, revokedFlag, &ok);
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
        KeStallExecutionProcessor(5u);
        if (!ok) {
            s = STATUS_DEVICE_POWER_FAILURE;
            goto fail;
        }
    }

    /* 9. Poll sysinit->firmware_started with bounded timeout. */
    {
        volatile const PVR_FWIF_SYSINIT *sysinit =
            reinterpret_cast<volatile const PVR_FWIF_SYSINIT *>(rt->SysInit.Cpu);
        volatile const ULONG *bootStagePtr =
            reinterpret_cast<volatile const ULONG *>(rt->Data.Cpu + rt->BootDataOff + PVR_MIPS_BOOT_STAGE_OFFSET);
        volatile const PVR_FWIF_OSINIT *osinit =
            reinterpret_cast<volatile const PVR_FWIF_OSINIT *>(rt->OsInit.Cpu);

        ULONG elapsed = 0u;
        ULONG started = 0u;
        while (elapsed < kBootTimeoutMs) {
            if (IsRevoked(revokedFlag)) {
                s = STATUS_DEVICE_POWER_FAILURE;
                goto fail;
            }
            KeMemoryBarrier();
            started = sysinit->firmware_started;
            if (started != 0u) break;
            DelayMs(5u);
            elapsed += 5u;
        }

        const ULONG stage = *bootStagePtr;
        const ULONG compUpd = osinit->rogue_comp_checks.updated;
        const ULONGLONG fwBvnc = osinit->rogue_comp_checks.fw_bvnc.bvnc;
        const ULONGLONG hwBvnc = osinit->rogue_comp_checks.hw_bvnc.bvnc;
        const ULONG osInitRtnFw = osinit->kernel_ccb_rtn_slots_fw_addr;
        const ULONG rtnPte = reinterpret_cast<const uint32_t *>(rt->PageTable.Cpu)[rt->KccbRtn.FwOffset >> PVR_MIPS_PAGE_SHIFT];

        TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
            TraceLoggingString("BootWait", "Step"),
            TraceLoggingUInt32(started, "FirmwareStarted"),
            TraceLoggingUInt32(stage, "BootStage"),
            TraceLoggingUInt32(elapsed, "ElapsedMs"),
            TraceLoggingUInt32(rt->CoreCount, "CoreCount"),
            TraceLoggingUInt32(compUpd, "CompChecksUpdated"),
            TraceLoggingHexUInt64(fwBvnc, "FwBvnc"),
            TraceLoggingHexUInt64(hwBvnc, "HwBvnc"),
            TraceLoggingHexUInt32(osInitRtnFw, "OsInitKccbRtnFw"),
            TraceLoggingHexUInt32(rtnPte, "KccbRtnPte"),
            TraceLoggingUInt32(fw.header.fw_version_major, "FwMajor"),
            TraceLoggingUInt32(fw.header.fw_version_minor, "FwMinor"),
            TraceLoggingUInt32(fw.header.fw_version_build, "FwBuild"),
            TraceLoggingNTStatus(started ? STATUS_SUCCESS : STATUS_IO_TIMEOUT, "Status"));

        if (started == 0u) {
            if (inPlace) {
                /* Hold the core in reset again; the memory stays for the client objects. */
                SunxiGpuFwHalt(rt, regBase, regLength, revokedFlag);
            } else {
                SunxiGpuFwStop(rt, regBase, regLength, revokedFlag);
            }
            return STATUS_IO_TIMEOUT;
        }
    }

    rt->Booted = true;
    return STATUS_SUCCESS;

fail:
    if (!inPlace) {
        FreeAllFwMem(rt);
    }
    return s;
}

} // namespace sunxi_gpu_fw_boot

NTSTATUS SunxiGpuFwBoot(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    ULONGLONG regPhysBase,
    const PVR_CORE_PROFILE *prof,
    ULONG coreClockHz,
    const UCHAR *fwBytes,
    SIZE_T fwSize,
    volatile LONG *revokedFlag)
{
    return sunxi_gpu_fw_boot::FwBootImpl(rt, regBase, regLength, regPhysBase, prof, coreClockHz,
                                         fwBytes, fwSize, revokedFlag, false);
}

NTSTATUS SunxiGpuFwReboot(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    ULONGLONG regPhysBase,
    const PVR_CORE_PROFILE *prof,
    const UCHAR *fwBytes,
    SIZE_T fwSize,
    volatile LONG *revokedFlag)
{
    if (!rt || rt->CoreClockHz == 0u) return STATUS_DEVICE_NOT_READY;
    return sunxi_gpu_fw_boot::FwBootImpl(rt, regBase, regLength, regPhysBase, prof, rt->CoreClockHz,
                                         fwBytes, fwSize, revokedFlag, true);
}

VOID SunxiGpuFwHalt(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt) return;
    rt->Booted = false;
    if (regBase && !IsRevoked(revokedFlag)) {
        bool ok = true;
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, PVR_CR_SOFT_RESET_PBE2_XE_MASK, revokedFlag, &ok);
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
    }
}

VOID SunxiGpuFwStop(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt) return;
    if (regBase && !IsRevoked(revokedFlag)) {
        bool ok = true;
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, PVR_CR_SOFT_RESET_PBE2_XE_MASK, revokedFlag, &ok);
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
    }
    rt->Booted = false;
    FreeAllFwMem(rt);
}

VOID SunxiGpuRunFwBootSelfTest(SUNXI_GPU_BACKEND *gpu, PCM_RESOURCE_LIST translated)
{
    using namespace sunxi_gpu_fw_boot;

    if (gpu && gpu->FwBooted && gpu->Mapped && gpu->PowerLeaseHeld) {
        ULONG slot = 0u, rtnVal = 0u;
        (void)SunxiGpuFwHealthCheckPing(
            &gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked, &slot, &rtnVal);
        return;
    }

    SUNXI_GPU_POWER_CLIENT power = {};
    NTSTATUS s = SunxiGpuPowerClientConnect(&power);
    TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
        TraceLoggingString("ConnectLease", "Step"),
        TraceLoggingNTStatus(s, "Status"));
    if (!NT_SUCCESS(s)) return;

    SUNXI_GPU_POWER_LEASE lease = {};
    s = SunxiGpuPowerClientAcquire(&power, &lease);
    TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
        TraceLoggingString("AcquireLease", "Step"),
        TraceLoggingUInt32(lease.State, "State"),
        TraceLoggingUInt32(lease.CoreClockHz, "CoreClockHz"),
        TraceLoggingHexUInt64(lease.LeaseToken, "Token"),
        TraceLoggingNTStatus(s, "Status"));
    if (!NT_SUCCESS(s) || !power.LeaseHeld) {
        SunxiGpuPowerClientDisconnect(&power);
        return;
    }

    PUCHAR regBase = nullptr;
    ULONG regLength = 0u;
    ULONGLONG regPhys = kA733GpuBase;
    bool tempMapped = false;

    if (gpu && gpu->Mapped && gpu->RegBase && gpu->RegLength >= kA733GpuMinLen) {
        regBase = gpu->RegBase;
        regLength = gpu->RegLength;
    } else {
        PHYSICAL_ADDRESS pa = {};
        pa.QuadPart = kA733GpuBase;
        ULONG len = kA733GpuExactLen;
        (void)FindGpuResource(translated, &pa, &len);
        regPhys = static_cast<ULONGLONG>(pa.QuadPart);
        regBase = static_cast<PUCHAR>(MmMapIoSpaceEx(pa, len, PAGE_READWRITE | PAGE_NOCACHE));
        regLength = len;
        tempMapped = (regBase != nullptr);
    }

    if (regBase && !IsRevoked(&power.Revoked)) {
        bool ok = true;
        const ULONGLONG rawBvnc = Rd64Safe(regBase, regLength, PVR_CR_CORE_ID_PBVNC, &power.Revoked, &ok);
        PVR_BVNC bvnc = {};
        PVR_CORE_PROFILE prof = {};
        char fwName[40] = {};

        if (ok && PvrDecodePbvncReg(rawBvnc, &bvnc)) {
            PvrResolveProfile(&bvnc, &prof);
            PvrFormatFirmwareName(&bvnc, fwName, sizeof(fwName));

            UCHAR *fwBuf = nullptr;
            SIZE_T fwBytes = 0u;
            NTSTATUS ls = SunxiGpuLoadFirmwareFile(fwName, &fwBuf, &fwBytes);
            TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
                TraceLoggingString("LoadFile", "Step"),
                TraceLoggingString(fwName, "FwName"),
                TraceLoggingUInt32(static_cast<ULONG>(fwBytes), "FwBytes"),
                TraceLoggingNTStatus(ls, "Status"));

            if (NT_SUCCESS(ls) && fwBuf) {
                SUNXI_GPU_FW_RUNTIME rt = {};
                NTSTATUS bs = SunxiGpuFwBoot(
                    &rt, regBase, regLength, regPhys, &prof,
                    lease.CoreClockHz, fwBuf, fwBytes, &power.Revoked);
                if (NT_SUCCESS(bs)) {
                    ULONG slot = 0u, rtnVal = 0u;
                    (void)SunxiGpuFwHealthCheckPing(&rt, regBase, regLength, &power.Revoked, &slot, &rtnVal);
                    SunxiGpuFwStop(&rt, regBase, regLength, &power.Revoked);
                }
                ExFreePool(fwBuf);
            }
        }
    }

    if (tempMapped && regBase) {
        MmUnmapIoSpace(regBase, regLength);
    }

    SunxiGpuPowerClientRelease(&power);
    SunxiGpuPowerClientDisconnect(&power);
}

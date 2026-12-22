/* SPDX-License-Identifier: GPL-2.0-or-later */
// Power and fault recovery share the same private mappings. All calls
// except the initial setup run under HwLock.
static void NpuInvalidateExecution(NPU_ADAPTER *a)
{
    a->GraphResume = FALSE;
#ifdef _KERNEL_MODE
    a->LargeGeneration = 0;
    a->LargeResume = FALSE;
    a->LargeInfo.CommandBytes = 0;
#endif
    a->GraphInfo.CommandBytes = 0;
    a->Coefficients.Count = 0;
#ifdef _KERNEL_MODE
    a->PwVerified = FALSE;
#endif
    RtlZeroMemory(a->VerifiedDepths, sizeof(a->VerifiedDepths));
    a->NnInitialized = FALSE;
    InterlockedExchange(&a->LastIrqStatus, 0);
}

static NTSTATUS NpuSetupMmu(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io)
{
    NpuInvalidateExecution(a);
    a->DmaOutstanding = FALSE;
    a->V83 = Vip83Identity(&a->ChipInfo);
    if (!a->V83) return STATUS_SUCCESS;
    if (!Vip83BuildTables(a->Buffer, (uint64_t)a->BusAddress.QuadPart))
        return STATUS_CONFLICTING_ADDRESSES;
    if (a->Graph && !Vip83MapGraph(a->Buffer, (uint64_t)a->GraphAddress.QuadPart))
        return STATUS_CONFLICTING_ADDRESSES;
#ifdef _KERNEL_MODE
    if (a->LargeGraph && !Vip83MapLarge(a->Buffer,a->LargeGraph))
        return STATUS_CONFLICTING_ADDRESSES;
#endif
    KeMemoryBarrier();
    if (!Vip83Enable(io, (uint64_t)a->BusAddress.QuadPart)) {
        SunxiNpuHwQuiesce(io);
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

// Disarm first. Quiescing an engine that still has outstanding DMA
// requires a verified reset before any page can be reclaimed.
static NTSTATUS NpuPowerDown(NPU_ADAPTER *a)
{
    NTSTATUS st = NpuSynchronize(a, NpuDisarm, a);
    if (!NT_SUCCESS(st)) return st;
    NpuInvalidateExecution(a);
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    if (a->DmaOutstanding || !NpuAllIdle(a, &io)) {
        // Treat a partial idle indication as potentially active DMA even
        // when no software command remained on the completion path.
        a->DmaOutstanding = TRUE;
        if (!SunxiNpuHwSoftReset(&io)) return STATUS_IO_DEVICE_ERROR;
    }
    a->DmaOutstanding = FALSE;
    SunxiNpuHwQuiesce(&io);
    return STATUS_SUCCESS;
}

static BOOLEAN NpuSameDevice(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io)
{
    SUNXI_NPU_CHIP_INFO info = {0};
    SunxiNpuHwProbe(io, &info);
    return SunxiNpuHwMatches(&info, a->ChipInfo.CustomerId) &&
           info.ChipId == a->ChipInfo.ChipId && info.ChipRev == a->ChipInfo.ChipRev;
}

NTSTATUS NpuRecover(NPU_ADAPTER *a)
{
    if (!a->Regs || !a->Buffer || a->Removed) return STATUS_DEVICE_NOT_READY;
    InterlockedExchange(&a->Faulted, 1);
    // Never select a different revision's reset sequence on a failed
    // identification read. Revalidate again before installing the MMU.
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    if (!NpuSameDevice(a, &io)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    NTSTATUS st = NpuSynchronize(a, NpuDisarm, a);
    if (!NT_SUCCESS(st)) return st;
    NpuInvalidateExecution(a);
    if (!SunxiNpuHwSoftReset(&io)) return STATUS_IO_DEVICE_ERROR;
    if (!NpuSameDevice(a, &io)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    st = NpuSetupMmu(a, &io);
    if (!NT_SUCCESS(st)) return st;
    if (a->Removed) return STATUS_DEVICE_NOT_READY;
#ifdef _KERNEL_MODE
    // The CCU rate is managed by PEP, independently of the core reset.
#endif
    InterlockedExchange(&a->Faulted, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS NpuSetHardwarePower(NPU_ADAPTER *a, BOOLEAN d0)
{
    if (a->Removed) return d0 ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
    if (!a->Regs) return STATUS_SUCCESS; // before StartDevice or after StopDevice
    if (d0) {
        // A failed D3 attempt keeps Started set so teardown cannot release
        // live DMA. That state must not be treated as an already healthy D0.
        if (a->Started && !a->Faulted) return STATUS_SUCCESS;
        const BOOLEAN restore = a->GraphResume && !a->Faulted;
        a->GraphResume = FALSE;
        ULONG cid = 0, hz = 0;
        NTSTATUS st = NpuCheckHandoff(a->Pdo, &cid, &hz);
        if (NT_SUCCESS(st) && (cid != a->ChipInfo.CustomerId || !hz || hz != a->HandoffHz))
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
        if (NT_SUCCESS(st)) st = NpuRecover(a);
        if (!NT_SUCCESS(st)) {
            InterlockedExchange(&a->Faulted, 1);
            return st;
        }
        // NpuRecover has verified identity, reset the FE and rebuilt
        // the MMU. The first authorized graph job must repopulate DMA.
        a->GraphResume = restore && a->V83 && a->Graph;
        InterlockedExchange(&a->Started, 1);
        if (a->Removed) {
            InterlockedExchange(&a->Started, 0);
            return STATUS_DEVICE_NOT_READY;
        }
        return STATUS_SUCCESS;
    }
    if (!a->Started && !a->DmaOutstanding) return STATUS_SUCCESS;
    // Preserve only the immutable CPU images across a clean Dx. No
    // pageable data is accessed here. Fault recovery drops eligibility.
    const BOOLEAN restore = a->Started && !a->Faulted && !a->DmaOutstanding &&
        a->GraphImage && (a->GraphInfo.CommandBytes || a->GraphResume);
    NTSTATUS st = NpuPowerDown(a);
    if (NT_SUCCESS(st)) {
        a->GraphResume = restore;
        InterlockedExchange(&a->Started, 0);
    }
    else InterlockedExchange(&a->Faulted, 1);
    return st;
}

// Keep only the identity of the CPU image across clean device power
// transitions. Never access pageable bytes in a power callback. A fault,
// failed transition or explicit recovery invalidates the grant.
static NTSTATUS NpuChangePower(NPU_ADAPTER *a, BOOLEAN d0)
{
#ifdef _KERNEL_MODE
    const BOOLEAN transition = (a->Started != 0) != (d0 != FALSE);
    const uint64_t generation = a->LargeGeneration;
    const ULONG bytes = a->LargeInfo.CommandBytes;
    const BOOLEAN eligible = transition && generation && bytes && a->LargeGraph &&
        a->LargeImage && !a->Faulted && !a->DmaOutstanding && !a->Removed;
#endif
    NTSTATUS st = NpuSetHardwarePower(a,d0);
#ifdef _KERNEL_MODE
    if (NT_SUCCESS(st) && eligible && a->V83 && !a->Removed && !a->Faulted &&
        (a->Started != 0) == (d0 != FALSE)) {
        a->LargeGeneration = generation;
        a->LargeInfo.CommandBytes = bytes;
        a->LargeResume = TRUE;
    }
#endif
    return st;
}

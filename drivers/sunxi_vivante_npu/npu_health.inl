/* SPDX-License-Identifier: GPL-2.0-or-later */
// HwLock and the engine activity reference span the entire repair.
// A data mismatch counts only after the device path marked a fault.
// A bad request from user mode must never cause a reset on its own.
static void NpuRepairEscape(NPU_ADAPTER *a, ULONG op, NTSTATUS failure, BOOLEAN newFault)
{
    if (failure == STATUS_DEVICE_DATA_ERROR && newFault) {
        ++a->BadWritebacks;
        InterlockedExchange(&a->Faulted,1);
        if (a->Regs && !a->Removed) {
            SUNXI_NPU_HW_IO io = MakeNpuIo(a);
            NpuCaptureFault(a,&io,a->LastPingIrq);
        }
    } else if (failure == STATUS_IO_TIMEOUT) {
        ++a->Timeouts;
    } else if (failure != STATUS_IO_DEVICE_ERROR) {
        return;
    }
    if (!a->Faulted || !a->Started || a->Removed || a->TdrActive) return;
    a->LastOp = op;
    a->LastFailure = (ULONG)failure;
    // Keep the original failure visible to the caller. Never issue a
    // second submission here, even after a successful hardware reset.
    NTSTATUS status = NpuRecover(a);
    a->LastRecovery = (ULONG)status;
    if (NT_SUCCESS(status)) ++a->Recovered;
    else ++a->RecoveryFailed;
}

static NTSTATUS NpuHealthSnapshot(NPU_ADAPTER *a, SUNXI_NPU_ESCAPE_HEALTH *p, UINT size)
{
    if (size != sizeof(*p) || p->Reserved) return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    SUNXI_NPU_ESCAPE_HEALTH reply = {0};
    reply.Header = p->Header;
    KeWaitForSingleObject(&a->HwLock,Executive,KernelMode,FALSE,NULL);
    reply.Submitted = (uint64_t)a->JobsSubmitted;
    reply.Completed = (uint64_t)a->JobsCompleted;
    reply.Faults = (uint64_t)a->FaultCount;
    reply.Timeouts = a->Timeouts;
    reply.BadWritebacks = a->BadWritebacks;
    reply.Recovered = a->Recovered;
    reply.RecoveryFailed = a->RecoveryFailed;
    reply.BankFallbacks = a->BankFallbacks;
    reply.LastOp = a->LastOp;
    reply.LastFailure = a->LastFailure;
    reply.LastRecovery = a->LastRecovery;
    reply.Sequence = a->Sequence;
    reply.Flags = (a->Online ? SUNXI_NPU_HEALTH_ONLINE : 0u) |
                  (a->Started ? SUNXI_NPU_HEALTH_D0 : 0u) |
                  (a->Faulted ? SUNXI_NPU_HEALTH_FAULTED : 0u) |
                  (a->DmaOutstanding ? SUNXI_NPU_HEALTH_DMA : 0u);
#ifdef SUNXI_NPU_BOARD_VERIFY
    reply.Flags |= SUNXI_NPU_HEALTH_VERIFY_BUILD;
#endif
    KeReleaseMutex(&a->HwLock,FALSE);
    *p = reply;
    return STATUS_SUCCESS;
}

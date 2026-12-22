/* SPDX-License-Identifier: GPL-2.0-or-later */
static VOID APIENTRY CqSignalFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    const auto *q = static_cast<NpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!pOp) return;
    pOp->PhysicalAdapterMask = 0u;
    if (!q || q->Failed) return;
    auto *f = static_cast<NpuUmdFence *>(pOp->Fence.pDrvPrivate);
    if (!f || f->Device != q->Device) return;
    if (!q->Progress) {
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&f->Value), static_cast<LONG64>(pOp->Value));
    }
    pOp->PhysicalAdapterMask = 1u;
}

static VOID APIENTRY CqWaitForFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    auto *q = static_cast<NpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!pOp) return;
    pOp->PhysicalAdapterMask = 0u;
    if (!q || q->Failed) return;
    auto *f = static_cast<NpuUmdFence *>(pOp->Fence.pDrvPrivate);
    if (!f || f->Device != q->Device) return;
    // DDI 0052 returns the adapter mask to D3D12Core. It broadcasts
    // the application fence operation on the associated virtual context.
    // All data movement and inference on this path use that context.
    if (q->Progress) {
        pOp->PhysicalAdapterMask = 1u;
        return;
    }
    const UINT64 value = static_cast<UINT64>(InterlockedCompareExchange64(
        reinterpret_cast<volatile LONG64 *>(&f->Value), 0, 0));
    if (value < pOp->Value) {
        // This synchronous queue has no deferred wait worker. Do not
        // issue dependent copies or tensors on an unsatisfied wait.
        q->Failed = true;
        ReportUnsupported(f->Device);
        return;
    }
    pOp->PhysicalAdapterMask = 1u;
}

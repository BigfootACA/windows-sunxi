/* SPDX-License-Identifier: GPL-2.0-or-later */
static HRESULT SubmitPacket(NpuUmdCommandQueue *q, const SUNXI_NPU_CMD_PACKET &packet)
{
    auto *dev = q->Device;
    if (q->Failed) return DXGI_ERROR_DEVICE_REMOVED;
    void *cpu = q->Command.memory.CpuBase;
    UINT64 address = q->Command.memory.GpuVa;
    if (q->Progress) {
        const UINT64 completed = *q->Progress;
        MemoryBarrier();
        auto grow = [dev](PacketPage<NpuUmdHeapResource> **out) -> HRESULT {
            auto *page = static_cast<PacketPage<NpuUmdHeapResource> *>(calloc(1, sizeof(**out)));
            if (!page) return E_OUTOFMEMORY;
            HRESULT hr = AllocateBuffer(dev, GpuPageBytes, &page->memory);
            if (FAILED(hr)) {
                free(page);
                return hr;
            }
            *out = page;
            return S_OK;
        };
        const HRESULT acquired = AcquirePacket(&q->Command, q->FenceValue, completed, grow, &cpu, &address);
        if (FAILED(acquired)) return acquired;
    }
    memcpy(cpu, &packet, sizeof(packet));
    MemoryBarrier();
    D3DDDICB_SUBMITCOMMAND submit = {};
    submit.Commands = address;
    submit.CommandLength = sizeof(packet);
    submit.BroadcastContextCount = 1;
    submit.BroadcastContext[0] = q->KmtContext;
    HRESULT hr = dev->KTCallbacks.pfnSubmitCommandCb(dev->hRTDevice.handle, &submit);
    if (FAILED(hr)) return hr;
    // Retire in submission order. Only the legacy one-slot queue needs
    // a blocking CPU wait. A failed signal makes all reuse unsafe.
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU signal = {};
    signal.hContext = q->KmtContext;
    signal.ObjectCount = 1;
    signal.ObjectHandleArray = &q->Fence;
    ++q->FenceValue;
    signal.MonitoredFenceValueArray = &q->FenceValue;
    hr = dev->KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb(dev->hRTDevice.handle, &signal);
    if (SUCCEEDED(hr) && !q->Progress) hr = WaitFence(dev, q->Fence, q->FenceValue);
    if (FAILED(hr)) q->Failed = true;
    return hr;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
// Emit one checked packet at a time. The queue owns each submitted
// command until its fence retires. Stop immediately on a rejected packet.
template<class Submit>
static HRESULT RunGpuConvolution(const SUNXI_QCONV_CREATE &create,
                                 const SUNXI_QCONV_EXECUTE &bindings, Submit submit)
{
    SUNXI_GPU_PLAN plan;
    if (!SunxiGpuPlan(&create, &plan) || !SunxiGpuBindings(&plan, &bindings)) return E_INVALIDARG;
    for (uint32_t i = 0; i < plan.Commands; ++i) {
        SUNXI_NPU_CMD_PACKET packet;
        if (!SunxiGpuPacket(&plan, &bindings, i, &packet)) return E_INVALIDARG;
        const HRESULT hr = submit(packet);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

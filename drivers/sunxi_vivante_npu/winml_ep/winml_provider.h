/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <cstring>
#include <mutex>
#include "ort/onnxruntime_c_api.h"
#include "sunxi_npu_ep.h"
#include "vip_device.h"

namespace sunxi {
// Probe without changing the runtime. An unrelated NPU or a name
// collision must not satisfy a request for this accelerator.
inline OrtStatus *RegisteredVip(const OrtApi *api, OrtEnv *env, const OrtEpDevice **result,
                                const uint64_t *target = nullptr)
{
    *result = nullptr;
    const OrtEpDevice *const *devices = nullptr;
    size_t count = 0;
    if (auto *s = api->GetEpDevices(env, &devices, &count)) return s;
    bool present = false;
    for (size_t i = 0; i < count; ++i) {
        const auto *device = devices[i];
        const char *name = device ? api->EpDevice_EpName(device) : nullptr;
        if (!name || std::strcmp(name, SUNXI_NPU_EP_NAME)) continue;
        const char *vendor = api->EpDevice_EpVendor(device);
        const auto *hw = api->EpDevice_Device(device);
        present = true;
        if (!vendor || std::strcmp(vendor, SUNXI_NPU_EP_VENDOR) || !hw ||
            api->HardwareDevice_Type(hw) != OrtHardwareDeviceType_NPU) {
            *result = nullptr;
            return api->CreateStatus(ORT_EP_FAIL, "Ambiguous or incompatible VIP9000 provider");
        }
        if (target) {
            const auto *metadata = api->EpDevice_EpMetadata(device);
            const char *key = metadata ? api->GetKeyValue(metadata,AdapterMetadata) : nullptr;
            if (!SameLuid(key,*target)) continue;
        }
        if (*result) {
            *result = nullptr;
            return api->CreateStatus(ORT_EP_FAIL,"Ambiguous VIP9000 adapter");
        }
        *result = device;
    }
    if (present && !*result) return api->CreateStatus(ORT_EP_FAIL,"Requested VIP9000 LUID not found");
    return nullptr;
}

using ResolveLibrary = bool (*)(ORTCHAR_T (&)[260]);

inline OrtStatus *EnsureVip(const OrtApi *api, OrtEnv *env, ResolveLibrary resolve,
                            const OrtEpDevice **result, const uint64_t *target = nullptr)
{
    // Serialize registration only. The environment owns the library for
    // the lifetime of its sessions. No global OrtEpDevice pointer is kept.
    static std::mutex lock;
    const std::lock_guard<std::mutex> guard(lock);
    if (auto *s = RegisteredVip(api, env, result, target)) return s;
    if (*result) return nullptr;
    if (!resolve) return api->CreateStatus(ORT_EP_FAIL, "VIP9000 is not registered in this runtime");
    ORTCHAR_T path[260] = {};
    if (!resolve(path) || !path[0]) return api->CreateStatus(ORT_NO_SUCHFILE,
        "VIP9000 execution provider missing from active driver package");
    if (auto *s = api->RegisterExecutionProviderLibrary(env, SUNXI_NPU_EP_NAME, path)) return s;
    OrtStatus *s = RegisteredVip(api, env, result, target);
    if (!s && *result) return nullptr;
    // Undo only our own unsuccessful registration. A later retry after
    // device arrival must not fail with a duplicate library name.
    if (auto *undo = api->UnregisterExecutionProviderLibrary(env, SUNXI_NPU_EP_NAME)) {
        if (!s) return undo;
        api->ReleaseStatus(undo);
    }
    return s ? s : api->CreateStatus(ORT_EP_FAIL, "VIP9000 absent after provider registration");
}

inline OrtStatus *SelectVip(const OrtApi *api, OrtEnv *env, OrtSessionOptions *options,
                            ResolveLibrary resolve, const uint64_t *target = nullptr)
{
    const OrtEpDevice *device = nullptr;
    if (auto *s = EnsureVip(api, env, resolve, &device, target)) return s;
    return api->SessionOptionsAppendExecutionProvider_V2(options, env, &device, 1, nullptr, nullptr, 0);
}
} // namespace sunxi

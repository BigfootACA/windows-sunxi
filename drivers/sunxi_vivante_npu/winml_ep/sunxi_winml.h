/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// User-mode integration for ONNX Runtime API 23+ including Windows ML.
// Link SetupAPI and Advapi32. Reuse the environment across sessions.
#include <windows.h>
#include <setupapi.h>
#include "winml_provider.h"

namespace sunxi {

// Resolve the active signed package using PnP. An older, higher-numbered
// oem*.inf or a DLL in the application's current directory must not win.
inline bool FindInstalledProvider(wchar_t (&path)[MAX_PATH])
{
    const GUID accelerator = {0xf01a9d53,0x3ff6,0x48d2,{0x9f,0x97,0xc8,0xa7,0x00,0x4b,0xe1,0x0c}};
    HDEVINFO list = SetupDiGetClassDevsW(&accelerator, nullptr, nullptr, DIGCF_PRESENT);
    if (list == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    SP_DEVINFO_DATA dev = {};
    dev.cbSize = sizeof(dev);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(list, i, &dev); ++i) {
        WCHAR instance[256] = {};
        constexpr WCHAR prefix[] = L"ACPI\\RADXA920\\";
        if (!SetupDiGetDeviceInstanceIdW(list, &dev, instance, ARRAYSIZE(instance), nullptr) ||
            _wcsnicmp(instance, prefix, ARRAYSIZE(prefix) - 1)) continue;
        WCHAR service[128] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(list, &dev, SPDRP_SERVICE, nullptr,
            reinterpret_cast<BYTE *>(service), sizeof(service) - sizeof(WCHAR), nullptr) ||
            _wcsicmp(service, L"sunxi_vivante_npu")) continue;
        HKEY key = SetupDiOpenDevRegKey(list, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_QUERY_VALUE);
        if (key == INVALID_HANDLE_VALUE) continue;
        WCHAR inf[MAX_PATH] = {};
        DWORD size = sizeof(inf);
        LONG status = RegGetValueW(key, nullptr, L"InfPath", RRF_RT_REG_SZ, nullptr, inf, &size);
        RegCloseKey(key);
        if (status != ERROR_SUCCESS || !*inf || wcspbrk(inf, L"/\\:")) continue;
        WCHAR windows[MAX_PATH], oem[MAX_PATH];
        UINT len = GetSystemWindowsDirectoryW(windows, MAX_PATH);
        if (!len || len >= MAX_PATH || swprintf_s(oem, L"%ls\\INF\\%ls", windows, inf) < 0)
            continue;
        if (!SetupGetInfDriverStoreLocationW(oem, nullptr, nullptr, path, MAX_PATH, nullptr)) continue;
        WCHAR *leaf = wcsrchr(path, L'\\');
        if (!leaf || _wcsicmp(leaf+1, L"sunxi_vivante_npu.inf")) continue;
        *++leaf = 0;
        if (wcscat_s(path, L"sunxi_npu_ep.dll")) continue;
        const DWORD attr = GetFileAttributesW(path);
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            continue;
        found = true;
        break;
    }
    SetupDiDestroyDeviceInfoList(list);
    return found;
}

inline OrtStatus *DiscoverProvider(const OrtApi *api, OrtEnv *env)
{
    const OrtEpDevice *device = nullptr;
    return EnsureVip(api, env, FindInstalledProvider, &device);
}

// Bind the selected VIP even on a machine with several NPUs. Pass false
// to require registration by the host, without registering an EP here.
inline OrtStatus *UseVip9000(const OrtApi *api, OrtEnv *env, OrtSessionOptions *options,
                             bool allowRegistration = true, const uint64_t *target = nullptr)
{
    return SelectVip(api, env, options, allowRegistration ? FindInstalledProvider : nullptr, target);
}

inline OrtStatus *PreferNpu(const OrtApi *api, OrtEnv *env, OrtSessionOptions *options)
{
    if (auto *s = DiscoverProvider(api, env)) return s;
    return api->SessionOptionsSetEpSelectionPolicy(options, OrtExecutionProviderDevicePolicy_PREFER_NPU);
}
} // namespace sunxi

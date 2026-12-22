/* SPDX-License-Identifier: GPL-2.0-or-later */
// Does the D3D12 runtime come to a D3D12 user-mode driver of the sunxi GPU?
// Calls D3D12CreateDevice on the adapter and then asks the driver DLL
// (drivers/sunxi_gpu/umd/d3d12, step 0: it fails every
// OpenAdapter12) how often the runtime called it.
//
// usage: g1-d3d12-probe.exe [hw|warp]
//   hw   (default) the adapter whose description contains "Allwinner"
//   warp the Microsoft Basic Render Driver, to show what a working
//        D3D12CreateDevice prints on this machine
//
// Reading the result on hw:
//   "driver DLL: not loaded"            the runtime never loaded the DLL: either
//                                       the fourth UserModeDriverName entry is
//                                       missing, or the runtime turned the
//                                       adapter down before it (kernel caps)
//   "driver DLL: loaded, 0 calls"       loaded but OpenAdapter12 not called
//   "driver DLL: loaded, N calls"       the runtime reaches the driver: the
//                                       kernel side is acceptable so far
// The exit code is 0 when the program ran; the lines are the result.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstring>
#include <cwchar>

static IDXGIAdapter1 *findAdapter(bool warp)
{
    IDXGIFactory4 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    if (warp) {
        factory->EnumWarpAdapter(__uuidof(IDXGIAdapter1), (void **)&found);
    } else {
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1(&desc);
            if (!found && (wcsstr(desc.Description, L"PowerVR") || wcsstr(desc.Description, L"Allwinner"))) found = adapter;
            else adapter->Release();
        }
    }
    factory->Release();
    return found;
}

int main(int argc, char **argv)
{
    const bool warp = argc > 1 && !std::strcmp(argv[1], "warp");
    IDXGIAdapter1 *adapter = findAdapter(warp);
    if (!adapter) { std::printf("adapter: not found\n"); return 1; }
    DXGI_ADAPTER_DESC1 desc;
    adapter->GetDesc1(&desc);
    std::printf("adapter: %ls (vendor %04x device %04x flags %x)\n", desc.Description,
                desc.VendorId, desc.DeviceId, desc.Flags);

    // Pre-pin sunxi_gpu_d3d12.dll from the display class registry if present, so d3d12core's
    // FreeLibrary on OpenAdapter12 failure does not unload the DLL before we read SunxiD3D12ProbeState.
    HMODULE pinned = nullptr;
    if (!warp) {
        HKEY clsKey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                          L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
                          0, KEY_READ, &clsKey) == ERROR_SUCCESS) {
            for (DWORD idx = 0; !pinned; ++idx) {
                wchar_t sub[64];
                DWORD subLen = 64;
                if (RegEnumKeyExW(clsKey, idx, sub, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                HKEY inst = nullptr;
                if (RegOpenKeyExW(clsKey, sub, 0, KEY_READ, &inst) != ERROR_SUCCESS) continue;
                wchar_t buf[2048] = {};
                DWORD bytes = sizeof(buf) - sizeof(wchar_t), type = 0;
                if (RegQueryValueExW(inst, L"UserModeDriverName", nullptr, &type, (BYTE *)buf, &bytes) == ERROR_SUCCESS &&
                    type == REG_MULTI_SZ) {
                    const wchar_t *p = buf;
                    for (int n = 0; *p; ++n, p += wcslen(p) + 1) {
                        if (wcsstr(p, L"sunxi_gpu_d3d12.dll")) {
                            pinned = LoadLibraryW(p);
                            break;
                        }
                    }
                }
                RegCloseKey(inst);
            }
            RegCloseKey(clsKey);
        }
    }

    static const struct { D3D_FEATURE_LEVEL level; const char *name; } levels[] = {
        { D3D_FEATURE_LEVEL_12_0, "12_0" }, { D3D_FEATURE_LEVEL_11_1, "11_1" },
        { D3D_FEATURE_LEVEL_11_0, "11_0" }, { D3D_FEATURE_LEVEL_1_0_CORE, "1_0_CORE" },
    };
    for (const auto &l : levels) {
        // A null device pointer asks only whether a device could be made.
        HRESULT test = D3D12CreateDevice(adapter, l.level, __uuidof(ID3D12Device), nullptr);
        ID3D12Device *device = nullptr;
        HRESULT hr = D3D12CreateDevice(adapter, l.level, __uuidof(ID3D12Device), (void **)&device);
        std::printf("D3D12CreateDevice %-8s: test 0x%08lx, create 0x%08lx%s\n", l.name,
                    (unsigned long)test, (unsigned long)hr, device ? " (device made)" : "");
        if (device) device->Release();
    }

    HMODULE driver = GetModuleHandleW(L"sunxi_gpu_d3d12.dll");
    if (!driver) {
        std::printf("driver DLL: not loaded\n");
    } else {
        typedef LONG (APIENTRY *StateFn)(void);
        StateFn state = (StateFn)(void *)GetProcAddress(driver, "SunxiD3D12ProbeState");
        wchar_t path[MAX_PATH] = L"?";
        GetModuleFileNameW(driver, path, MAX_PATH);
        std::printf("driver DLL: loaded, %ld calls of OpenAdapter12 (%ls)\n",
                    state ? state() : -1L, path);
    }
    if (pinned) FreeLibrary(pinned);
    adapter->Release();
    return 0;
}

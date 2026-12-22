/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Windows ML C catalog from Microsoft.Windows.AI.MachineLearning.
// Keep this object alive on the initializing thread until ORT is released.
#include <WinMLEpCatalog.h>
#include <cstdio>
#include <roapi.h>
#include "winml_runtime.h"
#include "winml_provider.h"

namespace sunxi {
struct CatalogReport {
    unsigned count = 0, matches = 0, ready = 0, certified = 0;
    std::wstring library;
    HRESULT apartment = E_FAIL;
    HMODULE module = nullptr;
    WinMLEpCatalogHandle catalog = nullptr;
    decltype(&WinMLEpCatalogRelease) release = nullptr;
    CatalogReport() = default;
    CatalogReport(const CatalogReport &) = delete;
    CatalogReport &operator=(const CatalogReport &) = delete;
    ~CatalogReport() {
        if (catalog && release) release(catalog);
        if (module) FreeLibrary(module);
        if (SUCCEEDED(apartment)) RoUninitialize();
    }

    static BOOL CALLBACK visit(WinMLEpHandle, const WinMLEpInfo *info, void *opaque) {
        if (!info || !info->name) return TRUE;
        auto &report = *static_cast<CatalogReport *>(opaque);
        ++report.count;
        if (!std::strcmp(info->name,SUNXI_NPU_EP_NAME)) {
            ++report.matches;
            if (info->readyState == WinMLEpReadyState_Ready &&
                info->libraryPath && *info->libraryPath) {
                ++report.ready;
                if (info->certification == WinMLEpCertification_Certified) ++report.certified;
            }
        }
        std::printf("catalog provider=%s version=%s state=%u certification=%u package=%s\n",
                    info->name,info->version ? info->version : "",
                    static_cast<unsigned>(info->readyState),static_cast<unsigned>(info->certification),
                    info->packageFamilyName ? info->packageFamilyName : "");
        return TRUE;
    }

    template<class Fn> static Fn lookup(HMODULE dll, const char *symbol) {
        auto p = GetProcAddress(dll,symbol);
        Fn result = nullptr;
        static_assert(sizeof(p) == sizeof(result));
        std::memcpy(&result,&p,sizeof(p));
        return result;
    }

    // Package metadata can omit the family for an uncertified provider.
    // Check the catalog's resolved absolute path against the OS package
    // registry, including the publisher identity. Reject name collisions.
    static bool isInstalledLibrary(const std::wstring &candidate) {
        constexpr auto family = L"ClassFun.VivanteVIP9000.WinML_54kkzrv480kbt";
        UINT32 count = 0, chars = 0;
        if (GetPackagesByPackageFamily(family,&count,nullptr,&chars,nullptr) != ERROR_INSUFFICIENT_BUFFER ||
            !count || !chars) return false;
        std::vector<PWSTR> names(count);
        std::vector<WCHAR> storage(chars);
        if (GetPackagesByPackageFamily(family,&count,names.data(),&chars,storage.data()) != ERROR_SUCCESS)
            return false;
        for (UINT32 i = 0; i < count; ++i) {
            UINT32 len = 0;
            if (GetPackagePathByFullName(names[i],&len,nullptr) != ERROR_INSUFFICIENT_BUFFER || !len) continue;
            std::vector<WCHAR> root(len);
            if (GetPackagePathByFullName(names[i],&len,root.data()) != ERROR_SUCCESS) continue;
            const auto full = std::wstring(root.data()) + L"\\sunxi_npu_ep.dll";
            if (CompareStringOrdinal(full.c_str(),-1,candidate.c_str(),-1,TRUE) != CSTR_EQUAL) continue;
            DWORD attr = GetFileAttributesW(full.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)))
                return true;
        }
        return false;
    }

    HRESULT inspect(const WindowsMlRuntime &runtime) {
        if (module || catalog || SUCCEEDED(apartment)) return E_UNEXPECTED;
        const auto last = runtime.path.find_last_of(L"\\/");
        if (last == std::wstring::npos) return E_INVALIDARG;
        const auto path = runtime.path.substr(0,last+1) + L"Microsoft.Windows.AI.MachineLearning.dll";
        apartment = RoInitialize(RO_INIT_MULTITHREADED);
        if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return apartment;
        module = LoadLibraryExW(path.c_str(),nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return HRESULT_FROM_WIN32(GetLastError());
        const auto create = lookup<decltype(&WinMLEpCatalogCreate)>(module,"WinMLEpCatalogCreate");
        const auto enumerate = lookup<decltype(&WinMLEpCatalogEnumProviders)>(module,"WinMLEpCatalogEnumProviders");
        release = lookup<decltype(&WinMLEpCatalogRelease)>(module,"WinMLEpCatalogRelease");
        if (!create || !enumerate || !release) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        HRESULT hr = create(&catalog);
        if (FAILED(hr)) return hr;
        return catalog ? enumerate(catalog,visit,this) : E_UNEXPECTED;
    }

    HRESULT prepare() {
        library.clear();
        ready = certified = 0;
        if (!catalog || matches != 1) return HRESULT_FROM_WIN32(matches ? ERROR_DUP_NAME : ERROR_NOT_FOUND);
        const auto find = lookup<decltype(&WinMLEpCatalogFindProvider)>(module,"WinMLEpCatalogFindProvider");
        const auto ensure = lookup<decltype(&WinMLEpEnsureReady)>(module,"WinMLEpEnsureReady");
        const auto state = lookup<decltype(&WinMLEpGetReadyState)>(module,"WinMLEpGetReadyState");
        const auto cert = lookup<decltype(&WinMLEpGetCertification)>(module,"WinMLEpGetCertification");
        const auto size = lookup<decltype(&WinMLEpGetLibraryPathSize)>(module,"WinMLEpGetLibraryPathSize");
        const auto path = lookup<decltype(&WinMLEpGetLibraryPath)>(module,"WinMLEpGetLibraryPath");
        if (!find || !ensure || !state || !cert || !size || !path) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        WinMLEpHandle ep = nullptr;
        HRESULT hr = find(catalog,SUNXI_NPU_EP_NAME,nullptr,&ep);
        if (FAILED(hr)) return hr;
        if (!ep) return E_UNEXPECTED;
        if (FAILED(hr = ensure(ep))) return hr;
        WinMLEpReadyState actual{};
        WinMLEpCertification level{};
        if (FAILED(hr = state(ep,&actual)) || FAILED(hr = cert(ep,&level))) return hr;
        if (actual != WinMLEpReadyState_Ready) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
        size_t bytes = 0;
        if (FAILED(hr = size(ep,&bytes))) return hr;
        if (bytes < 2 || bytes > 131072) return E_INVALIDARG;
        std::vector<char> raw(bytes);
        if (FAILED(hr = path(ep,bytes,raw.data(),nullptr))) return hr;
        if (raw.back() != '\0' || std::strlen(raw.data()) != bytes-1) return E_INVALIDARG;
        int n = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,raw.data(),-1,nullptr,0);
        if (!n) return HRESULT_FROM_WIN32(GetLastError());
        std::vector<WCHAR> wide(n);
        if (!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,raw.data(),-1,wide.data(),n))
            return HRESULT_FROM_WIN32(GetLastError());
        if (!isInstalledLibrary(wide.data())) return E_ACCESSDENIED;
        library = wide.data();
        ready = 1;
        certified = level == WinMLEpCertification_Certified;
        return S_OK;
    }

    // ORT registration belongs to one environment. Windows ML's C API
    // supplies the library and does not perform that registration for us.
    OrtStatus *select(const OrtApi *api, OrtEnv *env, OrtSessionOptions *opts, bool prefer = false,
                      const uint64_t *target = nullptr) const {
        if (prefer && target) return api->CreateStatus(ORT_INVALID_ARGUMENT,"PREFER_NPU cannot pin a LUID");
        if (!ready || library.empty()) return api->CreateStatus(ORT_EP_FAIL,"Prepare the WinML provider first");
        const OrtEpDevice *device = nullptr;
        static std::mutex guard;
        const std::lock_guard<std::mutex> lock(guard);
        if (auto *s = RegisteredVip(api,env,&device,target)) return s;
        if (!device) {
            if (auto *s = api->RegisterExecutionProviderLibrary(env,SUNXI_NPU_EP_NAME,library.c_str())) return s;
            auto *failure = RegisteredVip(api,env,&device,target);
            if (failure || !device) {
                if (auto *undo = api->UnregisterExecutionProviderLibrary(env,SUNXI_NPU_EP_NAME))
                    api->ReleaseStatus(undo);
                return failure ? failure : api->CreateStatus(ORT_EP_FAIL,"The catalog EP exposes no VIP9000 device");
            }
        }
        HMODULE active = GetModuleHandleW(L"sunxi_npu_ep.dll");
        wchar_t loaded[MAX_PATH] = {};
        if (!active || !GetModuleFileNameW(active,loaded,MAX_PATH) || _wcsicmp(loaded,library.c_str()))
            return api->CreateStatus(ORT_EP_FAIL,"Wrong VIP9000 provider loaded in this process");
        if (prefer) return api->SessionOptionsSetEpSelectionPolicy(opts,OrtExecutionProviderDevicePolicy_PREFER_NPU);
        return api->SessionOptionsAppendExecutionProvider_V2(opts,env,&device,1,nullptr,nullptr,0);
    }
};
} // namespace sunxi

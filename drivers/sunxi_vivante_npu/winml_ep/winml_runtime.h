/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Unpackaged native clients. Resolve the current user's Microsoft
// framework package, filtering architecture before loading any DLL.
#include <windows.h>
#include <appmodel.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include "ort/onnxruntime_c_api.h"

namespace sunxi {
struct WindowsMlRuntime {
    std::wstring path;
    std::wstring package;
    HMODULE module = nullptr;
    const OrtApiBase *base = nullptr;
    const OrtApi *api = nullptr;

    WindowsMlRuntime() = default;
    WindowsMlRuntime(const WindowsMlRuntime &) = delete;
    WindowsMlRuntime &operator=(const WindowsMlRuntime &) = delete;
    ~WindowsMlRuntime() { if (module) FreeLibrary(module); }

    // The caller keeps this object alive until every ORT object is released.
    bool open(const std::wstring &file) {
        if (module || file.empty()) return false;
        HMODULE candidate = LoadLibraryExW(file.c_str(),nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!candidate) return false;
        FARPROC entry = GetProcAddress(candidate,"OrtGetApiBase");
        decltype(&OrtGetApiBase) get = nullptr;
        static_assert(sizeof(entry) == sizeof(get));
        std::memcpy(&get,&entry,sizeof(entry));
        const OrtApiBase *version = get ? get() : nullptr;
        const OrtApi *functions = version ? version->GetApi(ORT_API_VERSION) : nullptr;
        if (!functions) {
            FreeLibrary(candidate);
            return false;
        }
        path = file;
        module = candidate;
        base = version;
        api = functions;
        return true;
    }

    bool discover() {
#if defined(_M_ARM64)
        constexpr UINT32 arch = PROCESSOR_ARCHITECTURE_ARM64;
#elif defined(_M_X64)
        constexpr UINT32 arch = PROCESSOR_ARCHITECTURE_AMD64;
#else
#error Build the native Windows ML client for ARM64 or x64
#endif
        struct Candidate {
            std::wstring name, file;
            UINT64 version;
        };
        // Search in major-version order. 1.8 and 2.x use different
        // package version numbering schemes, so sort within each family.
        constexpr LPCWSTR families[] = {
            L"Microsoft.WindowsAppRuntime.2_8wekyb3d8bbwe",
            L"Microsoft.WindowsAppRuntime.1.8_8wekyb3d8bbwe"
        };
        for (const auto *family : families) {
            UINT32 count = 0, length = 0;
            if (GetPackagesByPackageFamily(family,&count,nullptr,&length,nullptr) != ERROR_INSUFFICIENT_BUFFER ||
                !count || !length) continue;
            std::vector<PWSTR> names(count);
            std::vector<wchar_t> text(length);
            if (GetPackagesByPackageFamily(family,&count,names.data(),&length,text.data()) != ERROR_SUCCESS)
                continue;
            std::vector<Candidate> choices;
            for (UINT32 i = 0; i < count; ++i) {
                UINT32 required = 0;
                if (PackageIdFromFullName(names[i],PACKAGE_INFORMATION_BASIC,&required,nullptr) !=
                        ERROR_INSUFFICIENT_BUFFER || required < sizeof(PACKAGE_ID)) continue;
                std::vector<BYTE> storage(required);
                if (PackageIdFromFullName(names[i],PACKAGE_INFORMATION_BASIC,&required,storage.data()) !=
                    ERROR_SUCCESS) continue;
                const auto *id = reinterpret_cast<const PACKAGE_ID *>(storage.data());
                if (id->processorArchitecture != arch || !id->publisherId ||
                    _wcsicmp(id->publisherId,L"8wekyb3d8bbwe")) continue;
                UINT32 chars = 0;
                if (GetPackagePathByFullName(names[i],&chars,nullptr) != ERROR_INSUFFICIENT_BUFFER || !chars)
                    continue;
                std::vector<wchar_t> folder(chars);
                if (GetPackagePathByFullName(names[i],&chars,folder.data()) != ERROR_SUCCESS) continue;
                std::wstring file(folder.data());
                file += L"\\onnxruntime.dll";
                choices.push_back({names[i],file,id->version.Version});
            }
            std::sort(choices.begin(),choices.end(),[](const Candidate &a, const Candidate &b) {
                return a.version > b.version;
            });
            for (const auto &choice : choices) {
                if (!open(choice.file)) continue;
                package = choice.name;
                return true;
            }
        }
        return false;
    }
};
} // namespace sunxi

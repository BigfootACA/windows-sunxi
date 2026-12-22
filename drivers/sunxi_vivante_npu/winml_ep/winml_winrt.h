/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Native WinRT registration for an unpackaged ARM64 client. Load the
// activation factory from the same Windows App Runtime as its ORT.
#include <stdexcept>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Microsoft.Windows.AI.MachineLearning.h>
#include "winml_catalog.h"

namespace sunxi {
struct WinrtProvider {
    using Provider = winrt::Microsoft::Windows::AI::MachineLearning::ExecutionProvider;
    Provider provider{nullptr};
    HMODULE dll = nullptr;
    std::wstring library;
    HRESULT apartment = E_FAIL;
    WinrtProvider() = default;
    WinrtProvider(const WinrtProvider &) = delete;
    WinrtProvider &operator=(const WinrtProvider &) = delete;
    ~WinrtProvider() {
        provider = nullptr;
        if (dll) FreeLibrary(dll);
        if (SUCCEEDED(apartment)) RoUninitialize();
    }

    void registerVip(const WindowsMlRuntime &runtime) {
        namespace ml = winrt::Microsoft::Windows::AI::MachineLearning;
        if (dll || SUCCEEDED(apartment)) throw std::runtime_error("WinRT provider already initialized");
        apartment = RoInitialize(RO_INIT_MULTITHREADED);
        winrt::check_hresult(apartment);
        const auto dir = runtime.path.find_last_of(L"\\/");
        if (dir == std::wstring::npos) throw std::runtime_error("Missing Windows ML runtime location");
        const auto path = runtime.path.substr(0,dir+1) + L"Microsoft.Windows.AI.MachineLearning.dll";
        dll = LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) winrt::throw_last_error();
        using Activate = HRESULT (WINAPI *)(HSTRING, ::IActivationFactory**);
        const auto activate = CatalogReport::lookup<Activate>(dll,"DllGetActivationFactory");
        if (!activate) throw std::runtime_error("WinRT activation factory unavailable");
        const winrt::hstring name(L"Microsoft.Windows.AI.MachineLearning.ExecutionProviderCatalog");
        winrt::com_ptr<::IActivationFactory> factory;
        winrt::check_hresult(activate(reinterpret_cast<HSTRING>(winrt::get_abi(name)),factory.put()));
        const auto catalog = factory.as<ml::IExecutionProviderCatalogStatics>().GetDefault();
        if (!catalog) throw std::runtime_error("No Windows ML catalog");
        for (auto const &ep : catalog.FindAllProviders()) {
            if (winrt::to_string(ep.Name()) != SUNXI_NPU_EP_NAME) continue;
            if (provider) throw std::runtime_error("Duplicate Windows ML providers");
            provider = ep;
        }
        if (!provider) throw std::runtime_error("Missing VIP9000 Windows ML extension");
        if (provider.ReadyState() != ml::ExecutionProviderReadyState::Ready) {
            const auto result = provider.EnsureReadyAsync().get();
            if (provider.ReadyState() != ml::ExecutionProviderReadyState::Ready) {
                std::fprintf(stderr,"WinRT preparation failed, 0x%08x %ls\n",
                             unsigned(result.ExtendedError()),result.DiagnosticText().c_str());
                throw std::runtime_error("WinRT provider not ready");
            }
        }
        library = provider.LibraryPath().c_str();
        if (!CatalogReport::isInstalledLibrary(library))
            throw std::runtime_error("Unexpected Windows ML package path");
        std::printf("WinRT ready provider=%ls certification=%u library=%ls\n",
                    provider.Name().c_str(),unsigned(provider.Certification()),library.c_str());
        if (!provider.TryRegister()) throw std::runtime_error("Windows ML TryRegister failed");
        std::puts("WinRT ExecutionProvider.TryRegister succeeded");
    }
};
} // namespace sunxi

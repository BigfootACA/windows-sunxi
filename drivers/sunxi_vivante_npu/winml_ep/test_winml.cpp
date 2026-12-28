/* SPDX-License-Identifier: GPL-2.0-or-later */
// Run from an empty app directory with the Windows ML runtime path and
// the center-tap model written by run_qconv.py. No app-local VIP library.
#include <cstdio>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>
#include <cwchar>
#include <stdexcept>
#include <string>
#include "sunxi_winml.h"
#include "winml_runtime.h"
#ifdef SUNXI_WINML_CATALOG
#include "winml_catalog.h"
#endif
#ifdef SUNXI_WINML_WINRT
#include "winml_winrt.h"
#endif

namespace {
struct Runtime {
    const OrtApi *api;
    OrtEnv *environment = nullptr;
    OrtSessionOptions *options = nullptr;
    OrtSession *session = nullptr;
    OrtMemoryInfo *memory = nullptr;
    OrtValue *input = nullptr, *output = nullptr;

    explicit Runtime(const OrtApi *a) : api(a) {}
    ~Runtime() {
        if (output) api->ReleaseValue(output);
        if (input) api->ReleaseValue(input);
        if (memory) api->ReleaseMemoryInfo(memory);
        if (session) api->ReleaseSession(session);
        if (options) api->ReleaseSessionOptions(options);
        if (environment) api->ReleaseEnv(environment);
    }
    void check(OrtStatus *s) const {
        if (!s) return;
        std::string msg(api->GetErrorMessage(s));
        api->ReleaseStatus(s);
        throw std::runtime_error(msg);
    }
};

template<class T> T Proc(HMODULE mod, const char *name) {
    FARPROC p = GetProcAddress(mod, name);
    if (!p) throw std::runtime_error(name);
    T result;
    static_assert(sizeof(result) == sizeof(p));
    std::memcpy(&result, &p, sizeof(p));
    return result;
}

#include "winml_mobilenet.inl"
#include "winml_mnist.inl"
#include "winml_dynamic.inl"
#include "winml_context.inl"

enum class Selection { PreferNpu, Vip, Registered, Catalog, RequireCatalog, Ready, CatalogOnly, CatalogPrefer, Winrt };

int Run(const wchar_t *runtime, const wchar_t *model, Selection mode, const wchar_t *sample, bool mnist,
        size_t contextCount, wchar_t **contextFiles, const uint64_t *target) {
    sunxi::WindowsMlRuntime winml;
    const bool automatic = !_wcsicmp(runtime,L"--auto");
    if (!(automatic ? winml.discover() : winml.open(runtime)))
        throw std::runtime_error("No compatible Windows ML runtime with ORT API 23");
    const OrtApi *api = winml.api;
    std::printf("ORT %s from %ls\n", winml.base->GetVersionString(),winml.path.c_str());
#ifdef SUNXI_WINML_CATALOG
    sunxi::CatalogReport report;
#endif
#ifdef SUNXI_WINML_WINRT
    sunxi::WinrtProvider projected;
#endif
    Runtime r(api);
    r.check(api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "VIP9000", &r.environment));
    r.check(api->CreateSessionOptions(&r.options));
    r.check(api->SetSessionGraphOptimizationLevel(r.options, ORT_DISABLE_ALL));
    r.check(api->AddSessionConfigEntry(r.options, "session.disable_cpu_ep_fallback", "1"));
    const OrtEpDevice *registered = nullptr;
    r.check(sunxi::RegisteredVip(api, r.environment, &registered, target));
    std::printf("VIP9000 present before app registration %s\n", registered ? "yes" : "no");
    const bool only = mode == Selection::CatalogOnly || mode == Selection::CatalogPrefer;
    const bool inspect = mode == Selection::Catalog || mode == Selection::RequireCatalog || mode == Selection::Ready;
    std::wstring expected;
    if (mode == Selection::Winrt) {
#ifdef SUNXI_WINML_WINRT
        if (registered) throw std::runtime_error("Expected a fresh environment");
        projected.registerVip(winml);
        r.check(sunxi::SelectVip(api,r.environment,r.options,nullptr,target));
        expected = projected.library;
#else
        std::fputs("This client lacks WinRT support (SUNXI_WINML_WINRT). "
                   "Use the client built by package/Build-WinML.ps1.\n", stderr);
        return 3;
#endif
    } else if (inspect || only) {
#ifdef SUNXI_WINML_CATALOG
        HRESULT hr = report.inspect(winml);
        if (SUCCEEDED(hr) && mode != Selection::Catalog) hr = report.prepare();
        std::printf("catalog count=%u VIP9000 matches=%u ready=%u ready_certified=%u\n",
                    report.count,report.matches,report.ready,report.certified);
        if (FAILED(hr)) {
            std::fprintf(stderr,"Windows ML catalog HRESULT 0x%08lx\n",hr);
            return 3;
        }
        if (report.ready) std::printf("Catalog library %ls\n",report.library.c_str());
        if (mode == Selection::RequireCatalog && report.certified != 1) return 4;
        if (inspect) return 0;
        if (registered) throw std::runtime_error("Expected a fresh environment");
        r.check(report.select(api,r.environment,r.options,mode == Selection::CatalogPrefer,target));
        expected = report.library;
#else
        std::fputs("This client lacks catalog support (SUNXI_WINML_CATALOG). "
                   "Use the client built by package/Build-WinML.ps1.\n", stderr);
        return 3;
#endif
    } else {
        if (mode == Selection::PreferNpu)
            r.check(sunxi::PreferNpu(api, r.environment, r.options));
        else
            r.check(sunxi::UseVip9000(api, r.environment, r.options, mode == Selection::Vip, target));
        wchar_t location[MAX_PATH] = {};
        if (!sunxi::FindInstalledProvider(location)) throw std::runtime_error("Missing DriverStore package");
        expected = location;
    }
    const bool dynamicSample = sample && !mnist && !std::wcscmp(sample,L"--dynamic");
    if (mnist) {
        r.check(api->SetSessionGraphOptimizationLevel(r.options,ORT_ENABLE_BASIC));
        r.check(api->SetIntraOpNumThreads(r.options,1));
    } else if (sample && !dynamicSample) MobileNetOptions(r,r.options);
    r.check(api->CreateSession(r.environment, model, r.options, &r.session));

    HMODULE ep = GetModuleHandleW(L"sunxi_npu_ep.dll");
    wchar_t loaded[MAX_PATH] = {};
    if (!ep || !GetModuleFileNameW(ep, loaded, MAX_PATH) || _wcsicmp(loaded, expected.c_str()))
        throw std::runtime_error("Expected the installed VIP9000 provider");
    std::printf("Provider %ls\n", loaded);
    const auto open = Proc<decltype(&SunxiNpuEpOpen)>(ep, "SunxiNpuEpOpen");
    const auto close = Proc<decltype(&SunxiNpuEpClose)>(ep, "SunxiNpuEpClose");
    const auto query = Proc<decltype(&SunxiNpuEpQueryDeviceInfo)>(ep, "SunxiNpuEpQueryDeviceInfo");
    auto info = [&]() {
        SUNXI_NPU_EP_DEVICE_INFO value = {};
        SUNXI_NPU_EP_HANDLE h = nullptr;
        if (target) {
            const auto byId = Proc<decltype(&SunxiNpuEpOpenByLuid)>(ep,"SunxiNpuEpOpenByLuid");
            if (byId(*target,&h)) throw std::runtime_error("Selected NPU is unavailable");
        } else if (open(&h)) throw std::runtime_error("No NPU");
        int rc = query(h, &value);
        close(h);
        if (rc || value.ChipId != 0x9000 || value.CustomerId != 0x1000003b)
            throw std::runtime_error("Wrong accelerator");
        const uint64_t actual = (uint64_t(uint32_t(value.AdapterLuidHigh)) << 32) | value.AdapterLuidLow;
        if (target && *target != actual) throw std::runtime_error("Unexpected NPU LUID");
        return value;
    };
    const auto deviceInfo = info();
    std::printf("Adapter LUID 0x%08x%08x\n",unsigned(deviceInfo.AdapterLuidHigh),unsigned(deviceInfo.AdapterLuidLow));

    if (contextFiles) return RunContext(r,contextCount,contextFiles,info);
    if (dynamicSample) return RunDynamic(r,info);
    if (mnist) return RunMnist(r,model,sample,info);
    if (sample) return RunMobileNet(r,model,sample,info);
    uint8_t data[64] = {};
    const int64_t dims[] = {1,1,8,8};
    const char *x = "x", *y = "y";
    r.check(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &r.memory));
    r.check(api->CreateTensorWithDataAsOrtValue(r.memory, data, sizeof(data), dims, 4,
            ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8, &r.input));
    auto previous = info();
    unsigned long long completions = 0;
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 0; i < 64; ++i) data[i] = uint8_t(i + 32 * pass);
        const OrtValue *in[] = {r.input};
        r.check(api->Run(r.session, nullptr, &x, in, 1, &y, 1, &r.output));
        void *raw = nullptr;
        size_t bytes = 0;
        r.check(api->GetTensorSizeInBytes(r.output, &bytes));
        r.check(api->GetTensorMutableData(r.output, &raw));
        if (bytes != 36 || !raw) throw std::runtime_error("Invalid output");
        for (size_t i = 0; i < 36; ++i)
            if (static_cast<uint8_t *>(raw)[i] != data[9 + i / 6 * 8 + i % 6])
                throw std::runtime_error("Convolution mismatch");
        api->ReleaseValue(r.output);
        r.output = nullptr;
        // One convolution can complete in one job. Cold-start checks and
        // optional DualPassVerify can add jobs. Require progress on every run.
        const auto after = info();
        if (after.AdapterLuidLow != previous.AdapterLuidLow ||
            after.AdapterLuidHigh != previous.AdapterLuidHigh ||
            after.FaultCount != previous.FaultCount ||
            after.JobsCompleted <= previous.JobsCompleted ||
            after.JobsSubmitted <= previous.JobsSubmitted ||
            after.JobsCompleted - previous.JobsCompleted != after.JobsSubmitted - previous.JobsSubmitted) {
            std::fprintf(stderr, "Run %u submitted %llu -> %llu, completed %llu -> %llu, faults %llu -> %llu\n",
                         pass + 1, previous.JobsSubmitted, after.JobsSubmitted, previous.JobsCompleted,
                         after.JobsCompleted, previous.FaultCount, after.FaultCount);
            throw std::runtime_error("NPU adapter or counter mismatch");
        }
        completions += after.JobsCompleted - previous.JobsCompleted;
        previous = after;
    }
    std::printf("PASS %s, CPU fallback disabled, 108/108 values, %llu completions\n",
                mode == Selection::Winrt ? "WinRT TryRegister VIP9000" :
                mode == Selection::CatalogOnly ? "WinML catalog VIP9000" :
                mode == Selection::CatalogPrefer ? "WinML catalog PREFER_NPU" :
                mode == Selection::PreferNpu ? "PREFER_NPU" :
                mode == Selection::Vip ? "VIP9000" : "already registered VIP9000",
                completions);
    return 0;
}
} // namespace

int wmain(int argc, wchar_t **argv) {
    uint64_t luid = 0;
    const uint64_t *target = nullptr;
    if (argc >= 5 && !std::wcscmp(argv[4],L"--luid")) {
        if (argc < 6 || !sunxi::ParseLuid(argv[5],luid) || !std::wcscmp(argv[3],L"--catalog-prefer")) {
            std::fputs("Expected an unsigned decimal or 0x LUID and an explicit selection mode\n",stderr);
            return 2;
        }
        target = &luid;
        for (int i = 4; i+2 < argc; ++i) argv[i] = argv[i+2];
        argc -= 2;
    }
    const bool mnist = argc == 6 && !std::wcscmp(argv[4],L"--mnist");
    const bool context = argc >= 5 && !std::wcscmp(argv[4],L"--context");
    if (argc < 3 || (context ? argc < 8 : argc > 5 && !mnist)) {
        std::puts("test_winml.exe --auto|ORT_DLL MODEL [--vip|--registered-only|--catalog-only|--catalog-prefer|--winrt] [--luid ID] [mobilenet_sample.npy | --mnist digits.dat | --dynamic | --context INPUT... --reference OUTPUT...]");
        std::puts("test_winml.exe --auto|ORT_DLL --catalog|--require-ready|--require-catalog");
        return 2;
    }
    Selection mode = Selection::PreferNpu;
    if (argc >= 4) {
        if (!std::wcscmp(argv[3], L"--vip")) mode = Selection::Vip;
        else if (!std::wcscmp(argv[3], L"--registered-only")) mode = Selection::Registered;
        else if (!std::wcscmp(argv[3],L"--catalog-only")) mode = Selection::CatalogOnly;
        else if (!std::wcscmp(argv[3],L"--winrt")) mode = Selection::Winrt;
        else if (!std::wcscmp(argv[3],L"--catalog-prefer")) mode = Selection::CatalogPrefer;
        else return 2;
    } else if (!std::wcscmp(argv[2],L"--require-ready")) {
        mode = Selection::Ready;
    } else if (!std::wcscmp(argv[2], L"--catalog")) {
        mode = Selection::Catalog;
    } else if (!std::wcscmp(argv[2], L"--require-catalog")) {
        mode = Selection::RequireCatalog;
    }
    try { return Run(argv[1], argv[2], mode, argc >= 5 && !context ? argv[argc-1] : nullptr, mnist,
                     context ? size_t(argc-5) : 0, context ? argv+5 : nullptr, target); }
#ifdef SUNXI_WINML_WINRT
    catch (const winrt::hresult_error &e) {
        std::fprintf(stderr,"Windows ML HRESULT=0x%08x %ls\n",unsigned(e.code()),e.message().c_str());
        return 5;
    }
#endif
    catch (const std::exception &e) {
        std::fprintf(stderr, "%s (Win32 %lu)\n", e.what(), GetLastError());
        return 1;
    }
}

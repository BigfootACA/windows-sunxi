/* SPDX-License-Identifier: GPL-2.0-or-later */
// Exercise real provider discovery and session binding using synthetic KMT
// and ORT callback tables. No mock device is registered with a live runtime.
#include <atomic>
#include <cassert>
#include <thread>
#include <string>
#include <vector>
#include "../winml_ep/ort_provider.cpp"
#include "../winml_ep/winml_provider.h"

struct _SUNXI_NPU_EP_HANDLE {};
struct OrtStatus {};
struct OrtKeyValuePairs { std::string key, value; };
struct OrtHardwareDevice { OrtHardwareDeviceType type; uint32_t vendor; OrtKeyValuePairs id; };
struct OrtEpDevice {
    const OrtHardwareDevice *hw;
    OrtKeyValuePairs metadata;
    const char *vendor = SUNXI_NPU_EP_VENDOR;
};
struct OrtEnv {};
struct OrtSessionOptions {};
static OrtStatus error;
static OrtApi runtime;
static OrtEpApi ep;
static OrtEpDevice registered = {};
static const OrtEpDevice *list[2];
static size_t num;
static bool ready;
static unsigned refs, resolutions, loads, unloads;
static std::atomic<unsigned> selected{0};
static uint64_t identity = 0xaabbccdd00000043ULL;

extern "C" int SunxiNpuEpOpen(SUNXI_NPU_EP_HANDLE *out)
{
    *out = new _SUNXI_NPU_EP_HANDLE{};
    ++refs;
    return 0;
}
extern "C" int SunxiNpuEpOpenByLuid(uint64_t id, SUNXI_NPU_EP_HANDLE *out)
{
    *out = nullptr;
    return identity == id ? SunxiNpuEpOpen(out) : -6;
}
extern "C" void SunxiNpuEpClose(SUNXI_NPU_EP_HANDLE h)
{
    if (h) --refs;
    delete h;
}
extern "C" int SunxiNpuEpQueryDeviceInfo(SUNXI_NPU_EP_HANDLE, SUNXI_NPU_EP_DEVICE_INFO *info)
{
    info->Capabilities = SUNXI_NPU_CAP_QCONV3;
    info->ChipId = 0x9000;
    info->ChipRev = 0x9202;
    info->CustomerId = 0x1000003b;
    info->AdapterLuidHigh = int32_t(identity >> 32);
    info->AdapterLuidLow = uint32_t(identity);
    return 0;
}
extern "C" int SunxiNpuEpRunWide(SUNXI_NPU_EP_HANDLE, const SUNXI_QCONV_WIDE *, uint8_t *, size_t, uint32_t *)
{ std::abort(); }
extern "C" int SunxiNpuEpRunNbgTensors(SUNXI_NPU_EP_HANDLE, const uint8_t *, size_t,
    const SUNXI_NBG_INPUT *, uint32_t, const SUNXI_NBG_OUTPUT *, uint32_t, uint32_t *)
{ std::abort(); }
namespace sunxi {
bool SupportsBank(SUNXI_NPU_EP_HANDLE, bool) { return false; }
int SubmitBank(SUNXI_NPU_EP_HANDLE, SUNXI_NPU_BANK *) { std::abort(); }
bool SupportsLargeBank(SUNXI_NPU_EP_HANDLE, bool) { return false; }
int SubmitLargeBank(SUNXI_NPU_EP_HANDLE, SUNXI_NPU_BANK_LARGE *) { std::abort(); }
bool SupportsTileBatch(SUNXI_NPU_EP_HANDLE) { return false; }
int SubmitTiles(SUNXI_NPU_EP_HANDLE, SUNXI_NPU_ESCAPE_BATCH &) { std::abort(); }
}

static bool Resolve(char (&path)[260])
{
    ++resolutions;
    std::strcpy(path, "/mock/driver/provider");
    return true;
}

static void Callbacks()
{
    runtime.CreateStatus = [](OrtErrorCode, const char *) noexcept { return &error; };
    runtime.ReleaseStatus = [](OrtStatus *) noexcept {};
    runtime.HardwareDevice_Type = [](const OrtHardwareDevice *d) { return d->type; };
    runtime.HardwareDevice_VendorId = [](const OrtHardwareDevice *d) { return d->vendor; };
    runtime.HardwareDevice_Metadata = [](const OrtHardwareDevice *d) { return &d->id; };
    runtime.CreateKeyValuePairs = [](OrtKeyValuePairs **p) { *p = new OrtKeyValuePairs{}; };
    runtime.ReleaseKeyValuePairs = [](OrtKeyValuePairs *p) noexcept { delete p; };
    runtime.AddKeyValuePair = [](OrtKeyValuePairs *p, const char *k, const char *v) { *p = {k,v}; };
    runtime.GetKeyValue = [](const OrtKeyValuePairs *p, const char *k) {
        return p->key == k ? p->value.c_str() : nullptr;
    };
    runtime.GetEpApi = []() noexcept -> const OrtEpApi * { return &ep; };
    ep.CreateEpDevice = [](OrtEpFactory *, const OrtHardwareDevice *hw, const OrtKeyValuePairs *md,
                           const OrtKeyValuePairs *, OrtEpDevice **out) noexcept -> OrtStatus * {
        registered = {hw,*md};
        *out = &registered;
        return nullptr;
    };
    runtime.EpDevice_EpMetadata = [](const OrtEpDevice *d) { return &d->metadata; };
    runtime.EpDevice_EpName = [](const OrtEpDevice *) { return SUNXI_NPU_EP_NAME; };
    runtime.EpDevice_EpVendor = [](const OrtEpDevice *d) { return d->vendor; };
    runtime.EpDevice_Device = [](const OrtEpDevice *d) { return d->hw; };
    runtime.GetEpDevices = [](const OrtEnv *, const OrtEpDevice *const **out, size_t *n) noexcept -> OrtStatus * {
        *out = list;
        *n = num;
        return nullptr;
    };
    runtime.RegisterExecutionProviderLibrary = [](OrtEnv *, const char *name, const char *lib) noexcept -> OrtStatus * {
        assert(!num && !strcmp(name, SUNXI_NPU_EP_NAME) && !strcmp(lib, "/mock/driver/provider"));
        ++loads;
        if (ready) list[num++] = &registered;
        return nullptr;
    };
    runtime.UnregisterExecutionProviderLibrary = [](OrtEnv *, const char *) noexcept -> OrtStatus * {
        num = 0;
        ++unloads;
        return nullptr;
    };
    runtime.SessionOptionsAppendExecutionProvider_V2 = [](OrtSessionOptions *, OrtEnv *,
        const OrtEpDevice *const *devices, size_t n, const char *const *, const char *const *,
        size_t count) noexcept -> OrtStatus * {
        assert(n == 1 && *devices == &registered && !count);
        ++selected;
        return nullptr;
    };
}

int main()
{
    Callbacks();
    Factory factory = {};
    factory.api = &runtime;
    const auto npu = OrtHardwareDeviceType_NPU;
    OrtHardwareDevice cpu{OrtHardwareDeviceType_CPU,0,{"LUID",std::to_string(identity)}};
    OrtHardwareDevice a{npu,0x58444152u,{}}, b{npu,0x1f3au,{}}, wrong{npu,54321,{}};
    OrtHardwareDevice stale{npu,0,{"LUID","123456"}}, known{npu,0,{"LUID","0xAAbbCCDD00000043"}};
    auto discover = [&](std::initializer_list<const OrtHardwareDevice *> inputs) {
        size_t count = 0;
        OrtEpDevice *out = nullptr;
        assert(!Devices(&factory, inputs.begin(), inputs.size(), &out, 1, &count) && !refs);
        assert(count == size_t(out != nullptr));
        return out ? out->hw : nullptr;
    };
    assert(!discover({&wrong,&cpu,&stale}));
    assert(!discover({&a,&b}));
    assert(!discover({&known,&known}));
    assert(discover({&a,&b,&known,&cpu}) == &known);
    assert(discover({&known,&b,&a}) == &known);
    assert(discover({&wrong,&a,&stale}) == &a);
    assert(!sunxi::SameLuid("18446744073709551616", 0));
    assert(!sunxi::SameLuid("0x", 0) && !sunxi::SameLuid("1L",1));
    assert(sunxi::SameLuid("18446744073709551615", UINT64_MAX));

    const auto *md = &registered.metadata;
    OrtEp *provider = nullptr;
    assert(!CreateProvider(&factory, &registered.hw, &md, 1, nullptr, nullptr, &provider));
    assert(provider && refs == 1);
    delete static_cast<Provider *>(provider);
    ++identity;
    assert(CreateProvider(&factory, &registered.hw, &md, 1, nullptr, nullptr, &provider));
    assert(!provider && !refs);
    assert(CreateProvider(&factory, &registered.hw, nullptr, 1, nullptr, nullptr, &provider));
    assert(!provider && !refs);
    --identity;

    OrtEnv env;
    OrtSessionOptions opts;
    assert(sunxi::SelectVip(&runtime, &env, &opts, nullptr));
    assert(!loads && !resolutions);
    assert(sunxi::SelectVip(&runtime, &env, &opts, Resolve));
    assert(unloads == 1 && loads == 1 && !num);
    ready = true;
    std::vector<std::thread> callers;
    for (unsigned i = 0; i < 16; ++i) callers.emplace_back([&] {
        OrtSessionOptions local;
        assert(!sunxi::SelectVip(&runtime, &env, &local, Resolve));
    });
    for (auto &t : callers) t.join();
    assert(selected == 16 && loads == 2 && resolutions == 2 && unloads == 1);
    assert(!sunxi::SelectVip(&runtime, &env, &opts, nullptr));
    registered.vendor = "Other";
    assert(sunxi::SelectVip(&runtime, &env, &opts, Resolve));
    registered.vendor = SUNXI_NPU_EP_VENDOR;
    list[num++] = &registered;
    assert(sunxi::SelectVip(&runtime, &env, &opts, Resolve));
    uint64_t savedId = 0;
    assert(sunxi::ParseLuid(registered.metadata.value.c_str(), savedId));
    assert(sunxi::SelectVip(&runtime, &env, &opts, Resolve, &savedId));
    --num;
    ++identity;
    assert(sunxi::SelectVip(&runtime, &env, &opts, Resolve, &identity));
    OrtEpDevice second = registered;
    second.metadata.value = std::to_string(identity);
    list[num++] = &second;
    const OrtEpDevice *target = nullptr;
    assert(!sunxi::RegisteredVip(&runtime,&env,&target,&identity) && target == &second);
    assert(!sunxi::RegisteredVip(&runtime,&env,&target,&savedId) && target == &registered);
    assert(selected == 17 && loads == 2 && resolutions == 2 && unloads == 1);
    puts("PASS EP adapter selection, hot replacement, passive lookup, rollback and 16 callers");
}

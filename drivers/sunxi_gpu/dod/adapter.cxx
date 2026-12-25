/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "adapter_internal.hxx"
#include "../gpu/wddm_render_ddi.hxx"
#include "../gpu/gpu_power_client.hxx"
#include "../gpu/gpu_fw_boot.hxx"
#include "../gpu/gpu_thermal.hxx"

/* Globals (declared extern in adapter.hxx): not in the anonymous namespace. */
PDRIVER_OBJECT g_SunxiDriverObject = nullptr;
WCHAR g_SunxiServiceRegPath[260] = {};

namespace {

ULONG g_ServiceFeatureMask = 0xFFFFFFFFu;
ULONG g_ModesetSelfTest = 0u;
ULONG g_GpuLeaseSelfTest = 0u;
ULONG g_GpuFwBootSelfTest = 0u;
bool g_RenderDriverMode = false;
WCHAR g_ServiceRegPathBuf[260] = {};

/* DEVPKEY_Device_FriendlyName = {a45c254e-df1c-4efd-8020-67d146a850e0}, 14 */
const DEVPROPKEY kDevPkeyFriendlyName = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
    14u
};

bool ReadRegSzFromKey(HANDLE hKey, PCWSTR valueName, WCHAR *outBuf, ULONG outCap)
{
    if (!hKey || !valueName || !outBuf || outCap == 0u) return false;
    UNICODE_STRING vn;
    RtlInitUnicodeString(&vn, valueName);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 256u * sizeof(WCHAR)] = {};
    ULONG resLen = 0u;
    NTSTATUS s = ZwQueryValueKey(hKey, &vn, KeyValuePartialInformation, buf, sizeof(buf), &resLen);
    if (!NT_SUCCESS(s)) return false;
    auto info = reinterpret_cast<const KEY_VALUE_PARTIAL_INFORMATION *>(buf);
    if ((info->Type != REG_SZ && info->Type != REG_EXPAND_SZ) || info->DataLength < sizeof(WCHAR)) {
        return false;
    }
    ULONG chars = info->DataLength / sizeof(WCHAR);
    if (chars >= outCap) chars = outCap - 1u;
    RtlCopyMemory(outBuf, info->Data, chars * sizeof(WCHAR));
    outBuf[chars] = L'\0';
    return outBuf[0] != L'\0';
}

bool ReadServiceParamString(PCWSTR valueName, WCHAR *outBuf, ULONG outCap)
{
    if (g_ServiceRegPathBuf[0] == L'\0' || !valueName || !outBuf || outCap == 0u) return false;
    UNICODE_STRING svcPath;
    RtlInitUnicodeString(&svcPath, g_ServiceRegPathBuf);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &svcPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hSvc = nullptr;
    if (!NT_SUCCESS(ZwOpenKey(&hSvc, KEY_READ, &oa))) return false;

    bool found = false;
    UNICODE_STRING paramName;
    RtlInitUnicodeString(&paramName, L"Parameters");
    OBJECT_ATTRIBUTES poa;
    InitializeObjectAttributes(&poa, &paramName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, hSvc, nullptr);
    HANDLE hParams = nullptr;
    if (NT_SUCCESS(ZwOpenKey(&hParams, KEY_READ, &poa))) {
        found = ReadRegSzFromKey(hParams, valueName, outBuf, outCap);
        ZwClose(hParams);
    }
    if (!found) {
        found = ReadRegSzFromKey(hSvc, valueName, outBuf, outCap);
    }
    ZwClose(hSvc);
    return found;
}

VOID SetRegSz(HANDLE hKey, PCWSTR name, PCWSTR val)
{
    if (!hKey || !name || !val) return;
    UNICODE_STRING vn;
    RtlInitUnicodeString(&vn, name);
    ULONG len = 0u;
    while (val[len] != L'\0' && len < 127u) ++len;
    (void)ZwSetValueKey(hKey, &vn, 0u, REG_SZ, const_cast<WCHAR *>(val), (len + 1u) * sizeof(WCHAR));
}

VOID UpdateAdapterIdentity(Adapter *a)
{
    if (!a) return;
    a->AdapterName[0] = L'\0';
    a->ChipType[0] = L'\0';

    /*
     * Resolve adapter display name strictly from INF-configured Parameters registry values:
     *   - GPU mode: Parameters\GpuAdapterName_<B.V.N.C> -> fallback Parameters\GpuAdapterName
     *   - DOD mode: Parameters\DodAdapterName
     * No marketing/product names are hardcoded in driver binaries.
     */
    bool resolved = false;
    if (SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_GPU_CORE) && a->Gpu.Ready) {
        if (a->Gpu.Profile.name[0] != '\0') {
            WCHAR keyName[96] = {};
            const WCHAR pfx[] = L"GpuAdapterName_";
            ULONG p = 0u;
            while (pfx[p] != L'\0' && p < 32u) { keyName[p] = pfx[p]; ++p; }
            for (ULONG i = 0u; a->Gpu.Profile.name[i] != '\0' && p + 1u < ARRAYSIZE(keyName); ++i) {
                keyName[p++] = static_cast<WCHAR>(static_cast<UCHAR>(a->Gpu.Profile.name[i]));
            }
            keyName[p] = L'\0';
            resolved = ReadServiceParamString(keyName, a->AdapterName, ARRAYSIZE(a->AdapterName));
        }
        if (!resolved) {
            resolved = ReadServiceParamString(L"GpuAdapterName", a->AdapterName, ARRAYSIZE(a->AdapterName));
        }
    } else {
        resolved = ReadServiceParamString(L"DodAdapterName", a->AdapterName, ARRAYSIZE(a->AdapterName));
    }

    if (resolved && a->Pdo && a->AdapterName[0] != L'\0') {
        ULONG len = 0u;
        while (len < ARRAYSIZE(a->AdapterName) && a->AdapterName[len] != L'\0') ++len;
        (void)IoSetDevicePropertyData(
            a->Pdo,
            &kDevPkeyFriendlyName,
            LOCALE_NEUTRAL,
            0u,
            DEVPROP_TYPE_STRING,
            (len + 1u) * sizeof(WCHAR),
            a->AdapterName);

        HANDLE hDrv = nullptr;
        if (NT_SUCCESS(IoOpenDeviceRegistryKey(a->Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &hDrv))) {
            SetRegSz(hDrv, L"DriverDesc", a->AdapterName);
            SetRegSz(hDrv, L"HardwareInformation.AdapterString", a->AdapterName);
            ZwClose(hDrv);
        }
    }
}

ULONG ReadDwordFromKey(HANDLE hKey, PCWSTR valueName, ULONG defaultVal)
{
    UNICODE_STRING vn;
    RtlInitUnicodeString(&vn, valueName);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)] = {};
    ULONG resLen = 0u;
    NTSTATUS s = ZwQueryValueKey(hKey, &vn, KeyValuePartialInformation, buf, sizeof(buf), &resLen);
    if (NT_SUCCESS(s)) {
        auto info = reinterpret_cast<const KEY_VALUE_PARTIAL_INFORMATION *>(buf);
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            ULONG val = defaultVal;
            RtlCopyMemory(&val, info->Data, sizeof(ULONG));
            return val;
        }
    }
    return defaultVal;
}

ULONG ReadServiceDword(PUNICODE_STRING regPath, PCWSTR valueName, ULONG defaultVal)
{
    if (!regPath || !regPath->Buffer || !regPath->Length) return defaultVal;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, regPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hSvc = nullptr;
    if (!NT_SUCCESS(ZwOpenKey(&hSvc, KEY_READ, &oa))) return defaultVal;

    ULONG val = ReadDwordFromKey(hSvc, valueName, defaultVal);

    UNICODE_STRING paramName;
    RtlInitUnicodeString(&paramName, L"Parameters");
    OBJECT_ATTRIBUTES poa;
    InitializeObjectAttributes(&poa, &paramName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, hSvc, nullptr);
    HANDLE hParams = nullptr;
    if (NT_SUCCESS(ZwOpenKey(&hParams, KEY_READ, &poa))) {
        val = ReadDwordFromKey(hParams, valueName, val);
        ZwClose(hParams);
    }
    ZwClose(hSvc);
    return val;
}

/*
 * Read Parameters\<valueName> and delete it, flushed to disk before this
 * boot goes on: a one-shot setting. If the boot it selects never reaches
 * a desktop, the next boot is an ordinary one again.
 */
ULONG TakeServiceParamDword(PUNICODE_STRING regPath, PCWSTR valueName, ULONG defaultVal)
{
    if (!regPath || !regPath->Buffer || !regPath->Length) return defaultVal;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, regPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hSvc = nullptr;
    if (!NT_SUCCESS(ZwOpenKey(&hSvc, KEY_READ, &oa))) return defaultVal;
    UNICODE_STRING paramName;
    RtlInitUnicodeString(&paramName, L"Parameters");
    OBJECT_ATTRIBUTES poa;
    InitializeObjectAttributes(&poa, &paramName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, hSvc, nullptr);
    HANDLE hParams = nullptr;
    ULONG val = defaultVal;
    if (NT_SUCCESS(ZwOpenKey(&hParams, KEY_READ | KEY_SET_VALUE, &poa))) {
        val = ReadDwordFromKey(hParams, valueName, defaultVal);
        if (val != defaultVal) {
            UNICODE_STRING vn;
            RtlInitUnicodeString(&vn, valueName);
            ZwDeleteValueKey(hParams, &vn);
            ZwFlushKey(hParams);
        }
        ZwClose(hParams);
    }
    ZwClose(hSvc);
    return val;
}

ULONG ReadServiceFeatureMask(PUNICODE_STRING regPath)
{
    if (!regPath || !regPath->Buffer || !regPath->Length) return 0xFFFFFFFFu;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, regPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hSvc = nullptr;
    if (!NT_SUCCESS(ZwOpenKey(&hSvc, KEY_READ, &oa))) return 0xFFFFFFFFu;

    ULONG mask = ReadDwordFromKey(hSvc, L"FeatureMask", 0xFFFFFFFFu);

    UNICODE_STRING paramName;
    RtlInitUnicodeString(&paramName, L"Parameters");
    OBJECT_ATTRIBUTES poa;
    InitializeObjectAttributes(&poa, &paramName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, hSvc, nullptr);
    HANDLE hParams = nullptr;
    if (NT_SUCCESS(ZwOpenKey(&hParams, KEY_READ, &poa))) {
        mask &= ReadDwordFromKey(hParams, L"FeatureMask", 0xFFFFFFFFu);
        ZwClose(hParams);
    }
    ZwClose(hSvc);
    return mask;
}

ULONG ReadDeviceFeatureMask(PDEVICE_OBJECT pdo)
{
    HANDLE hKey = nullptr;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &hKey))) {
        return 0xFFFFFFFFu;
    }
    ULONG mask = ReadDwordFromKey(hKey, L"FeatureMask", 0xFFFFFFFFu);
    ZwClose(hKey);
    return mask;
}

} // namespace

void MaybeRunModesetSelfTest(Adapter *a)
{
    if (!a || g_ModesetSelfTest == 0u ||
        !SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET) ||
        !a->Pipe.MappedAll || a->OutputCount == 0u) {
        return;
    }
    const OutputSlot &out0 = a->Outputs[0];
    if (out0.ModeCount <= 1u) {
        return;
    }
    if (InterlockedCompareExchange(&a->ModesetSelfTestDone, 1, 0) != 0) {
        return;
    }

    const DOD_TIMING *candidate = nullptr;
    /* Prefer 1280x720@60 for clean 1080p60 -> 720p60 -> 1080p60 verification. */
    for (ULONG i = 0; i < out0.ModeCount; ++i) {
        if (out0.Modes[i].width == 1280u && out0.Modes[i].height == 720u &&
            !DodTimingEqual(&out0.Modes[i], &a->GopTiming)) {
            candidate = &out0.Modes[i];
            break;
        }
    }
    if (!candidate) {
        for (ULONG i = 0; i < out0.ModeCount; ++i) {
            if (!DodTimingEqual(&out0.Modes[i], &a->GopTiming)) {
                candidate = &out0.Modes[i];
                break;
            }
        }
    }
    if (!candidate) {
        TraceLoggingWrite(SunxiTrace, "DodModesetTest",
            TraceLoggingString("NoCandidate", "Phase"),
            TraceLoggingUInt32(out0.ModeCount, "ModeCount"),
            TraceLoggingNTStatus(STATUS_NOT_FOUND, "Status"));
        return;
    }

    SUNXI_FB_ALLOC testFb = {};
    const ULONG testPitch = candidate->width * 4u;
    NTSTATUS s = PipelineAllocFb(candidate->width, candidate->height, testPitch, &testFb);
    if (!NT_SUCCESS(s)) {
        TraceLoggingWrite(SunxiTrace, "DodModesetTest",
            TraceLoggingString("AllocFb", "Phase"),
            TraceLoggingUInt32(candidate->width, "Width"),
            TraceLoggingUInt32(candidate->height, "Height"),
            TraceLoggingNTStatus(s, "Status"));
        return;
    }

    ULONG pllSwitch = 0u;
    NTSTATUS swStatus = ApplyOutputMode(a, 0u, 0u, *candidate,
                                        static_cast<ULONGLONG>(testFb.Phys.QuadPart),
                                        testPitch, &pllSwitch);
    TraceLoggingWrite(SunxiTrace, "DodModesetTest",
        TraceLoggingString("Switch", "Phase"),
        TraceLoggingUInt32(candidate->width, "Width"),
        TraceLoggingUInt32(candidate->height, "Height"),
        TraceLoggingUInt32(candidate->hz / 1000u, "PixelClkKhz"),
        TraceLoggingHexUInt32(pllSwitch, "PllReg"),
        TraceLoggingNTStatus(swStatus, "Status"));

    ULONG pllRestore = 0u;
    NTSTATUS rbStatus = ApplyOutputMode(a, 0u, 0u, a->GopTiming,
                                        a->Firmware.Base, a->Firmware.Pitch, &pllRestore);
    TraceLoggingWrite(SunxiTrace, "DodModesetTest",
        TraceLoggingString("Restore", "Phase"),
        TraceLoggingUInt32(a->GopTiming.width, "Width"),
        TraceLoggingUInt32(a->GopTiming.height, "Height"),
        TraceLoggingUInt32(a->GopTiming.hz / 1000u, "PixelClkKhz"),
        TraceLoggingHexUInt32(pllRestore, "PllReg"),
        TraceLoggingNTStatus(rbStatus, "Status"));

    PipelineFreeFb(&testFb);
}

static NTSTATUS Add(PDEVICE_OBJECT pdo, PVOID *context)
{
    *context = nullptr;
    auto a = static_cast<Adapter *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(Adapter), 'DoDS'));
    if (!a) return STATUS_INSUFFICIENT_RESOURCES;
    a->Pdo = pdo;
    a->RenderDriverMode = g_RenderDriverMode;
    a->HdmiTargetId = D3DDDI_ID_UNINITIALIZED;
    a->DpTargetId = D3DDDI_ID_UNINITIALIZED;
    a->DsiTargetId = D3DDDI_ID_UNINITIALIZED;
    for (ULONG s = 0u; s < ARRAYSIZE(a->Sources); ++s) {
        De352AwonderInitDefault(&a->Sources[s].Awonder);
    }
    KeInitializeMutex(&a->Lifecycle, 0);
    ExInitializeRundownProtection(&a->Access);
    SunxiHdmiAudioProviderInit(&a->HdmiAudio, a);
    *context = a;
    return STATUS_SUCCESS;
}

static NTSTATUS Start(PVOID context, DXGK_START_INFO *, DXGKRNL_INTERFACE *dxg, ULONG *views, ULONG *children)
{
    auto a = static_cast<Adapter *>(context);
    bool publishHdmiAudio = false;
    {
    LifecycleGuard guard(a);
    *views = *children = 0;
    if (a->Started) return STATUS_INVALID_DEVICE_STATE;

    DOD_HANDOFF f = {};
    DXGK_DISPLAY_INFORMATION post = {};
    NTSTATUS s = DodReadHandoff(a->Pdo, &f);
    if (!NT_SUCCESS(s)) {
        TraceLoggingWrite(SunxiTrace, "DodStart",
            TraceLoggingString("ReadHandoff", "Step"),
            TraceLoggingNTStatus(s, "Status"));
        return s;
    }

    post.TargetId = D3DDDI_ID_UNINITIALIZED;
    s = dxg->DxgkCbAcquirePostDisplayOwnership(dxg->DeviceHandle, &post);
    if (!NT_SUCCESS(s)) {
        TraceLoggingWrite(SunxiTrace, "DodStart",
            TraceLoggingString("AcquirePost", "Step"),
            TraceLoggingNTStatus(s, "Status"),
            TraceLoggingHexUInt64(f.Base, "FwBase"),
            TraceLoggingHexUInt64(f.Bytes, "FwBytes"),
            TraceLoggingUInt32(f.Width, "FwWidth"),
            TraceLoggingUInt32(f.Height, "FwHeight"),
            TraceLoggingUInt32(f.Pitch, "FwPitch"));
        return s;
    }

    DOD_LAYOUT expected = { f.Width, f.Height, f.Pitch };
    DOD_LAYOUT actual = { post.Width, post.Height, post.Pitch };
    // A render-to-render restart can return success with no POST surface.
    // The same adapter owns the GOP reservation and has a modeset grant.
    // Accept only an untouched record, then run the normal range checks.
    a->RegistryFeatureMask = g_ServiceFeatureMask & ReadDeviceFeatureMask(a->Pdo);
    a->FeatureMask = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_BUILD_FEATURE_MASK,
        f.FirmwareMask,
        f.AcpiFeatureMask,
        a->RegistryFeatureMask);
    const bool useGop = DodCanUseGop(
        a->RenderDriverMode && f.GpuGrant &&
            SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_GPU_CORE),
        f.ModeGrant && SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET),
        static_cast<ULONGLONG>(post.PhysicAddress.QuadPart), actual,
        static_cast<ULONG>(post.ColorFormat), post.TargetId, post.AcpiId) != 0;
    if (useGop) {
        post.PhysicAddress.QuadPart = static_cast<LONGLONG>(f.Base);
        post.Width = f.Width;
        post.Height = f.Height;
        post.Pitch = f.Pitch;
        post.ColorFormat = D3DDDIFMT_X8R8G8B8;
        actual = expected;
    }
    bool xrgb = post.ColorFormat == D3DDDIFMT_X8R8G8B8 || post.ColorFormat == D3DDDIFMT_A8R8G8B8;
    if ((post.TargetId != 0 && post.TargetId != D3DDDI_ID_UNINITIALIZED) ||
        !DodPostMatches(f.Base, static_cast<ULONGLONG>(post.PhysicAddress.QuadPart), f.Bytes, expected, actual, xrgb)) {
        TraceLoggingWrite(SunxiTrace, "DodStart",
            TraceLoggingString("PostMatch", "Step"),
            TraceLoggingNTStatus(STATUS_DEVICE_CONFIGURATION_ERROR, "Status"),
            TraceLoggingHexUInt64(f.Base, "FwBase"),
            TraceLoggingHexUInt64(f.Bytes, "FwBytes"),
            TraceLoggingUInt32(f.Width, "FwWidth"),
            TraceLoggingUInt32(f.Height, "FwHeight"),
            TraceLoggingUInt32(f.Pitch, "FwPitch"),
            TraceLoggingHexUInt64(static_cast<ULONGLONG>(post.PhysicAddress.QuadPart), "PostBase"),
            TraceLoggingUInt32(post.Width, "PostWidth"),
            TraceLoggingUInt32(post.Height, "PostHeight"),
            TraceLoggingUInt32(post.Pitch, "PostPitch"),
            TraceLoggingUInt32(static_cast<ULONG>(post.ColorFormat), "PostFormat"),
            TraceLoggingHexUInt32(post.TargetId, "PostTargetId"),
            TraceLoggingHexUInt32(post.AcpiId, "PostAcpiId"));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    SIZE_T length = 0;
    if (DodSurfaceSize(actual, &length) != DodOk) return STATUS_INTEGER_OVERFLOW;
    auto pixels = static_cast<BYTE *>(MmMapIoSpaceEx(post.PhysicAddress, length, PAGE_READWRITE | PAGE_WRITECOMBINE));
    if (!pixels) {
        TraceLoggingWrite(SunxiTrace, "DodStart",
            TraceLoggingString("MapFb", "Step"),
            TraceLoggingNTStatus(STATUS_INSUFFICIENT_RESOURCES, "Status"),
            TraceLoggingHexUInt64(static_cast<ULONGLONG>(post.PhysicAddress.QuadPart), "PostBase"),
            TraceLoggingHexUInt64(static_cast<ULONGLONG>(length), "Length"));
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (a->RundownComplete) {
        ExReInitializeRundownProtection(&a->Access);
        a->RundownComplete = false;
    }

    post.TargetId = 0;
    a->Dxg = *dxg;
    a->Firmware = f;
    a->GopPost = post;
    a->Post = post;
    a->GopPixels = pixels;
    a->GopBytes = length;

    RtlZeroMemory(a->Sources, sizeof(a->Sources));
    a->Sources[0].Layout = actual;
    a->Sources[0].Pixels = pixels;
    a->Sources[0].Bytes = length;
    a->Sources[0].ActivePhys = f.Base;
    a->Sources[0].UsingGopFb = true;

    a->AdapterD0 = 1;
    InterlockedExchange(&a->ModesetSelfTestDone, 0);

    if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_GOP_SCANOUT)) {
        MmUnmapIoSpace(pixels, length);
        a->GopPixels = nullptr;
        a->GopBytes = 0;
        a->Sources[0].Pixels = nullptr;
        TraceLoggingWrite(SunxiTrace, "DodStart",
            TraceLoggingString("FeatureMask", "Step"),
            TraceLoggingHexUInt32(a->FeatureMask, "FeatureMask"),
            TraceLoggingNTStatus(STATUS_DEVICE_CONFIGURATION_ERROR, "Status"));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    C_ASSERT(sizeof(DOD_TIMING) == sizeof(f.Timing));
    RtlCopyMemory(&a->GopTiming, f.Timing, sizeof(f.Timing));

    ProbeStageB(a);
    UpdateAdapterIdentity(a);
    SunxiHdmiAudioProviderInit(&a->HdmiAudio, a);
    SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);
    publishHdmiAudio = (a->Pipe.MappedHdmi && a->HdmiTargetId < a->OutputCount);
    a->HpdActive = SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_DDC_HPD) && (a->Hotplug != nullptr);
    a->HpdResumePending = false;

    /* Run immediately if EDID modes are already available; otherwise RefreshOutputModes triggers it once EDID arrives. */
    MaybeRunModesetSelfTest(a);

    if (g_GpuLeaseSelfTest != 0u) {
        SunxiGpuRunPowerLeaseSelfTest(&a->Gpu);
    }

    if (g_GpuFwBootSelfTest != 0u) {
        DXGK_DEVICE_INFO devInfo = {};
        PCM_RESOURCE_LIST resList = nullptr;
        if (NT_SUCCESS(a->Dxg.DxgkCbGetDeviceInformation(a->Dxg.DeviceHandle, &devInfo))) {
            resList = devInfo.TranslatedResourceList;
        }
        SunxiGpuRunFwBootSelfTest(&a->Gpu, resList);
    }

    if (a->RenderDriverMode) {
        SunxiGpuWddmStartAdapter(a);
    }

    InterlockedExchange(&a->Started, 1);
    *views = a->SourceCount;
    *children = a->OutputCount;

    TraceLoggingWrite(SunxiTrace, "DodStart",
        TraceLoggingString("Ready", "Step"),
        TraceLoggingBoolean(useGop, "EmptyPostGop"),
        TraceLoggingNTStatus(STATUS_SUCCESS, "Status"),
        TraceLoggingHexUInt32(SUNXI_GPU_BUILD_FEATURE_MASK, "BuildMask"),
        TraceLoggingHexUInt32(f.FirmwareMask, "FwMask"),
        TraceLoggingHexUInt32(f.AcpiFeatureMask, "AcpiMask"),
        TraceLoggingHexUInt32(a->RegistryFeatureMask, "RegMask"),
        TraceLoggingHexUInt32(a->FeatureMask, "FeatureMask"),
        TraceLoggingHexUInt64(f.Base, "FwBase"),
        TraceLoggingHexUInt64(f.Bytes, "FwBytes"),
        TraceLoggingUInt32(actual.width, "Width"),
        TraceLoggingUInt32(actual.height, "Height"),
        TraceLoggingUInt32(actual.pitch, "Pitch"),
        TraceLoggingUInt32(static_cast<ULONG>(post.ColorFormat), "PostFormat"),
        TraceLoggingHexUInt32(post.AcpiId, "PostAcpiId"),
        TraceLoggingUInt32(f.ReferenceClockHz, "RefClkHz"),
        TraceLoggingBoolean(SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_DDC_HPD), "DdcGrant"),
        TraceLoggingBoolean(SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET), "ModeGrant"),
        TraceLoggingBoolean(SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DP), "DpGrant"),
        TraceLoggingBoolean(SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DSI), "DsiGrant"),
        TraceLoggingBoolean(SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR), "HwCursorGrant"),
        TraceLoggingBoolean(SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES), "HwPlanesGrant"),
        TraceLoggingBoolean(a->HpdActive, "HpdActive"),
        TraceLoggingBoolean(a->WindowsValidated, "WindowsValidated"),
        TraceLoggingUInt32(a->OutputCount, "OutputCount"),
        TraceLoggingUInt32(a->SourceCount, "SourceCount"),
        TraceLoggingUInt32(a->Outputs[0].ModeCount, "ModeCount"));
    }
    if (publishHdmiAudio) {
        SunxiHdmiAudioProviderPublish(&a->HdmiAudio, a->Pdo);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Finish(PVOID context, bool release, DXGK_DISPLAY_INFORMATION *info)
{
    auto a = static_cast<Adapter *>(context);
    bool unpublishHdmiAudio = false;
    NTSTATUS result = release ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
    {
    LifecycleGuard guard(a);
    if (InterlockedExchange(&a->Started, 0)) {
        const SourceSlot &src0 = a->Sources[0];
        const bool monitor0On = (a->OutputCount > 0u) && a->Outputs[0].DpmsOn;
        const bool visibleMapping = src0.Pixels && a->AdapterD0 && monitor0On && !a->RundownComplete;
        if (!a->RundownComplete) ExWaitForRundownProtectionRelease(&a->Access);
        a->HpdResumePending = false;

        bool canReturnPost = release && visibleMapping;
        if (canReturnPost) {
            if (!src0.UsingGopFb && a->Pipe.MappedAll && a->GopPixels) {
                RtlZeroMemory(a->GopPixels, a->GopBytes);
                KeMemoryBarrier();
                // The render driver flips away from the GOP allocation even
                // while the HDMI mode is unchanged. Restore just the primary
                // plane in that case. Preserve the running timing and PHY.
                const OutputSlot &out = a->Outputs[0];
                const bool restorePlane = a->RenderDriverMode && out.IsGopOutput &&
                    out.Kind == DodOutputHdmi && out.BoundSource == 0u &&
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET) &&
                    DodTimingEqual(&out.CurrentTiming, &a->GopTiming);
                NTSTATUS rb = restorePlane ?
                    De352ComposeSourcePlanes(a->Pipe.De, 0u, a->Firmware.Width, a->Firmware.Height,
                                             a->Firmware.Base, a->Firmware.Pitch, nullptr, 0u, nullptr) :
                    ApplyOutputMode(a, 0u, 0u, a->GopTiming,
                                    a->Firmware.Base, a->Firmware.Pitch, nullptr);
                TraceLoggingWrite(SunxiTrace, "DodRestorePost",
                    TraceLoggingBoolean(restorePlane, "PlaneOnly"),
                    TraceLoggingNTStatus(rb, "Status"));
                if (NT_SUCCESS(rb)) {
                    *info = a->GopPost;
                } else {
                    canReturnPost = false;
                }
            } else if (src0.UsingGopFb && a->GopPixels) {
                for (ULONG y = 0; y < src0.Layout.height; ++y) {
                    RtlZeroMemory(a->GopPixels + static_cast<SIZE_T>(y) * src0.Layout.pitch,
                                  static_cast<SIZE_T>(src0.Layout.width) * 4u);
                }
                KeMemoryBarrier();
                *info = a->GopPost;
            } else {
                canReturnPost = false;
            }
        }

        /* Turn off secondary mixer/outputs cleanly if active. */
        if (a->Pipe.MappedAll) {
            for (ULONG i = 1u; i < a->OutputCount; ++i) {
                if (a->Outputs[i].DpmsOn) (void)SetOutputDpms(a, i, false);
            }
            if (a->SourceCount > 1u && a->Pipe.De) {
                PipelineDisableDeMixer(a->Pipe.De, 1u);
            }
        }

        if (a->RenderDriverMode) {
            SunxiGpuWddmStopAdapter(a);
        }

        SunxiHdmiAudioProviderDetach(&a->HdmiAudio);
        StopStageB(a);
        for (ULONG s = 0; s < DOD_MAX_SOURCES; ++s) {
            De352CursorDestroy(&a->Sources[s].Cursor);
            a->Sources[s].OverlayCount = 0u;
            RtlZeroMemory(a->Sources[s].Overlays, sizeof(a->Sources[s].Overlays));
            PipelineFreeFb(&a->Sources[s].AllocFb);
            a->Sources[s].Pixels = nullptr;
            a->Sources[s].Bytes = 0;
            a->Sources[s].ActivePhys = 0;
            a->Sources[s].ActiveTfbc16x4 = false;
            a->Sources[s].ActiveTfbcRgba = false;
            a->Sources[s].UsingGopFb = (s == 0u);
            InterlockedExchange(&a->Sources[s].Committed, 0);
            InterlockedExchange(&a->Sources[s].Visible, 0);
            InterlockedExchange(&a->Sources[s].CursorLogged, 0);
        }
        if (a->GopPixels) {
            MmUnmapIoSpace(a->GopPixels, a->GopBytes);
            a->GopPixels = nullptr;
            a->GopBytes = 0;
        }
        a->RundownComplete = true;

        NTSTATUS s = (release && !canReturnPost) ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
        TraceLoggingWrite(SunxiTrace, "DodStop",
            TraceLoggingBoolean(release, "ReleasePost"),
            TraceLoggingBoolean(visibleMapping, "VisibleMapping"),
            TraceLoggingNTStatus(s, "Status"));
        unpublishHdmiAudio = true;
        result = s;
    }
    }
    if (unpublishHdmiAudio) {
        SunxiHdmiAudioProviderUnpublish(&a->HdmiAudio);
    }
    return result;
}

static NTSTATUS Stop(PVOID context) { return Finish(context, false, nullptr); }

static NTSTATUS ReleasePost(PVOID context, D3DDDI_VIDEO_PRESENT_TARGET_ID target, DXGK_DISPLAY_INFORMATION *info)
{
    auto a = static_cast<Adapter *>(context);
    RtlZeroMemory(info, sizeof(*info));
    if (!a->Started || (target != 0 && target != D3DDDI_ID_UNINITIALIZED)) return STATUS_DEVICE_NOT_READY;
    return Finish(context, true, info);
}

static NTSTATUS Remove(PVOID context)
{
    auto a = static_cast<Adapter *>(context);
    Stop(context);
    SunxiHdmiAudioProviderDestroy(&a->HdmiAudio);
    ExFreePool(context);
    return STATUS_SUCCESS;
}

static NTSTATUS Power(PVOID context, ULONG uid, DEVICE_POWER_STATE state, POWER_ACTION)
{
    auto a = static_cast<Adapter *>(context);
    bool publishHdmiAudio = false;
    bool notifyHdmiAudio = false;
    {
    LifecycleGuard guard(a);
    if ((uid >= a->OutputCount && uid != DISPLAY_ADAPTER_HW_ID) ||
        state < PowerDeviceD0 || state > PowerDeviceD3) {
        return STATUS_INVALID_PARAMETER;
    }

    if (uid != DISPLAY_ADAPTER_HW_ID) {
        OutputSlot &out = a->Outputs[uid];
        const bool on = (state == PowerDeviceD0);
        const bool prev = out.DpmsOn;
        out.DpmsOn = on;
        if (a->Started && a->AdapterD0 && (prev != on)) {
            (void)SetOutputDpms(a, uid, on);
        }
        TraceLoggingWrite(SunxiTrace, "DodPower",
            TraceLoggingUInt32(uid, "Uid"),
            TraceLoggingUInt32(static_cast<ULONG>(state), "State"));
        return STATUS_SUCCESS;
    }

    if (!a->Started) return STATUS_SUCCESS;

    TraceLoggingWrite(SunxiTrace, "DodPower",
        TraceLoggingUInt32(uid, "Uid"),
        TraceLoggingUInt32(static_cast<ULONG>(state), "State"));

    if (state == PowerDeviceD0) {
        if (a->RundownComplete) {
            ExReInitializeRundownProtection(&a->Access);
            a->RundownComplete = false;
        }
        InterlockedExchange(&a->AdapterD0, 1);
        if (a->HpdResumePending) {
            a->HpdResumePending = false;
            ProbeStageB(a);
            a->HpdActive = SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_DDC_HPD) && (a->Hotplug != nullptr);
        }
        for (ULONG i = 0; i < a->OutputCount; ++i) {
            OutputSlot &out = a->Outputs[i];
            if (out.Kind == DodOutputDsi) out.NeedsInitSeq = true;
            if (out.DpmsOn && out.BoundSource < a->SourceCount) {
                const SourceSlot &src = a->Sources[out.BoundSource];
                if (src.ActivePhys && out.CurrentTiming.width) {
                    (void)ApplyOutputMode(a, i, out.BoundSource, out.CurrentTiming,
                                          src.ActivePhys, src.Layout.pitch, nullptr);
                }
            }
        }
        if (a->Pipe.MappedHdmi && a->HdmiTargetId < a->OutputCount) {
            SunxiHdmiAudioProviderInit(&a->HdmiAudio, a);
            SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);
            publishHdmiAudio = true;
            notifyHdmiAudio = true;
        }
        goto power_done;
    }

    if (InterlockedExchange(&a->AdapterD0, 0) && !a->RundownComplete) {
        ExWaitForRundownProtectionRelease(&a->Access);
        a->RundownComplete = true;
    }
    if (a->RenderDriverMode) {
        /*
         * In Full WDDM render mode, WddmSetPowerState has already power-gated
         * GPU_CORE cleanly via SunxiGpuPmSuspendForD3 while preserving all live
         * BOs, VMs, contexts, and firmware buffers. Do NOT call StopStageB here
         * (which destroys GPU memory/submit state); blank active displays only.
         */
        for (ULONG i = 0; i < a->OutputCount; ++i) {
            if (a->Outputs[i].Present && a->Outputs[i].DpmsOn) {
                (void)SetOutputDpms(a, i, false);
            }
        }
        return STATUS_SUCCESS;
    }
    a->HpdResumePending = (a->FeatureMask & (SUNXI_GPU_FEAT_HDMI_DDC_HPD |
                                             SUNXI_GPU_FEAT_HDMI_MODESET |
                                             SUNXI_GPU_FEAT_DP |
                                             SUNXI_GPU_FEAT_DSI |
                                             SUNXI_GPU_FEAT_GPU_CORE)) != 0u;
    SunxiHdmiAudioProviderDetach(&a->HdmiAudio);
    StopStageB(a);
power_done:
    ;
    }
    if (publishHdmiAudio) {
        SunxiHdmiAudioProviderPublish(&a->HdmiAudio, a->Pdo);
    }
    if (notifyHdmiAudio) {
        SunxiHdmiAudioProviderNotifySinkChange(&a->HdmiAudio);
    }
    return STATUS_SUCCESS;
}

static const GUID kGuidSunxiHdmiAudio = {
    0x7b82c3e1, 0x9f42, 0x4d5a, { 0xa6, 0xb8, 0x1c, 0x3e, 0x9f, 0x40, 0x71, 0x10 }
};

static NTSTATUS APIENTRY DodQueryInterface(IN_CONST_PVOID context, IN_PQUERY_INTERFACE qi)
{
    if (!qi || !qi->InterfaceType || !qi->Interface) {
        return STATUS_INVALID_PARAMETER;
    }
    if (RtlEqualMemory(qi->InterfaceType, &kGuidSunxiHdmiAudio, sizeof(GUID))) {
        auto *a = static_cast<Adapter *>(const_cast<PVOID>(context));
        if (!a || !a->Started) return STATUS_DEVICE_NOT_READY;
        return SunxiHdmiAudioProviderQueryInterface(
            &a->HdmiAudio, qi->InterfaceType, qi->Size, qi->Version, qi->Interface);
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS Io(PVOID, ULONG, VIDEO_REQUEST_PACKET *) { return STATUS_NOT_SUPPORTED; }
static VOID Reset(PVOID) {}
static VOID Unload()
{
    /* The orphan list lives in this image: nothing could release its entries after the unload. */
    SunxiGpuMemOrphanUnload();
    SunxiLogUnregister();
}
static BOOLEAN Interrupt(PVOID ctx, ULONG)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !SunxiGpuBackendInterrupt(&a->Gpu)) return FALSE;
    /*
     * The DPC completes fences and wakes the FENCE_WAIT sleepers. Nothing
     * queued it from here before 1.0.0.141: it only ran when the 10 ms fence
     * timer queued one, so a job that took 1 ms was seen a clock tick later.
     */
    if (a->Dxg.DxgkCbQueueDpc) a->Dxg.DxgkCbQueueDpc(a->Dxg.DeviceHandle);
    return TRUE;
}
static VOID Dpc(PVOID ctx)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a) return;
    SunxiGpuBackendDpc(&a->Gpu);
    SunxiGpuWddmTrackDpc(a);   /* GPU engine time for DXGKRNL: tracking packets (sunxi_gpu_uapi.h) */
    if (a->RenderDriverMode && a->Started && a->Dxg.DxgkCbNotifyDpc) {
        a->Dxg.DxgkCbNotifyDpc(a->Dxg.DeviceHandle);
    }
}

extern "C" DRIVER_INITIALIZE DriverEntry;
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING path)
{
    SunxiLogRegister();
    if (path && path->Buffer && path->Length > 0u) {
        ULONG chars = path->Length / sizeof(WCHAR);
        if (chars >= ARRAYSIZE(g_ServiceRegPathBuf)) chars = ARRAYSIZE(g_ServiceRegPathBuf) - 1u;
        RtlCopyMemory(g_ServiceRegPathBuf, path->Buffer, chars * sizeof(WCHAR));
        g_ServiceRegPathBuf[chars] = L'\0';
        RtlCopyMemory(g_SunxiServiceRegPath, g_ServiceRegPathBuf, (chars + 1u) * sizeof(WCHAR));
    }
    g_ServiceFeatureMask = ReadServiceFeatureMask(path);
    /*
     * Parameters\Wddm2 = 0x2000: the render driver reports WDDM 2.0 (physical
     * mode) instead of 1.3. It only matters when render mode is entered, which
     * stays a post-boot step (FeatureMask 0x187 + device restart): entering
     * render mode during boot reset the board (1.0.0.61, twice), and a
     * one-shot value deleted this early was not on disk after the reset.
     */
    const bool wantWddm2 = ReadServiceDword(path, L"Wddm2", 0u) == 0x2000u;
    g_ModesetSelfTest = ReadServiceDword(path, L"ModesetSelfTest", 0u);
    g_GpuLeaseSelfTest = ReadServiceDword(path, L"GpuLeaseSelfTest", 0u);
    g_GpuFwBootSelfTest = ReadServiceDword(path, L"GpuFwBootSelfTest", 0u);
    /*
     * GPU watchdog (gpu_backend.cxx). GpuJobStallMs: a job in flight without
     * progress for this long hard-resets the GPU (default 3000, 0 = never,
     * clamped to 1..60 s otherwise). GpuDebugEscapes = 1 enables the test
     * escapes DEBUG_STALL / DEBUG_RECOVER (sunxi_gpu_probe --stall/--recover).
     */
    {
        g_SunxiGpuFwLogType = ReadServiceDword(path, L"FwLogType", 0u);
        g_SunxiGpuFwApmLatencyMs = ReadServiceDword(path, L"FwApmLatencyMs", 0u);
        g_SunxiGpuFwCachePolicy = ReadServiceDword(path, L"FwCachePolicy", 1u);
        g_SunxiGpuFwCtxSwitch = ReadServiceDword(path, L"FwCtxSwitch", 1u);
        g_SunxiGpuWaitBoost = ReadServiceDword(path, L"WaitBoost", 1u);
        g_SunxiGpuFwHcsDeadlineMs = ReadServiceDword(path, L"FwHcsDeadlineMs", 0u);
        g_SunxiGpuRuntimePm = ReadServiceDword(path, L"GpuRuntimePm", 1u);
        {
            const ULONG idleMs = ReadServiceDword(path, L"GpuIdleSuspendMs", g_SunxiGpuIdleSuspendMs);
            if (idleMs >= 50u && idleMs <= 600000u) g_SunxiGpuIdleSuspendMs = idleMs;
        }
        g_SunxiGpuKickWaitExecuted = ReadServiceDword(path, L"KickWaitExecuted", 0u);
        {
            const ULONG dl = ReadServiceDword(path, L"FwDeadlineMs", g_SunxiGpuFwDeadlineMs);
            if (dl >= 100u && dl <= 60000u) g_SunxiGpuFwDeadlineMs = dl;
        }
        ULONG stallMs = ReadServiceDword(path, L"GpuJobStallMs", g_SunxiGpuJobStallMs);
        if (stallMs != 0u && stallMs < 1000u) stallMs = 1000u;
        if (stallMs > 60000u) stallMs = 60000u;
        g_SunxiGpuJobStallMs = stallMs;
        g_SunxiGpuDebugEscapes = ReadServiceDword(path, L"GpuDebugEscapes", 0u);
        g_SunxiGpuDvfsGovernor = ReadServiceDword(path, L"GpuDvfsGovernor", 1u);
        g_SunxiGpuDvfsFloorKhz = ReadServiceDword(path, L"GpuDvfsFloorKhz", g_SunxiGpuDvfsFloorKhz);
        g_SunxiGpuThermalCap = ReadServiceDword(path, L"GpuThermalCap", 1u);  /* GPU channel cap in the governor (gpu_thermal.hxx) */
        g_SunxiGpuScanoutTfbd = ReadServiceDword(path, L"GpuScanoutTfbd", 1u); /* DE352 direct compressed TFBD scanout (default 1) */
        {
            const ULONG mw = ReadServiceDword(path, L"GpuScanoutTfbdMaxWidth", 4096u);
            g_SunxiGpuScanoutTfbdMaxWidth = (mw <= 4096u) ? mw : 4096u;
        }
    }
    /*
     * AccelClients: which accelerator drivers sunxi_gpu binds when they are
     * present (gpu_accel_clients.hxx): bit 0 = G2D, bit 1 = Cedar video
     * engine. Default both; 0 = never look for them.
     */
    g_SunxiDriverObject = object;
    g_SunxiGpuAccelClients = ReadServiceDword(path, L"AccelClients", SUNXI_GPU_ACCEL_ENABLE_ALL);
    /* VeIommu: video engine slices on any BO through the IOMMU (gpu_accel_clients.hxx). Default 1. */
    g_SunxiGpuVeIommu = ReadServiceDword(path, L"VeIommu", 1u);
    /* ApertureCached: see g_SunxiApertureCached in gpu/wddm_render_ddi.cxx. Default 1. */
    g_SunxiApertureCached = ReadServiceDword(path, L"ApertureCached", 1u);
    if (g_SunxiApertureCached > 2u) g_SunxiApertureCached = 2u;
    /* ZeroCopy: see g_SunxiZeroCopy in gpu/wddm_render_ddi.hxx. Default 1. */
    g_SunxiZeroCopy = ReadServiceDword(path, L"ZeroCopy", 1u);
    g_SunxiGpuDstWrite = ReadServiceDword(path, L"GpuDstWrite", 1u);
    g_SunxiScanoutIommu = ReadServiceDword(path, L"ScanoutIommu", 1u);
    g_SunxiGdiAccel = ReadServiceDword(path, L"GdiAccel", 1u);   /* on by default: zero-copy windowed presents */
    /* WddmInterface24: DDI interface 2.4 for the perf data queries, experimental. Default 0 = 2.0. */
    g_SunxiWddmInterface24 = ReadServiceDword(path, L"WddmInterface24", 0u) != 0u ? 1u : 0u;
    /* WddmGpuMmu: DX12 Phase 0 GpuMmu (0=physical, 1=WDDM 2.0+GpuMmu, 2=WDDM 2.1+GpuMmu). */
    g_SunxiWddmGpuMmu = ReadServiceDword(path, L"WddmGpuMmu", 0u);
    /* WddmMpo: Multi-Plane Overlay on DE352 (needs WddmGpuMmu >= 2). 0 = off, 1 = video, OpenGL and Vulkan windows (default), 2 = every window. */
    g_SunxiWddmMpo = ReadServiceDword(path, L"WddmMpo", 1u);
    /* WddmTargetVersion: target WDDM version (0x2200..0x3200, default 0x3200 = WDDM 3.2). */
    g_SunxiWddmTargetVersion = ReadServiceDword(path, L"WddmTargetVersion", 0x3200u);
    /* SunxiHags / SunxiNativeFence: WDDM 3.2 HAGS Hardware Queues & Native GPU Fence (#82). */
    g_SunxiHags = ReadServiceDword(path, L"SunxiHags", 1u);
    g_SunxiNativeFence = ReadServiceDword(path, L"SunxiNativeFence", 1u);
    /* ContigViaIommu: testing only, see SunxiGpuMemDebugContigViaIommu. Default 0. */
    SunxiGpuMemDebugContigViaIommu(ReadServiceDword(path, L"ContigViaIommu", 0u) != 0u);

    const ULONG entryMask = SUNXI_GPU_BUILD_FEATURE_MASK & g_ServiceFeatureMask;
    /* Full WDDM render mode requires explicit registry opt-in (FeatureMask != 0xFFFFFFFF with 0x0100 set). */
    const bool enableWddmRender =
        (g_ServiceFeatureMask != 0xFFFFFFFFu) &&
        SunxiGpuHasFeature(entryMask, SUNXI_GPU_FEAT_GPU_CORE) &&
        SunxiGpuHasFeature(entryMask, SUNXI_GPU_FEAT_GPU_RENDER);
    g_RenderDriverMode = enableWddmRender;
    TraceLoggingWrite(SunxiTrace, "SunxiGpuDriverEntry",
        TraceLoggingHexUInt32(SUNXI_GPU_BUILD_FEATURE_MASK, "BuildMask"),
        TraceLoggingHexUInt32(g_ServiceFeatureMask, "ServiceMask"),
        TraceLoggingHexUInt32(entryMask, "EntryMask"),
        TraceLoggingUInt32(g_ModesetSelfTest, "ModesetSelfTest"),
        TraceLoggingUInt32(g_GpuLeaseSelfTest, "GpuLeaseSelfTest"),
        TraceLoggingUInt32(g_GpuFwBootSelfTest, "GpuFwBootSelfTest"),
        TraceLoggingBoolean(enableWddmRender, "RenderMode"));

    KMDDOD_INITIALIZATION_DATA dd = {};
    dd.Version = DXGKDDI_INTERFACE_VERSION;
    dd.DxgkDdiAddDevice = Add;
    dd.DxgkDdiStartDevice = Start;
    dd.DxgkDdiStopDevice = Stop;
    dd.DxgkDdiRemoveDevice = Remove;
    dd.DxgkDdiResetDevice = Reset;
    dd.DxgkDdiUnload = Unload;
    dd.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = ReleasePost;
    dd.DxgkDdiSetPowerState = Power;
    dd.DxgkDdiQueryChildRelations = sunxi_dod_adapter::Relations;
    dd.DxgkDdiQueryChildStatus = sunxi_dod_adapter::StatusChild;
    dd.DxgkDdiQueryDeviceDescriptor = sunxi_dod_adapter::Descriptor;
    dd.DxgkDdiQueryAdapterInfo = sunxi_dod_adapter::Caps;
    dd.DxgkDdiQueryInterface = DodQueryInterface;
    dd.DxgkDdiDispatchIoRequest = Io;
    dd.DxgkDdiInterruptRoutine = Interrupt;
    dd.DxgkDdiDpcRoutine = Dpc;
    dd.DxgkDdiSetPointerPosition = sunxi_dod_adapter::Pointer;
    dd.DxgkDdiSetPointerShape = sunxi_dod_adapter::Shape;
    dd.DxgkDdiEscape = sunxi_dod_adapter::Escape;
    dd.DxgkDdiSetVidPnSourceVisibility = sunxi_dod_adapter::Visibility;
    dd.DxgkDdiPresentDisplayOnly = sunxi_dod_adapter::Present;
    dd.DxgkDdiIsSupportedVidPn = Supported;
    dd.DxgkDdiEnumVidPnCofuncModality = EnumModes;
    dd.DxgkDdiCommitVidPn = Commit;
    dd.DxgkDdiRecommendFunctionalVidPn = sunxi_dod_adapter::Recommend;
    dd.DxgkDdiRecommendMonitorModes = RecommendMonitor;
    dd.DxgkDdiUpdateActiveVidPnPresentPath = UpdatePath;
    dd.DxgkDdiQueryVidPnHWCapability = sunxi_dod_adapter::PathCaps;
    dd.DxgkDdiSystemDisplayEnable = sunxi_dod_adapter::SystemEnable;
    dd.DxgkDdiSystemDisplayWrite = sunxi_dod_adapter::SystemWrite;
    NTSTATUS s = enableWddmRender
        ? SunxiGpuInitializeWddmRenderDriver(object, path, &dd, g_ServiceRegPathBuf, wantWddm2)
        : DxgkInitializeDisplayOnlyDriver(object, path, &dd);
    if (!NT_SUCCESS(s)) SunxiLogUnregister();
    return s;
}

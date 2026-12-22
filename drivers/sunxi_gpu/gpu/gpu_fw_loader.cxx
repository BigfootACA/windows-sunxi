/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_fw_boot_internal.hxx"

namespace sunxi_gpu_fw_boot {

static constexpr ULONG kMaxFwFileBytes = 4u * 1024u * 1024u;

static VOID MarkDynPages(SUNXI_GPU_FW_RUNTIME *rt, ULONG fwOffset, ULONG sizeBytes, bool used)
{
    const ULONG first = fwOffset >> PVR_MIPS_PAGE_SHIFT;
    const ULONG count = Align4k(sizeBytes) >> PVR_MIPS_PAGE_SHIFT;
    for (ULONG p = first; p < first + count && p < PVR_MIPS_PT_ENTRIES; ++p) {
        if (used) rt->DynPageBitmap[p >> 5] |= (1u << (p & 31u));
        else      rt->DynPageBitmap[p >> 5] &= ~(1u << (p & 31u));
    }
}

static bool FindFreeDynRange(const SUNXI_GPU_FW_RUNTIME *rt, ULONG pageCount, ULONG *outFirstPage)
{
    const ULONG startPage = PVR_MIPS_FW_RESERVED_SIZE >> PVR_MIPS_PAGE_SHIFT;
    const ULONG endPage   = PVR_MIPS_FW_CONFIG_OFFSET >> PVR_MIPS_PAGE_SHIFT;
    ULONG run = 0u;
    ULONG runStart = startPage;
    for (ULONG p = startPage; p < endPage; ++p) {
        const bool busy = (rt->DynPageBitmap[p >> 5] & (1u << (p & 31u))) != 0u;
        if (!busy) {
            if (run == 0u) runStart = p;
            ++run;
            if (run >= pageCount) {
                *outFirstPage = runStart;
                return true;
            }
        } else {
            run = 0u;
        }
    }
    return false;
}

NTSTATUS AllocFwMem(ULONG sizeBytes, SUNXI_GPU_FW_MEM *out)
{
    if (!out || sizeBytes == 0u) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(out, sizeof(*out));
    const ULONG aligned = Align4k(sizeBytes);

    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    /* Keep allocations above MIPS remap input window 0x1FC00000 and within 36-bit physical bus. */
    low.QuadPart = 0x20000000LL;
    high.QuadPart = 0xFFFFFFFFFLL;

    PVOID mem = MmAllocateContiguousMemorySpecifyCache(aligned, low, high, boundary, MmNonCached);
    if (!mem) {
        /* Fallback to any address if platform RAM lies below 0x20000000. */
        low.QuadPart = 0;
        mem = MmAllocateContiguousMemorySpecifyCache(aligned, low, high, boundary, MmNonCached);
        if (!mem) return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    if (pa.QuadPart <= 0 || PvrMipsIsSensitivePhysAddr(static_cast<ULONGLONG>(pa.QuadPart))) {
        MmFreeContiguousMemory(mem);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlZeroMemory(mem, aligned);
    KeMemoryBarrier();
    out->Cpu = static_cast<UCHAR *>(mem);
    out->Phys = pa;
    out->Size = aligned;
    return STATUS_SUCCESS;
}

VOID FreeFwMem(SUNXI_GPU_FW_MEM *m)
{
    if (!m) return;
    if (m->Cpu) {
        MmFreeContiguousMemory(m->Cpu);
    }
    RtlZeroMemory(m, sizeof(*m));
}

NTSTATUS AllocAndMapFixed(
    SUNXI_GPU_FW_RUNTIME *rt,
    ULONG fwOffset,
    ULONG sizeBytes,
    ULONG physBusWidth,
    bool uncached,
    SUNXI_GPU_FW_MEM *out)
{
    NTSTATUS s = AllocFwMem(sizeBytes, out);
    if (!NT_SUCCESS(s)) return s;
    if (!PvrMipsMapRange(
            reinterpret_cast<uint32_t *>(rt->PageTable.Cpu),
            fwOffset,
            static_cast<ULONGLONG>(out->Phys.QuadPart),
            out->Size,
            physBusWidth,
            uncached)) {
        FreeFwMem(out);
        return STATUS_INVALID_PARAMETER;
    }
    MarkDynPages(rt, fwOffset, out->Size, true);
    out->FwOffset = fwOffset;
    out->FwAddr = PvrMipsOffsetToFwAddr(fwOffset);
    return STATUS_SUCCESS;
}

NTSTATUS AllocAndMapDyn(
    SUNXI_GPU_FW_RUNTIME *rt,
    ULONG sizeBytes,
    ULONG physBusWidth,
    bool uncached,
    SUNXI_GPU_FW_MEM *out)
{
    const ULONG aligned = Align4k(sizeBytes);
    const ULONG pageCount = aligned >> PVR_MIPS_PAGE_SHIFT;
    ULONG firstPage = 0u;
    if (!FindFreeDynRange(rt, pageCount, &firstPage)) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    const ULONG off = firstPage << PVR_MIPS_PAGE_SHIFT;
    NTSTATUS s = AllocAndMapFixed(rt, off, aligned, physBusWidth, uncached, out);
    if (NT_SUCCESS(s) && off + aligned > rt->NextDynOffset) {
        rt->NextDynOffset = off + aligned;
    }
    return s;
}

VOID FreeAllFwMem(SUNXI_GPU_FW_RUNTIME *rt)
{
    FreeFwMem(&rt->MmuCacheSync);
    FreeFwMem(&rt->PowerSync);
    FreeFwMem(&rt->FaultPage);
    FreeFwMem(&rt->GpuUtilFwcb);
    FreeFwMem(&rt->TraceBuf1);
    FreeFwMem(&rt->TraceBuf0);
    FreeFwMem(&rt->TraceBufCtrl);
    FreeFwMem(&rt->RuntimeCfg);
    FreeFwMem(&rt->OsData);
    FreeFwMem(&rt->SysData);
    FreeFwMem(&rt->HwrInfo);
    FreeFwMem(&rt->FwccbRing);
    FreeFwMem(&rt->FwccbCtrl);
    FreeFwMem(&rt->KccbRtn);
    FreeFwMem(&rt->KccbRing);
    FreeFwMem(&rt->KccbCtrl);
    FreeFwMem(&rt->SysInit);
    FreeFwMem(&rt->OsInit);
    FreeFwMem(&rt->ConnCtl);
    FreeFwMem(&rt->CoreData);
    FreeFwMem(&rt->CoreCode);
    FreeFwMem(&rt->Data);
    FreeFwMem(&rt->Code);
    FreeFwMem(&rt->PageTable);
}

static NTSTATUS LoadFwFileFromNtPath(
    PCWSTR fullNtPath,
    UCHAR **outBuf,
    SIZE_T *outBytes)
{
    UNICODE_STRING uPath;
    RtlInitUnicodeString(&uPath, fullNtPath);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);

    HANDLE hFile = nullptr;
    IO_STATUS_BLOCK iosb = {};
    NTSTATUS s = ZwCreateFile(
        &hFile,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        nullptr,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        nullptr,
        0u);
    if (!NT_SUCCESS(s)) return s;

    FILE_STANDARD_INFORMATION fsi = {};
    s = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(s) || fsi.EndOfFile.QuadPart < PVR_FW_BLOCK_SIZE ||
        fsi.EndOfFile.QuadPart > kMaxFwFileBytes) {
        ZwClose(hFile);
        return NT_SUCCESS(s) ? STATUS_INVALID_IMAGE_FORMAT : s;
    }

    const ULONG fileLen = static_cast<ULONG>(fsi.EndOfFile.QuadPart);
    auto *buf = static_cast<UCHAR *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, fileLen, 'wFvP'));
    if (!buf) {
        ZwClose(hFile);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    LARGE_INTEGER offset = {};
    s = ZwReadFile(hFile, nullptr, nullptr, nullptr, &iosb, buf, fileLen, &offset, nullptr);
    ZwClose(hFile);
    if (!NT_SUCCESS(s) || iosb.Information != fileLen) {
        ExFreePool(buf);
        return NT_SUCCESS(s) ? STATUS_END_OF_FILE : s;
    }

    *outBuf = buf;
    *outBytes = fileLen;
    return STATUS_SUCCESS;
}

static bool ReadServiceStringValue(bool fromParams, PCWSTR valueName, WCHAR *outBuf, ULONG outCap)
{
    if (g_SunxiServiceRegPath[0] == L'\0' || !valueName || !outBuf || outCap == 0u) return false;
    UNICODE_STRING svcPath;
    RtlInitUnicodeString(&svcPath, g_SunxiServiceRegPath);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &svcPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hSvc = nullptr;
    if (!NT_SUCCESS(ZwOpenKey(&hSvc, KEY_READ, &oa))) return false;

    HANDLE hTarget = hSvc;
    HANDLE hParams = nullptr;
    if (fromParams) {
        UNICODE_STRING paramName;
        RtlInitUnicodeString(&paramName, L"Parameters");
        OBJECT_ATTRIBUTES poa;
        InitializeObjectAttributes(&poa, &paramName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, hSvc, nullptr);
        if (!NT_SUCCESS(ZwOpenKey(&hParams, KEY_READ, &poa))) {
            ZwClose(hSvc);
            return false;
        }
        hTarget = hParams;
    }

    UNICODE_STRING vn;
    RtlInitUnicodeString(&vn, valueName);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 320u * sizeof(WCHAR)] = {};
    ULONG resLen = 0u;
    bool ok = false;
    if (NT_SUCCESS(ZwQueryValueKey(hTarget, &vn, KeyValuePartialInformation, buf, sizeof(buf), &resLen))) {
        auto *info = reinterpret_cast<const KEY_VALUE_PARTIAL_INFORMATION *>(buf);
        if ((info->Type == REG_SZ || info->Type == REG_EXPAND_SZ) && info->DataLength >= sizeof(WCHAR)) {
            ULONG chars = info->DataLength / sizeof(WCHAR);
            if (chars >= outCap) chars = outCap - 1u;
            RtlCopyMemory(outBuf, info->Data, chars * sizeof(WCHAR));
            outBuf[chars] = L'\0';
            ok = (outBuf[0] != L'\0');
        }
    }
    if (hParams) ZwClose(hParams);
    ZwClose(hSvc);
    return ok;
}

static bool BuildNtFwPath(
    PCWSTR rawDirOrFile,
    bool stripFilename,
    const char *fwFilename,
    WCHAR *outBuf,
    ULONG outCap)
{
    if (!rawDirOrFile || !rawDirOrFile[0] || !fwFilename || !outBuf || outCap < 32u) return false;

    ULONG rawLen = 0u;
    while (rawDirOrFile[rawLen] != L'\0' && rawLen < 320u) ++rawLen;
    if (rawLen == 0u) return false;

    ULONG dirLen = rawLen;
    if (stripFilename) {
        ULONG lastSlash = 0xFFFFFFFFu;
        for (ULONG i = 0u; i < rawLen; ++i) {
            if (rawDirOrFile[i] == L'\\') lastSlash = i;
        }
        if (lastSlash == 0xFFFFFFFFu || lastSlash == 0u) return false;
        dirLen = lastSlash + 1u;
    }

    ULONG pos = 0u;
    const bool isWin32Drive =
        (dirLen >= 3u) &&
        (((rawDirOrFile[0] >= L'A' && rawDirOrFile[0] <= L'Z') ||
          (rawDirOrFile[0] >= L'a' && rawDirOrFile[0] <= L'z')) &&
         rawDirOrFile[1] == L':' && rawDirOrFile[2] == L'\\');
    const bool startsWithBackslash = (rawDirOrFile[0] == L'\\');

    PCWSTR prefix = nullptr;
    if (isWin32Drive) {
        prefix = L"\\??\\";
    } else if (!startsWithBackslash) {
        prefix = L"\\SystemRoot\\";
    }
    if (prefix) {
        for (ULONG i = 0u; prefix[i] != L'\0'; ++i) {
            if (pos + 1u >= outCap) return false;
            outBuf[pos++] = prefix[i];
        }
    }
    for (ULONG i = 0u; i < dirLen; ++i) {
        if (pos + 1u >= outCap) return false;
        outBuf[pos++] = rawDirOrFile[i];
    }
    if (pos == 0u || outBuf[pos - 1u] != L'\\') {
        if (pos + 1u >= outCap) return false;
        outBuf[pos++] = L'\\';
    }
    for (ULONG i = 0u; fwFilename[i] != '\0'; ++i) {
        if (pos + 1u >= outCap) return false;
        outBuf[pos++] = static_cast<WCHAR>(static_cast<UCHAR>(fwFilename[i]));
    }
    outBuf[pos] = L'\0';
    return true;
}

} // namespace sunxi_gpu_fw_boot

NTSTATUS SunxiGpuLoadFirmwareFile(
    const char *fwFilename,
    UCHAR **outBuf,
    SIZE_T *outBytes)
{
    using namespace sunxi_gpu_fw_boot;

    if (!fwFilename || !fwFilename[0] || !outBuf || !outBytes) return STATUS_INVALID_PARAMETER;
    *outBuf = nullptr;
    *outBytes = 0u;

    /* Strict filename hygiene: allow only [A-Za-z0-9._-] */
    for (ULONG i = 0u; fwFilename[i] != '\0'; ++i) {
        const char ch = fwFilename[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
        if (!ok || i >= 96u) return STATUS_INVALID_PARAMETER;
    }

    WCHAR rawVal[320] = {};
    WCHAR pathBuf[448] = {};
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;

    /* 1. DriverStore package directory alongside sunxi_gpu.sys (Service ImagePath) */
    if (ReadServiceStringValue(false, L"ImagePath", rawVal, ARRAYSIZE(rawVal)) &&
        BuildNtFwPath(rawVal, true, fwFilename, pathBuf, ARRAYSIZE(pathBuf))) {
        lastStatus = LoadFwFileFromNtPath(pathBuf, outBuf, outBytes);
        if (NT_SUCCESS(lastStatus)) {
            TraceLoggingWrite(SunxiTrace, "SunxiGpuFwFileLoaded",
                TraceLoggingUInt32(1u, "Source"),
                TraceLoggingWideString(pathBuf, "Path"),
                TraceLoggingUInt32(static_cast<ULONG>(*outBytes), "Bytes"));
            return STATUS_SUCCESS;
        }
    }

    /* 2. Parameters\FirmwareDirectory (set to %13% by sunxi_gpu.inf, or admin override) */
    if (ReadServiceStringValue(true, L"FirmwareDirectory", rawVal, ARRAYSIZE(rawVal)) &&
        BuildNtFwPath(rawVal, false, fwFilename, pathBuf, ARRAYSIZE(pathBuf))) {
        lastStatus = LoadFwFileFromNtPath(pathBuf, outBuf, outBytes);
        if (NT_SUCCESS(lastStatus)) {
            TraceLoggingWrite(SunxiTrace, "SunxiGpuFwFileLoaded",
                TraceLoggingUInt32(2u, "Source"),
                TraceLoggingWideString(pathBuf, "Path"),
                TraceLoggingUInt32(static_cast<ULONG>(*outBytes), "Bytes"));
            return STATUS_SUCCESS;
        }
    }

    /* 3. Legacy fallback directory \SystemRoot\System32\drivers\sunxi_gpu\<fwFilename> */
    if (BuildNtFwPath(L"\\SystemRoot\\System32\\drivers\\sunxi_gpu\\", false, fwFilename, pathBuf, ARRAYSIZE(pathBuf))) {
        lastStatus = LoadFwFileFromNtPath(pathBuf, outBuf, outBytes);
        if (NT_SUCCESS(lastStatus)) {
            TraceLoggingWrite(SunxiTrace, "SunxiGpuFwFileLoaded",
                TraceLoggingUInt32(3u, "Source"),
                TraceLoggingWideString(pathBuf, "Path"),
                TraceLoggingUInt32(static_cast<ULONG>(*outBytes), "Bytes"));
            return STATUS_SUCCESS;
        }
    }

    return lastStatus;
}

NTSTATUS SunxiGpuFwAllocObj(
    SUNXI_GPU_FW_RUNTIME *rt,
    ULONG sizeBytes,
    bool uncached,
    SUNXI_GPU_FW_MEM *out)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->PageTable.Cpu || !out || sizeBytes == 0u) return STATUS_INVALID_PARAMETER;
    const ULONG busW = rt->PhysBusWidth ? rt->PhysBusWidth : 36u;
    NTSTATUS s = AllocAndMapDyn(rt, sizeBytes, busW, uncached, out);
    if (NT_SUCCESS(s)) {
        KeMemoryBarrier();
        ULONG used = 0u;
        SunxiGpuFwGetHeapPages(rt, &used, nullptr);
        if (used > rt->DynPagesPeak) rt->DynPagesPeak = used;
    }
    return s;
}

VOID SunxiGpuFwGetHeapPages(
    const SUNXI_GPU_FW_RUNTIME *rt,
    ULONG *outUsed,
    ULONG *outTotal)
{
    const ULONG startPage = PVR_MIPS_FW_RESERVED_SIZE >> PVR_MIPS_PAGE_SHIFT;
    const ULONG endPage   = PVR_MIPS_FW_CONFIG_OFFSET >> PVR_MIPS_PAGE_SHIFT;
    ULONG used = 0u;
    if (rt) {
        for (ULONG p = startPage; p < endPage; ++p) {
            if ((rt->DynPageBitmap[p >> 5] & (1u << (p & 31u))) != 0u) ++used;
        }
    }
    if (outUsed)  *outUsed = used;
    if (outTotal) *outTotal = endPage - startPage;
}

VOID SunxiGpuFwFreeObj(
    SUNXI_GPU_FW_RUNTIME *rt,
    SUNXI_GPU_FW_MEM *mem)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !mem || !mem->Cpu) return;
    if (rt->PageTable.Cpu && mem->Size > 0u) {
        auto *pt = reinterpret_cast<uint32_t *>(rt->PageTable.Cpu);
        const ULONG first = mem->FwOffset >> PVR_MIPS_PAGE_SHIFT;
        const ULONG count = Align4k(mem->Size) >> PVR_MIPS_PAGE_SHIFT;
        for (ULONG p = first; p < first + count && p < PVR_MIPS_PT_ENTRIES; ++p) {
            pt[p] = 0u;
        }
        KeMemoryBarrier();
        MarkDynPages(rt, mem->FwOffset, mem->Size, false);
    }
    FreeFwMem(mem);
}

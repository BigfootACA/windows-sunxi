/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-commit: who holds the committed memory of the system? Lists the processes with the most private
// and shared commit, and what is left for the kernel and its drivers. Needs administrator rights.
//   aarch64-w64-mingw32-clang++ -O1 -static -s -o g1-commit.exe g1-commit.cpp -lpsapi -lntdll
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

struct Counters { SIZE_T values[14]; };   // VM_COUNTERS_EX2: PrivateUsage at 11, SharedCommitUsage 13.
extern "C" LONG NTAPI NtQueryInformationProcess(HANDLE, int, void *, ULONG, ULONG *);

int main()
{
    HANDLE token;
    TOKEN_PRIVILEGES p = {1, {{{0, 0}, SE_PRIVILEGE_ENABLED}}};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token) && LookupPrivilegeValueA(nullptr, "SeDebugPrivilege", &p.Privileges[0].Luid))
        AdjustTokenPrivileges(token, FALSE, &p, 0, nullptr, nullptr);
    struct Row { std::string name; DWORD id; SIZE_T own, shared; };
    std::vector<Row> rows;
    unsigned refused = 0;
    SIZE_T own = 0, shared = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32 e = {}; e.dwSize = sizeof e;
    for (BOOL more = Process32First(snapshot, &e); more; more = Process32Next(snapshot, &e)) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID);
        Counters m = {}; ULONG size;
        if (!h || NtQueryInformationProcess(h, 3, &m, sizeof m, &size) < 0) ++refused;
        else { rows.push_back({e.szExeFile, e.th32ProcessID, m.values[11], m.values[13]}); own += m.values[11]; shared += m.values[13]; }
        if (h) CloseHandle(h);
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.own + a.shared > b.own + b.shared; });
    for (size_t i = 0; i < rows.size() && i < 15; ++i) std::printf("%-32s %6lu private %5zu MB, shared %5zu MB\n", rows[i].name.c_str(), rows[i].id, rows[i].own >> 20, rows[i].shared >> 20);
    PERFORMANCE_INFORMATION s = {}; s.cb = sizeof s;
    GetPerformanceInfo(&s, sizeof s);
    const auto mb = [&](SIZE_T pages) { return pages * s.PageSize >> 20; };
    std::printf("committed %zu MB: private %zu, shared %zu (counted once per process), pools %zu; the rest %lld MB; %u processes refused\n",
                mb(s.CommitTotal), own >> 20, shared >> 20, mb(s.KernelTotal), (long long)mb(s.CommitTotal) - (long long)((own + shared) >> 20) - (long long)mb(s.KernelTotal), refused);
    return 0;
}

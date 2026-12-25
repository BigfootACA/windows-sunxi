// Read only: the deepest stack use of every thread of the processes named on the command line.
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdint>
struct TBI { LONG status; void *teb; HANDLE pid, tid; ULONG_PTR aff; LONG prio, base; };
typedef LONG (NTAPI *QIT)(HANDLE, int, void *, ULONG, ULONG *);
int main(int argc, char **argv) {
  HANDLE tok; LUID l; OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &tok);
  LookupPrivilegeValueA(nullptr, "SeDebugPrivilege", &l);
  TOKEN_PRIVILEGES tp = {1, {{l, SE_PRIVILEGE_ENABLED}}}; AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
  QIT q = (QIT)(void *)GetProcAddress(GetModuleHandleA("ntdll"), "NtQueryInformationThread");
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD, 0);
  PROCESSENTRY32 p = {sizeof(p)};
  for (BOOL ok = Process32First(s, &p); ok; ok = Process32Next(s, &p)) {
    bool want = false; for (int i = 1; i < argc; i++) want |= !_stricmp(argv[i], p.szExeFile);
    if (!want) continue;
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, p.th32ProcessID);
    if (!h) { std::printf("%s %lu: open error %lu\n", p.szExeFile, p.th32ProcessID, GetLastError()); continue; }
    THREADENTRY32 t = {sizeof(t)};
    for (BOOL k = Thread32First(s, &t); k; k = Thread32Next(s, &t)) {
      if (t.th32OwnerProcessID != p.th32ProcessID) continue;
      HANDLE th = OpenThread(THREAD_QUERY_INFORMATION, FALSE, t.th32ThreadID); if (!th) continue;
      TBI b = {}; NT_TIB n = {}; SIZE_T got; PWSTR name = nullptr;
      if (!q(th, 0, &b, sizeof(b), nullptr) && ReadProcessMemory(h, b.teb, &n, sizeof(n), &got)) {
        MEMORY_BASIC_INFORMATION m = {}; VirtualQueryEx(h, n.StackLimit, &m, sizeof(m));
        GetThreadDescription(th, &name);
        std::printf("%4zu KB of %4zu  %s %lu/%lu %ls\n", (size_t)((char *)n.StackBase - (char *)n.StackLimit) >> 10,
                    (size_t)((char *)n.StackBase - (char *)m.AllocationBase) >> 10, p.szExeFile, p.th32ProcessID, t.th32ThreadID, name ? name : L"");
      }
      CloseHandle(th);
    }
    CloseHandle(h);
  }
}

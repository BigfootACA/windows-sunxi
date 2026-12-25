/* SPDX-License-Identifier: GPL-2.0-or-later */
// Runs a program and prints what the GPU driver says meanwhile, from a
// real-time trace session: nothing is written to the disk. Needs an
// administrator.
//
// usage: g1-tracelive.exe PROGRAM [ARGUMENTS]
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const GUID kProvider = {0x683e834b, 0xe81c, 0x4186, {0x98, 0x17, 0x33, 0x45, 0xf4, 0xde, 0x20, 0x81}};
static const wchar_t kName[] = L"sunxi-tracelive";

static void WINAPI event(PEVENT_RECORD r)
{
    const unsigned char *p = (const unsigned char *)r->UserData;
    if (!IsEqualGUID(r->EventHeader.ProviderId, kProvider)) return;
    std::string line;
    const bool wide = r->UserDataLength > 3 && p[0] && !p[1] && p[2] && !p[3];
    for (unsigned i = 0; i < r->UserDataLength; i += wide ? 2 : 1)
        if (p[i] >= 32 && p[i] < 127) line += (char)p[i];
    if (!line.empty()) std::printf("%s\n", line.c_str());
}

static DWORD WINAPI consume(void *trace)
{
    return ProcessTrace((TRACEHANDLE *)trace, 1, nullptr, nullptr);
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    std::vector<char> mem(sizeof(EVENT_TRACE_PROPERTIES) + 2 * sizeof kName);
    EVENT_TRACE_PROPERTIES *p = (EVENT_TRACE_PROPERTIES *)mem.data();
    const auto reset = [&] {
        std::memset(mem.data(), 0, mem.size());
        p->Wnode.BufferSize = (ULONG)mem.size();
        p->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p->Wnode.ClientContext = 1;
        p->BufferSize = 256;
        p->MinimumBuffers = 16;
        p->MaximumBuffers = 64;
        p->FlushTimer = 1;
        p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    };
    reset();
    ControlTraceW(0, kName, p, EVENT_TRACE_CONTROL_STOP);
    reset();
    TRACEHANDLE session = 0;
    ULONG e = StartTraceW(&session, kName, p);
    if (e) { std::printf("StartTrace: %lu\n", e); return 1; }
    e = EnableTraceEx2(session, &kProvider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, 0xff, ~0ull, 0, 0, nullptr);
    if (e) std::printf("EnableTrace: %lu\n", e);
    EVENT_TRACE_LOGFILEW log = {};
    log.LoggerName = const_cast<wchar_t *>(kName);
    log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    log.EventRecordCallback = event;
    TRACEHANDLE trace = OpenTraceW(&log);
    if (trace == INVALID_PROCESSTRACE_HANDLE) std::printf("OpenTrace: %lu\n", GetLastError());
    HANDLE thread = CreateThread(nullptr, 0, consume, &trace, 0, nullptr);

    std::string cmd;
    for (int i = 1; i < argc; ++i) cmd += std::string(i > 1 ? " \"" : "\"") + argv[i] + "\"";
    STARTUPINFOA si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 60000);
    } else {
        std::printf("cannot start %s: %lu\n", cmd.c_str(), GetLastError());
    }
    reset();
    ControlTraceW(session, nullptr, p, EVENT_TRACE_CONTROL_STOP);       // flushes; ProcessTrace then returns
    if (thread) WaitForSingleObject(thread, 10000);
    CloseTrace(trace);
    return 0;
}

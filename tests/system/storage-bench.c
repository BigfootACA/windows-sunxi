/* SPDX-License-Identifier: GPL-2.0-or-later */
// ARM64 Windows storage baseline. A device is always opened read-only.
// For writes give a directory. Only a new, delete-on-close scratch file is used.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdint.h>
#include <wchar.h>

enum { Block = 4096, Sequential = 1024 * 1024, Depth = 32 };
static DWORD span = 128 * Sequential;
static HANDLE disk, port;
static LARGE_INTEGER freq;
static OVERLAPPED jobs[Depth];
static BYTE *buffers;
static uint32_t seed = 1;
static uint64_t base;

static void fail(const char *where)
{
    fprintf(stderr, "%s failed, win32=%lu\n", where, GetLastError());
    ExitProcess(1);
}

static uint32_t next_random(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static int64_t ticks(void)
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

static void submit(unsigned slot, DWORD size, DWORD offset, BOOL write)
{
    OVERLAPPED *o = &jobs[slot];
    BYTE *data = buffers + slot * Sequential;
    uint64_t position = base + offset;
    ZeroMemory(o, sizeof(*o));
    o->Offset = (DWORD)position;
    o->OffsetHigh = (DWORD)(position >> 32);
    BOOL ok = write ? WriteFile(disk, data, size, NULL, o)
                    : ReadFile(disk, data, size, NULL, o);
    if (!ok && GetLastError() != ERROR_IO_PENDING) fail(write ? "write" : "read");
}

static void measure(BOOL write, BOOL random, unsigned qd, BOOL init,
                    DWORD size, unsigned limit, BOOL fixed)
{
    unsigned submitted = 0, completed = 0;
    seed = 0x9275a77;
    int64_t start = ticks(), end = start;
    unsigned active = 0;
    for (;;) {
        while (submitted < limit && submitted - completed < qd &&
               (init || fixed || end - start < freq.QuadPart * 3)) {
            unsigned slot = 0;
            while (active & (1u << slot)) ++slot;
            active |= 1u << slot;
            unsigned index = random ? next_random() : submitted;
            submit(slot, size, (index % (span / size)) * size, write);
            ++submitted;
        }
        if (submitted == completed) break;
        OVERLAPPED *o;
        ULONG_PTR key;
        DWORD bytes;
        if (!GetQueuedCompletionStatus(port, &bytes, &key, &o, 30000)) fail("completion");
        if (bytes != size) {
            fprintf(stderr, "short I/O %lu of %lu\n", bytes, size);
            ExitProcess(1);
        }
        active &= ~(1u << (o - jobs));
        ++completed;
        end = ticks();
    }
    if (fixed && write) {
        if (!FlushFileBuffers(disk)) fail("flush");
        end = ticks();
    }
    double seconds = (end - start) / (double)freq.QuadPart;
    printf("%s %luK-%s QD%u n=%u %.3fs %.2f MiB/s %.0f IOPS\n",
           init ? "fill" : write ? "write" : "read", size / 1024, random ? "rand" : "seq",
           qd, completed, seconds, completed * (double)size / Sequential / seconds,
           completed / seconds);
    fflush(stdout);
}

static void run(BOOL write, BOOL random, unsigned qd, BOOL init)
{
    DWORD size = random ? Block : Sequential;
    unsigned limit = init ? span / size : (write ? span * 2u : span * 8u) / size;
    measure(write, random, qd, init, size, limit, FALSE);
}

static void adapter_limits(void)
{
    STORAGE_PROPERTY_QUERY query = {StorageAdapterProperty, PropertyStandardQuery};
    STORAGE_ADAPTER_DESCRIPTOR desc = {0};
    DWORD bytes;
    OVERLAPPED o = {0};
    BOOL ok = DeviceIoControl(disk, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                              &desc, sizeof(desc), &bytes, &o);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
        ok = GetOverlappedResult(disk, &o, &bytes, TRUE);
    if (ok && bytes >= (DWORD)FIELD_OFFSET(STORAGE_ADAPTER_DESCRIPTOR, BusType))
        printf("maxTransfer=%lu maxPages=%lu queueing=%u\n",
               desc.MaximumTransferLength, desc.MaximumPhysicalPages, desc.CommandQueueing);
}

int wmain(int argc, wchar_t **argv)
{
    BOOL sweep = argc == 3 && !wcscmp(argv[1], L"sweep");
    BOOL fixed = argc == 3 && !wcscmp(argv[1], L"fixed-file");
    BOOL depths = argc == 3 && !wcscmp(argv[1], L"depth-file");
    if (argc != 3 || (!sweep && !fixed && !depths && wcscmp(argv[1], L"file") && wcscmp(argv[1], L"small-file") &&
                      wcscmp(argv[1], L"read"))) {
        fprintf(stderr, "storage-bench file|small-file|fixed-file|depth-file <directory> | read|sweep <device>\n");
        return 2;
    }
    BOOL scratch = !sweep && wcscmp(argv[1], L"read") != 0;
    if (!wcscmp(argv[1], L"small-file")) span = 16 * Sequential;
    DWORD flags = FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED;
    if (scratch) {
        wchar_t path[MAX_PATH];
        if (swprintf(path, MAX_PATH, L"%ls\\sunxi-bench-%lu.tmp", argv[2],
                     GetCurrentProcessId()) < 0) return 2;
        disk = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0,
                           NULL, CREATE_NEW, flags | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    } else {
        disk = CreateFileW(argv[2], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, flags, NULL);
        base = 512ULL * Sequential;
    }
    if (disk == INVALID_HANDLE_VALUE) fail("open");
    if (sweep) adapter_limits();
    port = CreateIoCompletionPort(disk, NULL, 1, 1);
    if (!port) fail("IOCP");
    QueryPerformanceFrequency(&freq);
    buffers = VirtualAlloc(NULL, Depth * Sequential, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buffers) fail("allocate");
    for (unsigned i = 0; i < Depth * Sequential / sizeof(uint32_t); ++i)
        ((uint32_t *)buffers)[i] = next_random();
    if (scratch) {
        run(TRUE, FALSE, 1, TRUE);
        if (!FlushFileBuffers(disk)) fail("flush");
    }
    if (sweep) {
        for (DWORD size = 64 * 1024; size <= Sequential; size *= 2) {
            measure(FALSE, FALSE, 1, FALSE, size, 2 * span / size, TRUE);
            measure(FALSE, FALSE, 4, FALSE, size, 2 * span / size, TRUE);
        }
        measure(FALSE, TRUE, 1, FALSE, Block, 8192, TRUE);
        measure(FALSE, TRUE, Depth, FALSE, Block, 65536, TRUE);
    } else if (fixed) {
        puts("128 MiB scratch, writes include flush");
        for (int w = 0; w <= 1; ++w) {
            measure(w, FALSE, 1, FALSE, Sequential, 2 * span / Sequential, TRUE);
            measure(w, TRUE, 1, FALSE, Block, 8192, TRUE);
            measure(w, TRUE, Depth, FALSE, Block, 32768, TRUE);
        }
    } else if (depths) {
        /* Same file and offsets, mirrored order to expose drift. */
        static const unsigned depthsToTest[] = {4, 8, 16, 20, 24, 32, 32, 24, 20, 16, 8, 4};
        puts("128 MiB scratch, writes include flush");
        for (unsigned i = 0; i < ARRAYSIZE(depthsToTest); ++i)
            measure(TRUE, TRUE, depthsToTest[i], FALSE, Block, 16384, TRUE);
    } else {
        for (int w = 0; w <= scratch; ++w) {
            run(w, FALSE, 1, FALSE);
            run(w, TRUE, 1, FALSE);
            run(w, TRUE, Depth, FALSE);
            if (w && !FlushFileBuffers(disk)) fail("flush");
        }
    }
    CloseHandle(disk);
    CloseHandle(port);
    VirtualFree(buffers, 0, MEM_RELEASE);
    return 0;
}

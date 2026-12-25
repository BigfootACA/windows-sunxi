// SPDX-License-Identifier: MIT
//
// Encode raw NV12 video on VE2 or run the built-in single-frame test.
//   ve-enc-test -w 1920 -h 1080 -c -i input.nv12 -o output.h264
//   ffmpeg -v error -xerror -i output.h264 -f null -
//
//   aarch64-w64-mingw32-clang -O2 -Wall -Wextra -std=c11 -I../../drivers/sunxi_cedar_ve \
//       -o ve-enc-test.exe ve-enc-test.c -lcfgmgr32

#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>
#include <share.h>
#include <string.h>
#include "sunxi_cedar_ve_enc_ioctl.h"

static HANDLE OpenEnc(void)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC, NULL,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2) {
        return INVALID_HANDLE_VALUE;
    }
    WCHAR *list = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!list) return INVALID_HANDLE_VALUE;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC, NULL, list, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && list[0]) {
        h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    }
    free(list);
    return h;
}

static void Dump(HANDLE h, const char *when)
{
    ULONG w[SUNXI_VE_ENC_DUMP_WORDS];
    DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_DUMP_REGS, NULL, 0, w, sizeof(w), &got, NULL)) {
        printf("dump %s: error %lu\n", when, GetLastError());
        return;
    }
    printf("registers %s:\n", when);
    for (ULONG i = 0; i < got / 4u; i += 4u) {
        printf("  +%03lx: %08lx %08lx %08lx %08lx\n", SUNXI_VE_ENC_DUMP_BASE + i * 4u, w[i], w[i + 1], w[i + 2], w[i + 3]);
    }
}

static ULONG Number(const char *s)
{
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || s == end || *end || *s == '-') {
        fprintf(stderr, "invalid number: %s\n", s);
        exit(2);
    }
    return v;
}

/* Application-side average bitrate feedback for independent IDRs.
 * Use the last picture's size and repay accumulated overshoot over
 * roughly half a second. Bound both the feedback and QP step on cuts. */
static ULONG NextQp(ULONG qp, ULONG frameBytes, double target, double debt, ULONG fps)
{
    double budget = target - debt / (fps * 0.5);
    if (budget < target * 0.5) budget = target * 0.5;
    if (budget > target * 1.5) budget = target * 1.5;
    long step = lround(6.0 * log2(frameBytes / budget));
    if (step > 6) step = 6;
    if (step < -6) step = -6;
    long next = (long)qp + step;
    return next < 0 ? 0u : next > 51 ? 51u : (ULONG)next;
}

/* The file test feeds the DMA pages directly. The gap before UV is part
 * of VE2's internal layout, not part of the raw video file. */
static int ReadMappedFrame(HANDLE src, const SUNXI_VE_ENC_NV12_IN *nv, const SUNXI_VE_ENC_MAP_OUT *map)
{
    UCHAR *base = (UCHAR *)(ULONG_PTR)map->InputVa;
    UCHAR discard[SUNXI_VE_ENC_MAX_STRIDE];
    DWORD got;
    for (ULONG plane = 0; plane < 2; ++plane) {
        UCHAR *p = base + (plane ? map->UvOffset : 0u);
        const ULONG rows = nv->Height >> plane;
        if (nv->Stride == map->Stride) {
            const DWORD bytes = rows * map->Stride;
            if (!ReadFile(src, p, bytes, &got, NULL)) return -1;
            if (!plane && !got) return 0;
            if (got != bytes) return -1;
        } else {
            const DWORD pad = nv->Stride - nv->Width;
            for (ULONG row = 0; row < rows; ++row, p += map->Stride) {
                if (!ReadFile(src, p, nv->Width, &got, NULL)) return -1;
                if (!plane && !row && !got) return 0;
                if (got != nv->Width) return -1;
                if (pad && (!ReadFile(src, discard, pad, &got, NULL) || got != pad)) return -1;
            }
        }
    }
    MemoryBarrier();
    return 1;
}

/* The I/O thread only touches the slot opposite the hardware. Each
 * completed stream is written before its slot is reused two frames later. */
typedef struct {
    HANDLE source, dest, start, done, thread;
    SUNXI_VE_ENC_MAP_OUT slot;
    SUNXI_VE_ENC_NV12_IN layout;
    DWORD pending;
    int rc, stop;
} Pipeline;

static DWORD WINAPI Transfer(LPVOID param)
{
    Pipeline *io = param;
    while (WaitForSingleObject(io->start, INFINITE) == WAIT_OBJECT_0 && !io->stop) {
        DWORD n;
        io->rc = -1;
        if (!io->pending || (WriteFile(io->dest, (void *)(ULONG_PTR)io->slot.BitstreamVa,
                                       io->pending, &n, NULL) && n == io->pending))
            io->rc = ReadMappedFrame(io->source, &io->layout, &io->slot);
        SetEvent(io->done);
    }
    return 0;
}

static void FinishTransfers(Pipeline *io)
{
    if (io->thread) {
        io->stop = 1;
        SetEvent(io->start);
        WaitForSingleObject(io->thread, INFINITE);
        CloseHandle(io->thread);
    }
    if (io->start) CloseHandle(io->start);
    if (io->done) CloseHandle(io->done);
}

/* Hardware regression: stale IDs, protection and cleanup on last close. */
static int TestMappings(void)
{
    DWORD got;
    HANDLE h = OpenEnc();
    SUNXI_VE_ENC_MAP_IN dims = {318, 178};
    SUNXI_VE_ENC_MAP_OUT map, other;
    SUNXI_VE_ENC_NV12_OUT out;
    SUNXI_VE_ENC_TEST_IDR_IN pattern = {64, 64, 26, 0, 0, 0, 0};
    SUNXI_VE_ENC_SUBMIT_IN sub = {0, 26, 1, 0, 0};
#define CHECK_MAP(cond) do { if (!(cond)) { fprintf(stderr, "mapping test failed line %d, error %lu\n", \
    __LINE__, GetLastError()); goto failed; } } while (0)
    CHECK_MAP(h != INVALID_HANDLE_VALUE);
    CHECK_MAP(!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_MAP, &dims, sizeof(dims), &other, sizeof(other)-1, &got, NULL));
    for (unsigned i = 0; i < 5; ++i) {
        CHECK_MAP(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_MAP, &dims, sizeof(dims), &map, sizeof(map), &got, NULL));
        CHECK_MAP(got == sizeof(map) && map.Stride == 320 && map.UvOffset == 61440 && map.InputBytes == 92160);
        CHECK_MAP(!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_MAP, &dims, sizeof(dims), &other, sizeof(other), &got, NULL));
        CHECK_MAP(!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_TEST_IDR, &pattern, sizeof(pattern), &out, sizeof(out), &got, NULL));
        CHECK_MAP(!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_SUBMIT, &sub, sizeof(sub), &out, sizeof(out), &got, NULL));
        sub.MappingId = map.MappingId;
        BYTE *src = (BYTE *)(ULONG_PTR)map.InputVa;
        const BYTE *bs = (const BYTE *)(ULONG_PTR)map.BitstreamVa;
        MEMORY_BASIC_INFORMATION input, stream;
        CHECK_MAP(VirtualQuery(src, &input, sizeof(input)) && VirtualQuery(bs, &stream, sizeof(stream)));
        CHECK_MAP((input.Protect & 255) == PAGE_READWRITE && (stream.Protect & 255) == PAGE_READONLY);
        CHECK_MAP(!src[0] && !bs[0]);
        memset(src, 0x80, map.InputBytes);
        MemoryBarrier();
        CHECK_MAP(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_SUBMIT, &sub, sizeof(sub), &out, sizeof(out), &got, NULL));
        CHECK_MAP(got == sizeof(out) && !out.Status && out.BitstreamBytes > out.HeaderBytes && bs[4] == 0x67);
        if (i % 2) {
            CHECK_MAP(CloseHandle(h));
            h = INVALID_HANDLE_VALUE;
        } else {
            CHECK_MAP(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_UNMAP, NULL, 0, NULL, 0, &got, NULL));
        }
        CHECK_MAP(VirtualQuery(src, &input, sizeof(input)) && VirtualQuery(bs, &stream, sizeof(stream)));
        CHECK_MAP(input.State == MEM_FREE && stream.State == MEM_FREE);
        if (h == INVALID_HANDLE_VALUE) {
            h = OpenEnc();
            CHECK_MAP(h != INVALID_HANDLE_VALUE);
        }
    }
#undef CHECK_MAP
    CloseHandle(h);
    puts("VE2 mapped input/output: PASS");
    return 0;
failed:
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return 1;
}

/* Reopen after explicit unmap and last close. Dirty both inputs with
 * distinct patterns and make the engine write to each stream slot. */
static int TestUhdPool(int mapOnly)
{
    static const BYTE zeros[4096];
    SUNXI_VE_ENC_MAP_IN dims = {3840, 2160};
    SUNXI_VE_ENC_MAP_OUT pair[2];
    ULONGLONG prev[2] = {0, 0};
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD got;
#define POOL_CHECK(c) do { if (!(c)) { fprintf(stderr, "pool test failed line %d, error %lu\n", \
    __LINE__, GetLastError()); goto failed; } } while (0)
    for (unsigned n = 0; n < (mapOnly ? 1u : 3u); n++) {
        h = OpenEnc();
        POOL_CHECK(h != INVALID_HANDLE_VALUE);
        POOL_CHECK(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_MAP_PAIR, &dims, sizeof(dims),
                                   pair, sizeof(pair), &got, NULL));
        POOL_CHECK(got == sizeof(pair) && pair[0].MappingId != pair[1].MappingId);
        for (unsigned i = 0; i < 2; ++i) {
            SUNXI_VE_ENC_MAP_OUT *m = &pair[i];
            BYTE *src = (BYTE *)(ULONG_PTR)m->InputVa;
            const BYTE *bs = (const BYTE *)(ULONG_PTR)m->BitstreamVa;
            MEMORY_BASIC_INFORMATION mi, mo;
            POOL_CHECK(m->MappingId && m->InputBytes == 3840u*2160u*3u/2u &&
                       m->BitstreamCapacity == SUNXI_VE_ENC_MAX_BITSTREAM);
            POOL_CHECK(VirtualQuery(src, &mi, sizeof(mi)) && VirtualQuery(bs, &mo, sizeof(mo)));
            POOL_CHECK((mi.Protect & 255) == PAGE_READWRITE && (mo.Protect & 255) == PAGE_READONLY);
            for (DWORD k = 0; k < m->InputBytes; k += sizeof(zeros))
                POOL_CHECK(!memcmp(src + k, zeros, min(sizeof(zeros), m->InputBytes - k)));
            for (DWORD k = 0; k < m->BitstreamCapacity; k += sizeof(zeros))
                POOL_CHECK(!memcmp(bs + k, zeros, min(sizeof(zeros), m->BitstreamCapacity - k)));
            SUNXI_VE_ENC_SUBMIT_IN sub = {prev[i], 26, 1, 0, 0};
            SUNXI_VE_ENC_NV12_OUT out;
            POOL_CHECK(!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_SUBMIT, &sub, sizeof(sub),
                                        &out, sizeof(out), &got, NULL));
            memset(src, 0x40 + n*2 + i, m->InputBytes);
            MemoryBarrier();
            sub.MappingId = prev[i] = m->MappingId;
            if (mapOnly) {
                /* SUBMIT returns encoder status in the output structure. */
                POOL_CHECK(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_SUBMIT, &sub, sizeof(sub),
                                           &out, sizeof(out), &got, NULL));
                POOL_CHECK(got == sizeof(out) && (ULONG)out.Status == 0xC00000A3u && !out.BitstreamBytes);
                continue;
            }
            POOL_CHECK(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_SUBMIT, &sub, sizeof(sub),
                                       &out, sizeof(out), &got, NULL));
            POOL_CHECK(got == sizeof(out) && !out.Status && out.BitstreamBytes > out.HeaderBytes && bs[4] == 0x67);
        }
        if (!(n & 1))
            POOL_CHECK(DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_UNMAP, NULL, 0, NULL, 0, &got, NULL));
        POOL_CHECK(CloseHandle(h));
        h = INVALID_HANDLE_VALUE;
    }
#undef POOL_CHECK
    puts(mapOnly ? "VE2 map-only: PASS, both slots clean and encoding blocked" :
                   "VE2 UHD pair: PASS, three sessions and six clean input/output pairs");
    return 0;
failed:
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return 1;
}

static void PrintClock(HANDLE h)
{
    SUNXI_VE_ENC_CLOCK_OUT c;
    DWORD got;
    if (DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_QUERY_CLOCK, NULL, 0, &c, sizeof(c), &got, NULL) && got == sizeof(c))
        printf("VE2 MHz current %lu last %lu cap %lu auto %lu idle %lu ms changes %lu errors %lu frames 200/300/600 %lu/%lu/%lu\n",
               c.CurrentMHz, c.LastFrameMHz, c.MaxMHz, c.Enabled, c.IdleMs, c.Changes, c.Errors,
               c.Frames200, c.Frames300, c.Frames600);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "-test-map")) return TestMappings();
    if (argc == 2 && !strcmp(argv[1], "-test-uhd-pool")) return TestUhdPool(0);
    if (argc == 2 && !strcmp(argv[1], "-test-map-only")) return TestUhdPool(1);
    SUNXI_VE_ENC_TEST_IDR_IN in = { 1280, 720, 26, 0, SUNXI_VE_ENC_PATTERN_BARS, 0, 0 };
    const char *outPath = NULL;
    const char *inputPath = NULL;
    ULONG pitch = 0, flags = 0, kbps = 0, fps = 30, gop = 1;
    int dump = 0, queryOnly = 0, buffered = 0, pair = 0;
    setvbuf(stdout, NULL, _IONBF, 0);   /* a hung picture must not take the earlier lines with it */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-w") && i + 1 < argc) in.Width = Number(argv[++i]);
        else if (!strcmp(argv[i], "-h") && i + 1 < argc) in.Height = Number(argv[++i]);
        else if (!strcmp(argv[i], "-q") && i + 1 < argc) in.Qp = Number(argv[++i]);
        else if (!strcmp(argv[i], "-pair")) pair = 1;
        else if (!strcmp(argv[i], "-buffered")) buffered = 1;
        else if (!strcmp(argv[i], "-c")) in.Cabac = 1;
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) inputPath = argv[++i];
        else if (!strcmp(argv[i], "-stride") && i + 1 < argc) pitch = Number(argv[++i]);
        else if (!strcmp(argv[i], "-kbps") && i + 1 < argc) {
            kbps = Number(argv[++i]);
            if (!kbps || kbps > 1000000u) return 2;
        }
        else if (!strcmp(argv[i], "-fps") && i + 1 < argc) fps = Number(argv[++i]);
        else if (!strcmp(argv[i], "-gop") && i + 1 < argc) gop = Number(argv[++i]);
        else if (!strcmp(argv[i], "-high")) flags |= SUNXI_VE_ENC_NV12_HIGH_PROFILE;
        else if (!strcmp(argv[i], "-scan")) flags |= SUNXI_VE_ENC_SCAN_RESERVE;
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "gradient") && strcmp(argv[i], "bars")) return 2;
            in.Pattern = !strcmp(argv[i], "gradient") ? SUNXI_VE_ENC_PATTERN_GRADIENT : SUNXI_VE_ENC_PATTERN_BARS;
        }
        else if (!strcmp(argv[i], "-d")) dump = 1;
        else if (!strcmp(argv[i], "-jpeg")) in.Flags |= SUNXI_VE_ENC_TEST_JPEG;
        else if (!strcmp(argv[i], "-hevc")) {
            in.Flags |= SUNXI_VE_ENC_TEST_HEVC;
            in.Cabac = 1;
        }
        else if (!strcmp(argv[i], "-s")) in.Flags |= SUNXI_VE_ENC_TEST_HEADERS_ONLY;
        else if (!strcmp(argv[i], "-n")) queryOnly = 1;
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) outPath = argv[++i];
        else {
            fprintf(stderr, "usage: ve-enc-test [-hevc] [-w W] [-h H] [-q QP] [-c] [-i file.nv12 [-stride bytes] [-high] [-gop N] [-scan] [-buffered|-pair] [-kbps N [-fps N]] | -p bars|gradient] [-d] [-s] [-n] [-o out.h264]\n"
                            "  -jpeg -q 1..100 [-p bars|gradient | -i file.nv12 [-buffered|-pair]] -o output.mjpg\n"
                            "  -test-map checks mapped I/O on the device\n"
                            "  -d dump the registers, -s SPS + PPS only (no picture), -n query (and -d) only\n");
            return 2;
        }
    }

    const int jpeg = (in.Flags & SUNXI_VE_ENC_TEST_JPEG) != 0;
    if (jpeg) {
        if (in.Flags != SUNXI_VE_ENC_TEST_JPEG || in.Cabac || !in.Qp || flags || kbps || gop != 1 ||
            (!inputPath && (in.Width > 1920u || in.Height > 1088u))) return 2;
        if (inputPath) {
            in.Flags = 0;
            flags = SUNXI_VE_ENC_JPEG;
        }
    }
    if (inputPath && (in.Flags & SUNXI_VE_ENC_TEST_HEVC)) {
        in.Flags &= ~SUNXI_VE_ENC_TEST_HEVC;
        flags |= SUNXI_VE_ENC_HEVC;
    }
    if (!outPath) outPath = jpeg ? (inputPath ? "ve-enc.mjpg" : "ve-enc.jpg") : "ve-enc.h264";
    HANDLE h = OpenEnc();
    if (h == INVALID_HANDLE_VALUE) { printf("no VE2 encoder device (ACPI\\RADXA901 on sunxi_cedar_ve)\n"); return 1; }

    SUNXI_VE_ENC_QUERY_OUT q;
    DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_QUERY, NULL, 0, &q, sizeof(q), &got, NULL)) {
        printf("query: error %lu\n", GetLastError());
        return 1;
    }
    printf("abi %lu  ip 0x%08lx  top0 0x%08lx  window 0x%lx  encoded %lu  faults %lu\n",
           q.Abi, q.IpVersion, q.Top0, q.RegBytes, q.Encoded, q.Faults);
    const int mapped = inputPath && !buffered;
    if (jpeg && q.Abi < 13u) { puts("JPEG requires ABI 13"); return 2; }
    if (!gop || (gop>1 && (!inputPath || q.Abi<7))) { puts("GOP requires ABI 7 and raw NV12"); return 2; }
    if (pair && (!mapped || q.Abi < 5)) { puts("-pair requires mapped input and ABI 5"); return 2; }
    if (!queryOnly && q.Abi < (mapped ? 4u : inputPath ? 3u : 2u)) { printf("driver abi %lu, tool abi %u\n", q.Abi, SUNXI_VE_ENC_IOCTL_ABI); return 1; }
    if (dump) Dump(h, "before");
    if (queryOnly) { PrintClock(h); CloseHandle(h); return 0; }

    if (!pitch) pitch = in.Width;
    if (in.Width < 16 || in.Height < 16 || ((in.Width | in.Height) & 1u) ||
        in.Width > SUNXI_VE_ENC_MAX_WIDTH || in.Height > SUNXI_VE_ENC_MAX_HEIGHT ||
        pitch < in.Width || pitch > SUNXI_VE_ENC_MAX_STRIDE || in.Qp > (jpeg ? 100u : 51u) ||
        !fps || fps > 240u || (kbps && !inputPath) || (inputPath && in.Flags) || (!inputPath && (flags || pitch != in.Width))) {
        fprintf(stderr, "invalid dimensions, stride, QP or mode\n");
        return 2;
    }
    SUNXI_VE_ENC_NV12_IN nv = { in.Width, in.Height, pitch, pitch * (in.Height + in.Height / 2u),
                                in.Qp, in.Cabac, flags };
    SUNXI_VE_ENC_MAP_OUT map = {0}, slots[2] = {0};
    Pipeline io = {0};
    SUNXI_VE_ENC_SUBMIT_IN submit = {0, nv.Qp, nv.Cabac, nv.Flags, 0};
    const DWORD outBytes = mapped ? (DWORD)sizeof(SUNXI_VE_ENC_NV12_OUT) : sizeof(SUNXI_VE_ENC_NV12_OUT) +
                           (inputPath ? SUNXI_VE_ENC_MAX_BITSTREAM : SUNXI_VE_ENC_TEST_MAX_BITSTREAM);
    const DWORD inBytes = mapped ? (DWORD)sizeof(submit) : inputPath ? (DWORD)sizeof(nv) + nv.FrameBytes : (DWORD)sizeof(in);
    const DWORD code = mapped ? IOCTL_SUNXI_VE_ENC_SUBMIT : inputPath ? IOCTL_SUNXI_VE_ENC_ENCODE_NV12 : IOCTL_SUNXI_VE_ENC_TEST_IDR;
    /* METHOD_BUFFERED allocates the larger of input and output. Avoid an
     * 8 MiB system allocation for every small frame. IDRs have no reference
     * state, so a short output can be retried once at full capacity. */
    DWORD requestOut = !mapped && inputPath && inBytes < outBytes ? inBytes : outBytes;
    SUNXI_VE_ENC_NV12_OUT o;
    UCHAR *req = mapped ? (UCHAR *)&submit : (UCHAR *)malloc(inBytes);
    UCHAR *buf = mapped ? (UCHAR *)&o : (UCHAR *)malloc(outBytes);
    if (!req || !buf) return 1;
    FILE *src = NULL;
    HANDLE dest = INVALID_HANDLE_VALUE;
    HANDLE raw = INVALID_HANDLE_VALUE;
    int result = 1;
    if (mapped) {
        raw = CreateFileA(inputPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (raw == INVALID_HANDLE_VALUE) { fprintf(stderr, "open input: %lu\n", GetLastError()); goto done; }
        const SUNXI_VE_ENC_MAP_IN dims = {nv.Width, nv.Height};
        DWORD size = pair ? sizeof(slots) : sizeof(map);
        const DWORD mapCode = jpeg && pair && q.Abi>=16u ? IOCTL_SUNXI_VE_ENC_JPEG_PAIR :
                              pair ? IOCTL_SUNXI_VE_ENC_MAP_PAIR : IOCTL_SUNXI_VE_ENC_MAP;
        if (!DeviceIoControl(h, mapCode,
                             (void *)&dims, sizeof(dims), slots, size, &got, NULL)) {
            fprintf(stderr, "map: %lu\n", GetLastError());
            goto done;
        }
        for (int k = pair; k >= 0; --k) {
            map = slots[k];
            if (got != size || !map.MappingId || !map.InputVa || !map.BitstreamVa ||
                map.Stride != ((nv.Width + 15u) & ~15u) || map.UvOffset != map.Stride * ((nv.Height + 15u) & ~15u) ||
                map.InputBytes < map.UvOffset + map.Stride * (nv.Height / 2u) ||
                map.BitstreamCapacity > SUNXI_VE_ENC_MAX_BITSTREAM) goto done;
        }
        if (pair) {
            if (slots[0].MappingId == slots[1].MappingId || slots[0].InputVa == slots[1].InputVa ||
                slots[0].BitstreamVa == slots[1].BitstreamVa) goto done;
            io.layout = nv;
            io.source = raw;
            io.start = CreateEvent(NULL,FALSE,FALSE,NULL);
            io.done = CreateEvent(NULL,FALSE,FALSE,NULL);
            if (!io.start || !io.done || !(io.thread=CreateThread(NULL,0,Transfer,&io,0,NULL))) goto done;
        }
        submit.MappingId = map.MappingId;
        printf("mapped NV12 stride %lu UV offset %lu, IOCTL %lu in / %lu out bytes\n",
               map.Stride, map.UvOffset, inBytes, outBytes);
    } else if (inputPath) {
        src = _fsopen(inputPath, "rb", _SH_DENYWR);
        if (!src) { perror(inputPath); goto done; }
        memcpy(req, &nv, sizeof(nv));
    } else memcpy(req, &in, sizeof(in));

    LARGE_INTEGER freq, start, end;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    unsigned long long frames = 0, total = 0, us = 0, ticks = 0;
    const double target = kbps * 125.0 / fps;
    double debt = 0;
    do {
        if (gop>1) {
            nv.Flags = flags | (frames%gop ? SUNXI_VE_ENC_P_FRAME : SUNXI_VE_ENC_GOP_START);
            submit.Flags = nv.Flags;
            if (!mapped) memcpy(req,&nv,sizeof(nv));
        }
        if (mapped) {
            map = slots[pair ? frames & 1 : 0];
            submit.MappingId = map.MappingId;
            int rc = pair && frames ? io.rc : ReadMappedFrame(raw, &nv, &map);
            if (!rc && frames) break;
            if (rc <= 0) { fprintf(stderr, "frame %llu incomplete\n", frames); goto done; }
            if (pair) {
                io.slot = slots[(frames+1)&1];
                io.dest = dest;
                if (!SetEvent(io.start)) goto done;
            }
            submit.Qp = nv.Qp;
        } else if (src) {
            size_t n = fread(req + sizeof(nv), 1, nv.FrameBytes, src);
            if (!n && feof(src) && !ferror(src) && frames) break;
            if (n != nv.FrameBytes) {
                fprintf(stderr, "frame %llu: expected %lu input bytes, got %zu\n", frames, nv.FrameBytes, n);
                goto done;
            }
        }
        LARGE_INTEGER before, after;
        QueryPerformanceCounter(&before);
retry:
        if (!DeviceIoControl(h, code, req, inBytes, buf, requestOut, &got, NULL)) {
            fprintf(stderr, "frame %llu: DeviceIoControl error %lu\n", frames, GetLastError());
            goto done;
        }
        if (got < sizeof(o) || got > requestOut) goto done;
        if (!mapped) memcpy(&o, buf, sizeof(o));
        if ((ULONG)o.Status == 0xC0000023u && requestOut < outBytes) {
            requestOut = outBytes;
            goto retry;
        }
        QueryPerformanceCounter(&after);
        ticks += after.QuadPart - before.QuadPart;
        if (!frames || o.Status)
            printf("%lux%lu %s %lu %s: status 0x%08lx irq 0x%lx avc_status 0x%08lx len_bits %lu headers %lu bytes %lu %lu us\n",
                   in.Width, in.Height, jpeg ? "quality" : "qp", nv.Qp, jpeg ? "JPEG" : in.Cabac ? "CABAC" : "CAVLC", (ULONG)o.Status, o.IrqStatus, o.AvcStatus,
                   o.LenBits, o.HeaderBytes, o.BitstreamBytes, o.ElapsedUs);
        if (o.Status || !o.BitstreamBytes || (mapped ? (got != sizeof(o) || o.BitstreamBytes > map.BitstreamCapacity) : o.BitstreamBytes != got - sizeof(o))) {
            fprintf(stderr, "frame %llu failed\n", frames);
            goto done;
        }
        if (dest == INVALID_HANDLE_VALUE)
            dest = CreateFileA(outPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        const UCHAR *stream = mapped ? (const UCHAR *)(ULONG_PTR)map.BitstreamVa : buf + sizeof(o);
        if (pair) {
            if (WaitForSingleObject(io.done,INFINITE) != WAIT_OBJECT_0 || io.rc < 0) {
                fprintf(stderr, "I/O failure or partial frame after %llu\n",frames);
                goto done;
            }
            io.pending = o.BitstreamBytes;
        }
        DWORD written = 0;
        if (dest == INVALID_HANDLE_VALUE || ((!pair || !io.rc) &&
            (!WriteFile(dest, stream, o.BitstreamBytes, &written, NULL) || written != o.BitstreamBytes))) {
            fprintf(stderr, "write %s failed: %lu\n", outPath, GetLastError());
            goto done;
        }
        ++frames;
        total += o.BitstreamBytes;
        us += o.ElapsedUs;
        if (kbps) {
            const double limit = target * fps;
            debt += o.BitstreamBytes - target;
            if (debt > limit) debt = limit;
            if (debt < -limit) debt = -limit;
            nv.Qp = NextQp(nv.Qp, o.BitstreamBytes, target, debt, fps);
            if (!mapped) memcpy(req, &nv, sizeof(nv));
        }
    } while (src || mapped);
    QueryPerformanceCounter(&end);
    printf("wrote %s: %llu frames, %llu bytes, %.2f fps incl. file I/O, %.2f fps IOCTL, %.1f us/frame on engine\n",
           outPath, frames, total, (double)frames * freq.QuadPart / (end.QuadPart - start.QuadPart),
           (double)frames * freq.QuadPart / ticks, (double)us / frames);
    PrintClock(h);
    if (kbps) printf("target %lu kbps at %lu fps, actual %.1f kbps\n",
                     kbps, fps, (double)total * fps / (125.0 * frames));
    result = 0;
done:
    FinishTransfers(&io);
    if (map.MappingId && !DeviceIoControl(h, IOCTL_SUNXI_VE_ENC_UNMAP, NULL, 0, NULL, 0, &got, NULL)) {
        fprintf(stderr, "unmap: %lu\n", GetLastError());
        result = 1;
    }
    if (raw != INVALID_HANDLE_VALUE) CloseHandle(raw);
    if (dump) Dump(h, "after");
    if (src) fclose(src);
    if (dest != INVALID_HANDLE_VALUE && !CloseHandle(dest)) result = 1;
    if (!mapped) { free(req); free(buf); }
    CloseHandle(h);
    return result;
}

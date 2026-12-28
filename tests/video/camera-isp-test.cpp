// SPDX-License-Identifier: GPL-2.0-or-later
// Native IMX214 Media Foundation capture. Never saves frames or opens another camera.
// cl /std:c++17 /EHsc /O2 camera-isp-test.cpp
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <strmif.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "cfgmgr32.lib")

using Microsoft::WRL::ComPtr;

struct Mode { UINT32 w, h, fps; const char *name; };
static constexpr Mode modes[] = {
    {1920, 1080, 30, "1080p30"}, {1920, 1080, 60, "1080p60"},
    {1280, 720, 30, "720p30"}, {3840, 2160, 30, "4k"}
};

// The parent counts the DMA bytes before AVStream conversion. A software
// fallback thus cannot be mistaken for a successful hardware ISP test.
struct DmaStats { ULONG streaming, captured, dropped, overflow, bytes; };
static HANDLE OpenVin(bool pattern)
{
    GUID guid = {0xc930f101, 0x9300, 0x4e12, {0x8b,0x93,0x55,0x72,0,0,9,0x30}};
    ULONG count = 0;
    if (CM_Get_Device_Interface_List_SizeW(&count, &guid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT)
        != CR_SUCCESS || count < 2) return INVALID_HANDLE_VALUE;
    std::vector<wchar_t> path(count);
    if (CM_Get_Device_Interface_ListW(&guid, nullptr, path.data(), count, CM_GET_DEVICE_INTERFACE_LIST_PRESENT)
        != CR_SUCCESS || !path[0] || path[wcslen(path.data()) + 1]) return INVALID_HANDLE_VALUE;
    return CreateFileW(path.data(), GENERIC_READ | (pattern ? GENERIC_WRITE : 0u), FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING, 0, nullptr);
}

static bool Stats(HANDLE h, DmaStats& s)
{
    DWORD n = 0;
    return DeviceIoControl(h, CTL_CODE(0x802Bu, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS), nullptr, 0,
                           &s, sizeof(s), &n, nullptr) && n == sizeof(s);
}

static ULONGLONG Ticks(FILETIME f)
{
    return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime;
}
struct Clock {
    FILETIME idle{}, kernel{}, user{};
    LARGE_INTEGER t{};
    bool snap() { return GetSystemTimes(&idle, &kernel, &user) && QueryPerformanceCounter(&t); }
    double busy(const Clock& prev) const
    {
        const auto total = Ticks(kernel) - Ticks(prev.kernel) + Ticks(user) - Ticks(prev.user);
        return total ? 100.0 * (1.0 - double(Ticks(idle) - Ticks(prev.idle)) / double(total)) : -1.;
    }
};

struct Meter {
    double y = 0, stdev = 0, u = 0, v = 0, chroma = 0, clipped = 0;
    int frames = 0;
    unsigned interlaced = 0, discontinuities = 0, durationCount = 0;
    LONGLONG durationSum = 0;
    bool inspectBlack = false, timingOnly = false;
    unsigned badFrames = 0;
    void checkBlack(const BYTE *data, const BYTE *uv, Mode m, UINT32 stride)
    {
        // The sensor's solid RAW10 code 64 should become limited-range black,
        // even at the edges. Log only error counts and extents, never pixels.
        for (UINT32 plane = 0; plane < 2; ++plane) {
            const UINT32 h = plane ? m.h / 2 : m.h;
            const int expected = plane ? 128 : 16;
            UINT32 minX = m.w, minY = h, maxX = 0, maxY = 0, count = 0;
            UINT32 horizontal[8]{}, vertical[8]{};
            for (UINT32 row = 0; row < h; ++row) {
                const BYTE *p = (plane ? uv : data) + size_t(row) * stride;
                for (UINT32 x = 0; x < m.w; ++x) {
                    if (std::abs(int(p[x]) - expected) <= 2) continue;
                    minX = std::min(x, minX); minY = std::min(row, minY);
                    maxX = std::max(x, maxX); maxY = std::max(row, maxY);
                    ++horizontal[x * 8 / m.w];
                    ++vertical[row * 8 / h];
                    ++count;
                }
            }
            if (count) {
                ++badFrames;
                if (frames < 3) {
                    std::printf("black %s frame=%d stride=%u mismatches=%u x=%u..%u y=%u..%u colBins=",
                                plane ? "UV" : "Y", frames, stride, count, minX, maxX, minY, maxY);
                    for (auto bin : horizontal) std::printf(" %u", bin);
                    std::printf(" rowBins=");
                    for (auto bin : vertical) std::printf(" %u", bin);
                    std::printf("\n");
                }
            }
        }
    }
    bool add(IMFSample *sample, Mode m, UINT32 stride)
    {
        interlaced += MFGetAttributeUINT32(sample, MFSampleExtension_Interlaced, FALSE) != 0;
        discontinuities += MFGetAttributeUINT32(sample, MFSampleExtension_Discontinuity, FALSE) != 0;
        LONGLONG duration = 0;
        if (SUCCEEDED(sample->GetSampleDuration(&duration)) && duration > 0 && duration < 10000000) {
            ++durationCount;
            durationSum += duration;
        }
        if (timingOnly) {
            DWORD bytes = 0;
            if (FAILED(sample->GetTotalLength(&bytes)) || stride < m.w ||
                UINT64(stride) * m.h * 3 / 2 > bytes) return false;
            ++frames;
            return true;
        }
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
        BYTE *data = nullptr;
        DWORD bytes = 0;
        if (FAILED(buffer->Lock(&data, nullptr, &bytes))) return false;
        if (stride < m.w || static_cast<UINT64>(stride) * m.h * 3 / 2 > bytes) {
            buffer->Unlock();
            return false;
        }
        const BYTE *uv = data + (size_t)stride * m.h;
        if (inspectBlack) checkBlack(data, uv, m, stride);
        unsigned n = 0, nearWhite = 0;
        double l = 0, l2 = 0, cb = 0, cr = 0, mag = 0;
        for (UINT32 row = 4; row < m.h; row += 10) {
            const BYTE *p = data + (size_t)row * stride;
            const BYTE *c = uv + (size_t)(row / 2) * stride;
            for (UINT32 x = 4; x + 1 < m.w; x += 10) {
                l += p[x]; l2 += p[x] * p[x];
                nearWhite += p[x] >= 230;
                cb += c[x]; cr += c[x + 1];
                mag += abs(int(c[x]) - 128) + abs(int(c[x + 1]) - 128);
                ++n;
            }
        }
        buffer->Unlock();
        l /= n;
        y += l; stdev += std::sqrt(std::max(0., l2 / n - l * l));
        u += cb / n; v += cr / n; chroma += mag / n; clipped += 100. * nearWhite / n;
        ++frames;
        return true;
    }
    void print() const
    {
        if (timingOnly) return;
        std::printf(" Y=%.2f sd=%.2f U=%.2f V=%.2f chroma=%.2f clip=%.2f%%",
                    y / frames, stdev / frames, u / frames, v / frames, chroma / frames, clipped / frames);
    }
};

struct Capture {
    ComPtr<IMFMediaSource> src;
    ComPtr<IMFSourceReader> reader;
    Mode mode;
    UINT32 stride = 0;
    HANDLE vin = INVALID_HANDLE_VALUE;
    explicit Capture(Mode m) : mode(m) {}
    ~Capture()
    {
        if (vin != INVALID_HANDLE_VALUE) CloseHandle(vin);
        reader.Reset();
        if (src) src->Shutdown();
    }

    bool open(IMFActivate *activation, bool pattern, bool lowLatency)
    {
        if (FAILED(activation->ActivateObject(IID_PPV_ARGS(&src)))) return false;
        ComPtr<IMFAttributes> attr;
        if (FAILED(MFCreateAttributes(&attr, 2)) || FAILED(attr->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE)) ||
            (lowLatency && FAILED(attr->SetUINT32(MF_LOW_LATENCY, TRUE))) ||
            FAILED(MFCreateSourceReaderFromMediaSource(src.Get(), attr.Get(), &reader))) return false;
        for (DWORD i = 0; ; ++i) {
            ComPtr<IMFMediaType> mt;
            if (FAILED(reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &mt))) return false;
            GUID sub{};
            UINT32 w = 0, h = 0, fn = 0, fd = 0;
            if (FAILED(mt->GetGUID(MF_MT_SUBTYPE, &sub)) || sub != MFVideoFormat_NV12 ||
                FAILED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h)) ||
                FAILED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fn, &fd)) ||
                w != mode.w || h != mode.h || !fd || fn / fd != mode.fps) continue;
            if (FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get()))) return false;
            if (FAILED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) stride = w;
            vin = OpenVin(pattern);
            if (vin == INVALID_HANDLE_VALUE) std::printf("VIN open failed error=%lu\n", GetLastError());
            return vin != INVALID_HANDLE_VALUE;
        }
    }

    bool sample(LONGLONG& pts, Meter *meter)
    {
        for (int i = 0; i < 8; ++i) {
            DWORD flags = 0;
            ComPtr<IMFSample> frame;
            HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &pts, &frame);
            if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM |
                                         MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))) {
                std::printf("ReadSample hr=%08lx flags=%lx\n", (ULONG)hr, flags);
                return false;
            }
            if (frame) return !meter || meter->add(frame.Get(), mode, stride);
        }
        return false;
    }

    void diag()
    {
        ULONG d[38]{};
        DWORD n = 0;
        if (DeviceIoControl(vin, CTL_CODE(0x802Bu, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS), nullptr, 0,
                            d, sizeof(d), &n, nullptr) && n == sizeof(d))
            std::printf("diag isp=%lx max=%lux%lu features=%lx int=%lx inter=%lx/%lx/%lx vipp=%lx features=%lx int=%lx hw=%lu iommu=%lu mipi=%lx parser=%lx/%lx/%lx dma=%lx\n",
                d[27], d[28]&65535, d[28]>>16, d[29], d[30], d[31], d[32], d[33], d[34], d[35], d[36], d[37], d[5], d[14], d[17], d[18], d[19], d[24]);
    }

    bool measure(const char *label, int count, int warm, int expectedHw, Meter& meter)
    {
        LONGLONG pts = 0;
        for (int j = 0; j < warm; ++j) if (!sample(pts, nullptr)) return false;
        DmaStats before{}, after{};
        Clock start, end;
        LARGE_INTEGER frequency{};
        if (!Stats(vin, before) || !before.streaming || !QueryPerformanceFrequency(&frequency) ||
            !start.snap()) {
            std::printf("VIN stats unavailable error=%lu streaming=%lu\n", GetLastError(), before.streaming);
            return false;
        }
        // 4K is negotiated at 30 fps, but the IMX214 VTS is 3130 x 15.65 us.
        const double periodMs = mode.w == 3840 ? 3130. * .01565 : 1000. / mode.fps;
        const LONGLONG first = pts;
        std::vector<double> intervals(size_t(count), 0.);
        int nonMonotonic = 0, gaps = 0;
        double longestRead = 0., minLag = 0., maxLag = 0.;
        LARGE_INTEGER previous = start.t;
        for (int j = 0; j < count; ++j) {
            const LONGLONG last = pts;
            if (!sample(pts, &meter)) return false;
            const double elapsed = double(pts - last) / 1e4;
            intervals[size_t(j)] = elapsed;
            if (elapsed > periodMs * 1.5) ++gaps;
            nonMonotonic += pts <= last;
            LARGE_INTEGER now{};
            if (!QueryPerformanceCounter(&now)) return false;
            const double elapsedWall = double(now.QuadPart - start.t.QuadPart) * 1000. / frequency.QuadPart;
            const double lag = elapsedWall - double(pts - first) / 1e4;
            longestRead = std::max(longestRead, double(now.QuadPart - previous.QuadPart) * 1000. / frequency.QuadPart);
            minLag = std::min(minLag, lag);
            maxLag = std::max(maxLag, lag);
            previous = now;
        }
        if (!end.snap() || !Stats(vin, after) || !after.streaming || pts <= first || end.t.QuadPart <= start.t.QuadPart)
            return false;
        std::sort(intervals.begin(), intervals.end());
        const double p99 = intervals[(intervals.size() * 99 - 1) / 100];
        const DWORD nv12 = mode.w * mode.h * 3 / 2;
        const DWORD raw = (mode.w == 1280 ? 1920 * 1080 : mode.w * mode.h) * 2;
        const int hw = after.bytes == nv12 ? 1 : after.bytes == raw ? 0 : -1;
        const auto drops = after.dropped - before.dropped;
        const auto overflow = after.overflow - before.overflow;
        const auto dma = after.captured - before.captured;
        std::printf("%s %s hw=%d dmaBytes=%lu frames=%d dma=%lu drops=%lu fifo=%lu badPts=%d gaps=%d fps=%.2f wall=%.2f p99Ms=%.2f maxMs=%.2f cpu=%.2f%%",
            mode.name, label, hw, after.bytes, count, dma, drops, overflow, nonMonotonic, gaps,
            count * 1e7 / double(pts - first), double(count) * frequency.QuadPart / double(end.t.QuadPart - start.t.QuadPart),
            p99, intervals.back(), end.busy(start));
        std::printf(" interlaced=%u discontinuities=%u durationMs=%.3f", meter.interlaced, meter.discontinuities,
                    meter.durationCount ? double(meter.durationSum) / meter.durationCount / 1e4 : 0.);
        if (!std::strcmp(label,"stream") || meter.timingOnly)
            std::printf(" longestReadMs=%.2f lagSpanMs=%.2f", longestRead, maxLag-minLag);
        meter.print();
        std::printf("\n");
        std::fflush(stdout);
        const bool streamOk = (std::strcmp(label, "stream") && !meter.timingOnly) ||
                              (!gaps && !drops && !meter.discontinuities);
        return hw >= 0 && (expectedHw < 0 || hw == expectedHw) && !nonMonotonic && !overflow && dma > 0 &&
               !meter.interlaced && streamOk;
    }
};

// These are the IMX214's volatile test pattern registers, also documented
// in Linux drivers/media/i2c/imx214.c. Save and verify all ten bytes.
struct TestPattern {
    HANDLE h;
    BYTE saved[10]{};
    bool armed = false;
    explicit TestPattern(HANDLE handle) : h(handle) {}
    static constexpr DWORD control = CTL_CODE(0x802Bu, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS);

    bool read(ULONG address, BYTE& value)
    {
        ULONG req[] = {1, address, 0};
        ULONG result = 0;
        DWORD n = 0;
        if (!DeviceIoControl(h, control, req, sizeof(req), &result, sizeof(result), &n, nullptr) ||
            n != sizeof(result)) return false;
        value = (BYTE)result;
        return true;
    }
    bool put(unsigned index, BYTE value)
    {
        if (index >= ARRAYSIZE(saved) || !armed) return false;
        ULONG req[] = {2, 0x600u + index, value};
        DWORD n = 0;
        return !!DeviceIoControl(h, control, req, sizeof(req), nullptr, 0, &n, nullptr);
    }
    bool begin()
    {
        BYTE high = 0, low = 0;
        if (!read(0x16, high) || !read(0x17, low) || high != 2 || low != 0x14) return false;
        for (unsigned i = 0; i < ARRAYSIZE(saved); ++i)
            if (!read(0x600u + i, saved[i])) return false;
        if (saved[0] || saved[1]) return false;
        armed = true;
        return true;
    }
    bool solid(ULONG r, ULONG g, ULONG b)
    {
        const ULONG values[] = {r, g, b, g};
        for (unsigned i = 0; i < ARRAYSIZE(values); ++i)
            if (values[i] > 1023 || !put(2 + 2*i, (BYTE)(values[i] >> 8)) ||
                !put(3 + 2*i, (BYTE)values[i])) return false;
        return put(1, 1);
    }
    bool restore()
    {
        if (!armed) return true;
        bool ok = put(1, saved[1]);
        for (unsigned i = 2; i < ARRAYSIZE(saved); ++i)
            if (!put(i, saved[i])) ok = false;
        for (unsigned i = 0; i < ARRAYSIZE(saved); ++i) {
            BYTE v = 0;
            if (!read(0x600u + i, v) || v != saved[i]) ok = false;
        }
        if (ok) armed = false;
        std::printf("IMX214 test pattern restore=%s\n", ok ? "ok" : "FAILED");
        return ok;
    }
    ~TestPattern() { if (armed) restore(); }
};

// This mode uses the VIN parent directly, without starting an AVStream
// pin. Check the same DMA/interrupt lifecycle with full sensor resolution.
static int raw13()
{
    constexpr DWORD start = CTL_CODE(0x802Bu, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS);
    constexpr DWORD read = CTL_CODE(0x802Bu, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS);
    constexpr DWORD stop = CTL_CODE(0x802Bu, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS);
    constexpr ULONG width = 4208, height = 3120, size = width * height * 2;
    struct Header { ULONG sequence, bytes; ULONGLONG timestamp; };
    static_assert(sizeof(Header) == 16);
    std::vector<BYTE> frame(size + sizeof(Header));
    HANDLE h = OpenVin(true);
    if (h == INVALID_HANDLE_VALUE) return 1;
    DmaStats stats{};
    ULONG request[] = {width, height, width * 2, 0, 4, size, 0, 0};
    DWORD n = 0;
    if (!Stats(h, stats) || stats.streaming ||
        !DeviceIoControl(h, start, request, sizeof(request), nullptr, 0, &n, nullptr)) {
        std::printf("RAW13 start failed or already active (error %lu)\n", GetLastError());
        CloseHandle(h);
        return 1;
    }
    bool ok = true;
    {
        TestPattern test(h);
        ok = test.begin();
        Header prev{};
        int shift = -1;
        for (ULONG level : {64u, 512u}) {
            if (!ok || !test.solid(level, level, level)) { ok = false; break; }
            unsigned bad = 0;
            size_t checked = 0;
            WORD reference[width]{};
            for (unsigned i = 0; i < 12; ++i) {
                if (!DeviceIoControl(h, read, nullptr, 0, frame.data(), DWORD(frame.size()), &n, nullptr) ||
                    n != frame.size()) { ok = false; break; }
                Header hdr{};
                std::memcpy(&hdr, frame.data(), sizeof(hdr));
                if (hdr.bytes != size || hdr.sequence <= prev.sequence || hdr.timestamp <= prev.timestamp) {
                    ok = false;
                    break;
                }
                prev = hdr;
                if (i < 4) continue;
                const BYTE *p = frame.data() + sizeof(hdr);
                if (shift < 0) shift = (unsigned(p[0]) | (unsigned(p[1]) << 8)) > 1023u ? 6 : 0;
                const WORD code = WORD(level << shift);
                std::fill_n(reference, width, code);
                for (size_t off = 0; off < size; off += sizeof(reference)) {
                    if (!std::memcmp(p + off, reference, sizeof(reference))) continue;
                    for (size_t x = 0; x < sizeof(reference); x += 2) {
                        const unsigned word = unsigned(p[off+x]) | (unsigned(p[off+x+1]) << 8);
                        bad += word != code;
                    }
                }
                checked += size / 2;
            }
            std::printf("RAW13 %lux%lu level=%lu shift=%d sequence=%lu checked=%zu mismatches=%u\n",
                        width, height, level, shift, prev.sequence, checked, bad);
            if (bad) ok = false;
        }
        if (!test.restore()) ok = false;
    }
    if (!Stats(h, stats) || !stats.streaming || stats.bytes != size || stats.overflow) ok = false;
    std::printf("RAW13 dmaBytes=%lu captured=%lu drops=%lu fifo=%lu\n",
                stats.bytes, stats.captured, stats.dropped, stats.overflow);
    if (!DeviceIoControl(h, stop, nullptr, 0, nullptr, 0, &n, nullptr) || !Stats(h, stats) || stats.streaming)
        ok = false;
    CloseHandle(h);
    std::printf("%s RAW13 integrity and stop\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

struct ProcSetting {
    long id, value = 0, flags = 0;
};

static bool controls(Capture& cam, int hw, bool chart)
{
    ComPtr<IAMVideoProcAmp> proc;
    if (FAILED(cam.src.As(&proc))) return false;
    ProcSetting saved[] = { {VideoProcAmp_Brightness}, {VideoProcAmp_Contrast},
                            {VideoProcAmp_Saturation}, {VideoProcAmp_WhiteBalance} };
    for (auto& p : saved)
        if (FAILED(proc->Get(p.id, &p.value, &p.flags))) return false;
    auto set = [&](long id, long value, long flags = VideoProcAmp_Flags_Manual) {
        HRESULT hr = proc->Set(id, value, flags);
        long current = 0, actual = 0;
        if (SUCCEEDED(hr)) hr = proc->Get(id, &current, &actual);
        if (FAILED(hr) || current != value || actual != flags) {
            std::printf("proc id=%ld value=%ld actual=%ld flags=%ld hr=%08lx\n", id,value,current,actual,(ULONG)hr);
            return false;
        }
        return true;
    };
    LONGLONG pts = 0;
    if (!cam.sample(pts, nullptr)) return false;
    TestPattern pattern(cam.vin);
    if (!pattern.begin()) {
        std::printf("IMX214 pattern not available error=%lu\n", GetLastError());
        return false;
    }
    Meter base, bright, flat, grey, cool, warm, automatic;
    bool ok = set(VideoProcAmp_Brightness, 0) && set(VideoProcAmp_Contrast, 100) &&
              set(VideoProcAmp_Saturation, 100) && set(VideoProcAmp_WhiteBalance, 5500);
    if (ok && chart) {
        bool uniform = true;
        for (ULONG level : {64u,65u,66u,67u,68u,70u,72u,76u,80u,88u,96u,128u,192u,256u,384u,512u,768u,1023u}) {
            Meter step;
            step.inspectBlack = level == 64;
            char label[32];
            std::snprintf(label, sizeof(label), "grey%lu", level);
            if (!pattern.solid(level, level, level) || !cam.measure(label, 8, 12, hw, step)) {
                ok = false;
                break;
            }
            if (step.inspectBlack) cam.diag();
            if (hw == 1) {
                // Expected limited-range BT.601 after 5500 K WB and sRGB.
                const auto channel = [level](double gain) {
                    const double linear = std::min(1., (level - 64.) * gain / (959. * 256.));
                    return 255. * (linear <= 0.0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1. / 2.4) - 0.055);
                };
                const double r = channel(360), g = channel(256), b = channel(410);
                const double y = 16. + .257 * r + .504 * g + .098 * b;
                const double u = 128. - .148 * r - .291 * g + .439 * b;
                const double v = 128. + .439 * r - .368 * g - .071 * b;
                if (std::abs(step.y / step.frames - y) > 3. || std::abs(step.u / step.frames - u) > 3. ||
                    std::abs(step.v / step.frames - v) > 3.) {
                    std::printf("curve mismatch at %lu, expected %.2f/%.2f/%.2f\n", level, y, u, v);
                    uniform = false;
                }
            }
            if (step.badFrames || (hw == 1 && step.stdev / step.frames > 1.0)) uniform = false;
        }
        // A uniform ramp cannot detect a red/blue swap. Check both
        // the sensor Bayer phase and the order of interleaved UV bytes.
        struct Primary { const char *name; ULONG r, g, b; int y, u, v; };
        const Primary primary[] = {
            {"red",   1023,   64,   64,  81,  90, 240},
            {"green",   64, 1023,   64, 145,  54,  34},
            {"blue",    64,   64, 1023,  41, 240, 110}
        };
        for (const auto& c : primary) {
            Meter m;
            if (!ok || !pattern.solid(c.r, c.g, c.b) || !cam.measure(c.name, 8, 12, hw, m)) {
                ok = false;
                break;
            }
            // Hardware uses BT.601, the software default is BT.709.
            const int y709 = c.r == 1023 ? 63 : c.g == 1023 ? 172 : 32;
            const int u709 = c.r == 1023 ? 102 : c.g == 1023 ? 42 : 240;
            const int v709 = c.r == 1023 ? 240 : c.g == 1023 ? 26 : 118;
            const bool use601 = hw == 1 || (hw < 0 && std::abs(m.y / m.frames - c.y) < 4.);
            if (std::abs(m.y / m.frames - (use601 ? c.y : y709)) > 4. ||
                std::abs(m.u / m.frames - (use601 ? c.u : u709)) > 4. ||
                std::abs(m.v / m.frames - (use601 ? c.v : v709)) > 4.) {
                std::printf("primary mismatch %s\n", c.name);
                uniform = false;
            }
        }
        Meter bars;
        ok = ok && pattern.put(1, 2) && cam.measure("bars", 8, 12, hw, bars) && uniform;
    } else {
        ok = ok && pattern.solid(228,320,205) &&
              cam.measure("reference", 12, 40, hw, base) &&
              set(VideoProcAmp_Brightness, 32) && cam.measure("brightness32", 12, 10, hw, bright) &&
              set(VideoProcAmp_Brightness, 0) && set(VideoProcAmp_Contrast, 0) &&
              cam.measure("contrast0", 12, 10, hw, flat) &&
              set(VideoProcAmp_Contrast, 100) && set(VideoProcAmp_Saturation, 0) &&
              cam.measure("saturation0", 12, 10, hw, grey) &&
              set(VideoProcAmp_Saturation, 100) && set(VideoProcAmp_WhiteBalance, 2800) &&
              cam.measure("wb2800", 12, 16, hw, cool) &&
              set(VideoProcAmp_WhiteBalance, 7500) && cam.measure("wb7500", 12, 16, hw, warm) &&
              SUCCEEDED(proc->Set(VideoProcAmp_WhiteBalance, 5000, VideoProcAmp_Flags_Auto)) &&
              cam.measure("auto", 20, 48, hw, automatic);
    }
    if (!pattern.restore()) ok = false;
    for (const auto& p : saved)
        if (FAILED(proc->Set(p.id, p.value, p.flags))) ok = false;
    if (!ok || chart) return ok;
    const double dy = (bright.y - base.y) / 12.;
    const double du = (cool.u - warm.u) / 12.;
    const double dv = (warm.v - cool.v) / 12.;
    std::printf("control deltas dY=%.2f dU=%.2f dV=%.2f flatSD=%.2f greyChroma=%.2f\n",
                dy, du, dv, flat.stdev / 12., grey.chroma / 12.);
    return std::abs(dy - 35.) <= 1. && std::abs(flat.y / 12. - 126.) < 1. &&
           flat.stdev / 12. < 1. && grey.chroma / 12. < 1. && du > 3. && dv > 3. &&
           automatic.chroma / automatic.frames < 3.;
}

// Program manual EV before starting the stream, when the previous mode
// may still own the timing. Then check actual sensor registers in RUN.
static bool exposure(Capture& cam, int hw)
{
    ComPtr<IAMCameraControl> exp;
    ComPtr<IAMVideoProcAmp> amp;
    long oldEv = 0, oldExpFlags = 0, oldGain = 0, oldGainFlags = 0;
    if (FAILED(cam.src.As(&exp)) || FAILED(cam.src.As(&amp)) ||
        FAILED(exp->Get(CameraControl_Exposure, &oldEv, &oldExpFlags)) ||
        FAILED(amp->Get(VideoProcAmp_Gain, &oldGain, &oldGainFlags))) return false;

    TestPattern test(cam.vin);
    auto readBack = [&](const char *label, unsigned& lines, unsigned& gain) {
        BYTE h = 0, l = 0, gh = 0, gl = 0, hold = 0;
        if (!test.read(0x202, h) || !test.read(0x203, l) || !test.read(0x204, gh) ||
            !test.read(0x205, gl) || !test.read(0x104, hold)) return false;
        lines = (unsigned(h) << 8) | l;
        gain = (unsigned(gh) << 8) | gl;
        std::printf("%s %s lines=%u analogCode=%u groupHold=%u\n",
                    cam.mode.name, label, lines, gain, unsigned(hold));
        return hold == 0;
    };
    Meter initial, manual, clip, black;
    unsigned firstL = 0, firstG = 0, manualL = 0, manualG = 0, lowL = 0, lowG = 0, highL = 0, highG = 0;
    const unsigned lineNs = cam.mode.fps == 60 ? 13042u : 15650u;
    const unsigned expected = (3906250u + lineNs / 2u) / lineNs;  // 2^-8 seconds
    bool ok = SUCCEEDED(exp->Set(CameraControl_Exposure, -8, CameraControl_Flags_Manual)) &&
              SUCCEEDED(amp->Set(VideoProcAmp_Gain, 64, VideoProcAmp_Flags_Manual)) &&
              cam.measure("manual-start", 6, 16, hw, initial) && test.begin() &&
              readBack("manual-start", firstL, firstG) &&
              SUCCEEDED(exp->Set(CameraControl_Exposure, -8, CameraControl_Flags_Manual)) &&
              cam.measure("manual-live", 6, 10, hw, manual) && readBack("manual-live", manualL, manualG) &&
              test.solid(1023,1023,1023) &&
              SUCCEEDED(amp->Set(VideoProcAmp_Gain, 16, VideoProcAmp_Flags_Auto)) &&
              SUCCEEDED(exp->Set(CameraControl_Exposure, -8, CameraControl_Flags_Auto)) &&
              cam.measure("ae-light", 6, 48, hw, clip) && readBack("ae-light", lowL, lowG) &&
              test.solid(64,64,64) && cam.measure("ae-dark", 6, 90, hw, black) &&
              readBack("ae-dark", highL, highG);
    if (!test.restore()) ok = false;
    if (FAILED(exp->Set(CameraControl_Exposure, oldEv, oldExpFlags))) ok = false;
    if (FAILED(amp->Set(VideoProcAmp_Gain, oldGain, oldGainFlags))) ok = false;
    return ok && firstL == expected && firstG == 384 && manualL == expected && manualG == 384 &&
           lowL < expected && lowG == 0 && highL > expected && highG > 384;
}

static int run(const char *name, int count, int hw, bool lowLatency)
{
    ComPtr<IMFAttributes> attr;
    if (FAILED(MFCreateAttributes(&attr, 1)) ||
        FAILED(attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) return 1;
    IMFActivate **list = nullptr;
    UINT32 n = 0;
    if (FAILED(MFEnumDeviceSources(attr.Get(), &list, &n))) return 1;
    ComPtr<IMFActivate> selected;
    unsigned matches = 0;
    for (UINT32 i = 0; i < n; ++i) {
        WCHAR text[256]{};
        if (SUCCEEDED(list[i]->GetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, text, ARRAYSIZE(text), nullptr))
            && wcsstr(text, L"Allwinner MIPI-CSI")) {
            selected = list[i];
            ++matches;
        }
        list[i]->Release();
    }
    CoTaskMemFree(list);
    if (matches != 1) {
        std::printf("Expected one Allwinner MIPI-CSI camera, found %u\n", matches);
        return 1;
    }
    const bool checkAe = !std::strcmp(name, "exposure");
    const bool sweepAll = !std::strcmp(name, "controls-all");
    const bool sweep = sweepAll || !std::strcmp(name, "controls");
    const bool only1080p = !std::strcmp(name, "chart1080p");
    const bool timing4k = !std::strcmp(name, "timing4k");
    const bool only4k = timing4k || !std::strcmp(name, "chart4k");
    const bool chart = only1080p || !std::strcmp(name,"chart4k") || !std::strcmp(name, "chart");
    int failures = 0, ran = 0;
    for (auto m : modes) {
        if (only1080p && (m.w != 1920 || m.fps != 30)) continue;
        if (only4k && m.w != 3840) continue;
        if (sweep ? !sweepAll && (m.fps != 30 || m.w != 1920) :
            !chart && !checkAe && !timing4k && std::strcmp(name, "all") && std::strcmp(name, m.name)) continue;
        // Explicitly test the single-channel fallback on a 3328-wide ISP.
        const int expected = hw == 2 ? (m.w == 3840 ? 0 : 1) : hw;
        ++ran;
        bool ok;
        {
            Capture cam(m);
            Meter meter;
            meter.timingOnly = timing4k;
            ok = cam.open(selected.Get(), sweep || chart || checkAe, lowLatency);
            if (ok) {
                if (checkAe) ok = exposure(cam, expected);
                else if (sweep || chart) ok = controls(cam, expected, chart);
                else ok = cam.measure(timing4k ? "timing" : "stream", count, 40, expected, meter);
            }
        }
        selected->ShutdownObject();
        if (!ok) { ++failures; std::printf("FAIL %s\n", m.name); }
    }
    return failures || !ran ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "raw13")) return raw13();
    const bool lowLatency = argc > 1 && !std::strcmp(argv[1], "--low-latency");
    if (lowLatency) {
        ++argv;
        --argc;
        std::printf("MF_LOW_LATENCY enabled\n");
    }
    if (argc < 2 || argc > 4) {
        std::fprintf(stderr, "usage: camera-isp-test raw13\n       camera-isp-test [--low-latency] all|1080p30|1080p60|720p30|4k|timing4k|controls|controls-all|exposure|chart|chart1080p|chart4k [frames] [hw|sw|hybrid]\n");
        return 2;
    }
    const int count = argc > 2 ? std::atoi(argv[2]) : 120;
    const int expectedHw = argc < 4 ? -1 : !std::strcmp(argv[3], "hw") ? 1 : !std::strcmp(argv[3], "sw") ? 0 :
                           !std::strcmp(argv[3], "hybrid") ? 2 : -2;
    if (count < 2 || count > 36000 || expectedHw < -1) return 2;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    int rc = 1;
    if (SUCCEEDED(MFStartup(MF_VERSION))) {
        rc = run(argv[1], count, expectedHw, lowLatency);
        MFShutdown();
    }
    CoUninitialize();
    return rc;
}

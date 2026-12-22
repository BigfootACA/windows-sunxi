// SPDX-License-Identifier: MIT
//
// g1-mf-reader: decode a file's first video stream through the Media
// Foundation Source Reader the way players do (a D3D11 device manager,
// MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS), so the topology picks a registered
// hardware decoder MFT (asynchronous) on its own. Reports which transform the
// reader chose (its CLSID and friendly name), the frames, the time per frame,
// and optionally dumps each frame as tight NV12 (DIR/frameN.yuv).
//
//   g1-mf-reader FILE [--dump-dir DIR] [--frames N] [--no-hw] [--no-d3d]
//
// Exit 0: at least one frame; 1: an MF failure; 2: no frame.
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

template <class T> static void SafeRelease(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static std::string GuidStr(const GUID &g)
{
    char s[64];
    std::snprintf(s, sizeof(s), "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", (unsigned long)g.Data1, g.Data2,
                  g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return s;
}

static std::string Fourcc(const GUID &g)
{
    char s[5] = {};
    for (int i = 0; i < 4; ++i) {
        const char c = (char)(g.Data1 >> (8 * i));
        s[i] = c >= 32 && c < 127 ? c : '?';
    }
    return s;
}

static double Now()
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// The transform the reader inserted for the stream (IMFSourceReaderEx, Windows 8+).
static void ReportTransform(IMFSourceReader *reader)
{
    IMFSourceReaderEx *ex = nullptr;
    if (FAILED(reader->QueryInterface(__uuidof(IMFSourceReaderEx), (void **)&ex))) {
        std::printf("transform: no IMFSourceReaderEx\n");
        return;
    }
    for (DWORD i = 0;; ++i) {
        GUID cat = GUID_NULL;
        IMFTransform *t = nullptr;
        if (FAILED(ex->GetTransformForStream((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &cat, &t))) break;
        IMFAttributes *a = nullptr;
        GUID clsid = GUID_NULL;
        WCHAR name[256] = L"";
        UINT32 async = 0, d3d11 = 0;
        if (SUCCEEDED(t->GetAttributes(&a)) && a) {
            a->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
            a->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, nullptr);
            async = MFGetAttributeUINT32(a, MF_TRANSFORM_ASYNC, 0);
            d3d11 = MFGetAttributeUINT32(a, MF_SA_D3D11_AWARE, 0);
        }
        std::printf("transform %lu: category %s clsid %s \"%ls\" async %u d3d11 %u\n", (unsigned long)i,
                    IsEqualGUID(cat, MFT_CATEGORY_VIDEO_DECODER) ? "video decoder"
                    : IsEqualGUID(cat, MFT_CATEGORY_VIDEO_PROCESSOR) ? "video processor"
                                                                      : GuidStr(cat).c_str(),
                    GuidStr(clsid).c_str(), name, async, d3d11);
        SafeRelease(a);
        SafeRelease(t);
    }
    SafeRelease(ex);
}

static bool DumpFrame(IMFSample *s, UINT32 w, UINT32 h, const std::string &dir, unsigned n)
{
    IMFMediaBuffer *buf = nullptr;
    if (FAILED(s->GetBufferByIndex(0, &buf))) return false;
    IMF2DBuffer *b2 = nullptr;
    BYTE *p = nullptr;
    LONG pitch = 0;
    bool ok = false;
    if (SUCCEEDED(buf->QueryInterface(__uuidof(IMF2DBuffer), (void **)&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch))) {
        char path[MAX_PATH];
        std::snprintf(path, sizeof(path), "%s\\frame%u.yuv", dir.c_str(), n);
        if (FILE *f = std::fopen(path, "wb")) {
            // NV12 in a 2D buffer: luma rows, then the CbCr rows after the luma plane
            // of the buffer's (aligned) height: MF places them at pitch * h for these.
            for (UINT32 y = 0; y < h; ++y) std::fwrite(p + (size_t)y * pitch, 1, w, f);
            const BYTE *c = p + (size_t)pitch * h;
            for (UINT32 y = 0; y < h / 2; ++y) std::fwrite(c + (size_t)y * pitch, 1, w, f);
            std::fclose(f);
            ok = true;
        }
        b2->Unlock2D();
    }
    SafeRelease(b2);
    SafeRelease(buf);
    return ok;
}

// --enum FOURCC: what MFTEnumEx offers for that input (video decoders), with the flags a
// hardware-enabled source reader uses and with everything.
static int Enumerate(const char *fcc)
{
    GUID sub = MFVideoFormat_Base;
    sub.Data1 = (DWORD)(fcc[0] | fcc[1] << 8 | fcc[2] << 16 | fcc[3] << 24);
    const MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, sub };
    static const struct {
        const char *name;
        UINT32 flags;
    } kRuns[] = {
        { "HARDWARE|SORTANDFILTER", MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER },
        { "SYNCMFT|ASYNCMFT|HARDWARE|SORTANDFILTER",
          MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER },
        { "ALL", MFT_ENUM_FLAG_ALL },
    };
    for (const auto &r : kRuns) {
        IMFActivate **acts = nullptr;
        UINT32 n = 0;
        const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, r.flags, &in, nullptr, &acts, &n);
        std::printf("MFTEnumEx(%s, %s) = 0x%08lx, %u\n", fcc, r.name, (unsigned long)hr, n);
        for (UINT32 i = 0; i < n; ++i) {
            WCHAR name[256] = L"";
            GUID clsid = GUID_NULL;
            acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, nullptr);
            acts[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
            const UINT32 f = MFGetAttributeUINT32(acts[i], MF_TRANSFORM_FLAGS_Attribute, 0);
            std::printf("  %u: %s flags 0x%x \"%ls\"\n", i, GuidStr(clsid).c_str(), f, name);
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !std::strcmp(argv[1], "--enum") && std::strlen(argv[2]) == 4) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION);
        const int r = Enumerate(argv[2]);
        MFShutdown();
        return r;
    }
    const char *file = nullptr;
    std::string dumpDir;
    int maxFrames = 0;
    bool hw = true, d3d = true;
    for (int i = 1; i < argc; ++i) {
        const bool more = i + 1 < argc;
        if (!std::strcmp(argv[i], "--dump-dir") && more) dumpDir = argv[++i];
        else if (!std::strcmp(argv[i], "--frames") && more) maxFrames = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--no-hw")) hw = false;
        else if (!std::strcmp(argv[i], "--no-d3d")) d3d = false;
        else if (!file) file = argv[i];
        else {
            std::printf("usage: %s FILE [--dump-dir DIR] [--frames N] [--no-hw] [--no-d3d]\n", argv[0]);
            return 1;
        }
    }
    if (!file) {
        std::printf("usage: %s FILE [--dump-dir DIR] [--frames N] [--no-hw] [--no-d3d]\n", argv[0]);
        return 1;
    }
    if (!dumpDir.empty()) CreateDirectoryA(dumpDir.c_str(), nullptr);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        std::printf("FAIL startup 0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    ID3D11Device *dev = nullptr;
    IMFDXGIDeviceManager *mgr = nullptr;
    UINT token = 0;
    if (d3d) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, nullptr, nullptr);
        ID3D10Multithread *mt = nullptr;
        if (SUCCEEDED(hr) && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), (void **)&mt))) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
        if (SUCCEEDED(hr)) hr = MFCreateDXGIDeviceManager(&token, &mgr);
        if (SUCCEEDED(hr)) hr = mgr->ResetDevice(dev, token);
        if (FAILED(hr)) {
            std::printf("FAIL D3D11 device / manager 0x%08lx\n", (unsigned long)hr);
            return 1;
        }
    }

    IMFAttributes *attrs = nullptr;
    hr = MFCreateAttributes(&attrs, 4);
    if (SUCCEEDED(hr) && hw) hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (SUCCEEDED(hr) && mgr) hr = attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr);
    WCHAR wfile[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, file, -1, wfile, MAX_PATH);
    WCHAR full[MAX_PATH];
    GetFullPathNameW(wfile, MAX_PATH, full, nullptr);
    IMFSourceReader *reader = nullptr;
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromURL(full, attrs, &reader);
    SafeRelease(attrs);
    if (FAILED(hr)) {
        std::printf("FAIL MFCreateSourceReaderFromURL(%ls) 0x%08lx\n", full, (unsigned long)hr);
        return 1;
    }
    const DWORD vs = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(vs, TRUE);
    IMFMediaType *native = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(vs, 0, &native))) {
        GUID sub = GUID_NULL;
        UINT32 w = 0, h = 0;
        native->GetGUID(MF_MT_SUBTYPE, &sub);
        MFGetAttributeSize(native, MF_MT_FRAME_SIZE, &w, &h);
        std::printf("%s: video %s (%s) %ux%u\n", file, Fourcc(sub).c_str(), GuidStr(sub).c_str(), w, h);
        SafeRelease(native);
    }
    IMFMediaType *want = nullptr;
    hr = MFCreateMediaType(&want);
    if (SUCCEEDED(hr)) hr = want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = reader->SetCurrentMediaType(vs, nullptr, want);
    SafeRelease(want);
    if (FAILED(hr)) {
        std::printf("FAIL SetCurrentMediaType(NV12) 0x%08lx (no decoder for it?)\n", (unsigned long)hr);
        return 1;
    }
    ReportTransform(reader);

    unsigned frames = 0, changes = 0;
    UINT32 w = 0, h = 0;
    double first = 0, start = Now();
    for (;;) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *s = nullptr;
        hr = reader->ReadSample(vs, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) {
            std::printf("FAIL ReadSample 0x%08lx after %u frames\n", (unsigned long)hr, frames);
            break;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) ++changes;
        if (!w || (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) {
            IMFMediaType *cur = nullptr;
            if (SUCCEEDED(reader->GetCurrentMediaType(vs, &cur))) {
                MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
                SafeRelease(cur);
            }
        }
        if (s) {
            if (!frames) first = Now() - start;
            if (!dumpDir.empty() && !DumpFrame(s, w, h, dumpDir, frames))
                std::printf("warning: frame %u not dumped\n", frames);
            ++frames;
            SafeRelease(s);
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (flags & MF_SOURCE_READERF_ERROR) {
            std::printf("FAIL stream error after %u frames\n", frames);
            break;
        }
        if (maxFrames && (int)frames >= maxFrames) break;
    }
    const double total = Now() - start;
    ReportTransform(reader);
    std::printf("summary: %u frame(s) %ux%u, %u type change(s), first after %.1f ms, %.2f ms/frame\n", frames, w, h,
                changes, first, frames ? total / frames : 0.0);
    SafeRelease(reader);
    SafeRelease(mgr);
    SafeRelease(dev);
    MFShutdown();
    CoUninitialize();
    return frames ? 0 : 2;
}

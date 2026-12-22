/* SPDX-License-Identifier: GPL-2.0-or-later */
// End-to-end test of the D3D11 video decoder (DXVA) of our user-mode driver
// through Media Foundation, from a console (ssh) on the board.
//
//   g1-dxva-mf.exe --probe [--adapter NAME]
//       ID3D11VideoDevice on our adapter, call by call: decoder profiles,
//       CheckVideoDecoderFormat(NV12), the configurations for 1920x1080,
//       CreateVideoDecoder, CreateVideoDecoderOutputView on each slice of an
//       NV12 Texture2DArray (8 slices, BIND_DECODER), a video processor
//       enumerator (format support, caps, rate conversion caps),
//       CreateVideoProcessor, and one VideoProcessorBlt of an NV12 grey ramp
//       to BGRA that is read back and checked. Every HRESULT is printed.
//       Exit code 0 only if every step succeeded.
//
//   g1-dxva-mf.exe --decode in.h264 [--frames N] [--dump-dir DIR] [--sw] [--ref crcs.txt]
//                  [--timeout S] [--times] [--adapter NAME] [-v]
//       Decodes a raw H.264 Annex B elementary stream with Microsoft's H.264
//       decoder MFT (CLSID_CMSH264DecoderMFT, msmpeg2vdec.dll), driven
//       synchronously by this program: the stream is split into access units
//       (start code scan), one IMFSample per access unit, ProcessInput until
//       MF_E_NOTACCEPTING, ProcessOutput until MF_E_TRANSFORM_NEED_MORE_INPUT,
//       stream changes renegotiated, drained at the end.
//       Default (hardware): an IMFDXGIDeviceManager holding our device
//       (multithread protected) is given to the MFT
//       (MFT_MESSAGE_SET_D3D_MANAGER) and CODECAPI_AVDecVideoAcceleration_H264
//       is set, so the MFT decodes through ID3D11VideoDecoder (DXVA). The
//       output samples must then carry IMFDXGIBuffer on textures of our
//       device with D3D11_BIND_DECODER; otherwise the run FAILs ("dxva no").
//       --sw: no device manager and acceleration off: the same MFT decodes in
//       software into memory buffers. Its output is the reference.
//       For each output frame (display order): the texture subresource is
//       copied to an NV12 staging texture and mapped (software: the buffer is
//       locked), and FNV-1a 32 over the visible Y and UV planes is printed as
//           frame <n> <width>x<height> crc <hex>
//       --dump-dir DIR: every frame as DIR\frame<n>.yuv (NV12, visible area,
//       packed) and the first one also as DIR\frame0-vp.bmp (converted to
//       BGRA by the D3D11 video processor: VideoProcessorBlt) and
//       DIR\frame0-cpu.bmp (converted on the CPU, BT.601 limited range), so
//       that the video processor path is exercised and can be compared.
//       --ref crcs.txt: the output of a --sw run; the frame lines are compared
//       one by one and the mismatches counted. Accept UTF-8/ASCII and
//       BOM-tagged UTF-16 (including Windows PowerShell redirection).
//       Frame numbers must start at zero, with no gaps or duplicates.
//       --ref-dir DIR [--tolerance N]: the frames of a --sw --dump-dir DIR run
//       compared sample by sample instead: per frame the differing bytes, the
//       largest |difference| and PSNR are printed; a frame passes with the
//       largest difference <= N and (N > 0) PSNR > 50 dB, and these decide the
//       result. For MPEG-1/2/4, whose IDCT may round differently (IEEE 1180),
//       use --tolerance 1 or 2; VP8/VP9/H.264/HEVC are exact (N = 0).
//       --frames N: stop after N output frames. --timeout S: give up (exit 3)
//       when no Media Foundation / D3D call returned for S seconds (default
//       10). --times: give the input samples times k * 40 ms in decode order
//       (default: no times; the frame rate 25/1 is set on the input type).
//       -v: the time and duration of each output sample as well.
//
//   --codec h264|hevc|mpeg2|mpeg1|vp8|vp9|mjpeg (default from the file name:
//   .h264/.264, .hevc/.265, .m2v/.mpg, .m1v, .ivf (VP8 or VP9 by its header),
//   .mjpeg/.jpg): the other codecs go the same way with the decoder MFT that
//   MFTEnumEx lists first for the input subtype (synchronous, Store-packaged
//   ones included: HEVC / VP9 Video Extensions). Samples: HEVC access units
//   (Annex B), one MPEG-1/2 picture with the headers in front of it, one IVF
//   frame record (a VP9 superframe stays one), one JPEG image (SOI..EOI by
//   walking the markers). MF_MT_FRAME_SIZE is set from the sequence header /
//   IVF header / SOF where the file gives it. CODECAPI acceleration is set
//   only where the MFT has a switch (H.264, MPEG-1/2); for the others the
//   D3D manager alone decides (--sw: none is given). No MFT for the codec:
//   "RESULT SKIP", exit code 4. MJPEG: the MFT must offer NV12 output.
//
//   --adapter NAME: a substring of the DXGI adapter description (default
//   "PowerVR", then "Allwinner").
//   Exit code: 0 PASS, 1 FAIL, 2 could not run (usage, file), 3 timeout, 4 SKIP (no decoder MFT).
//
// build (from the windows-sunxi checkout):
//   aarch64-w64-mingw32-clang++ -O2 -std=c++17 -Wall -Wextra -static tools/g1-dxva-mf.cpp
//     -ld3d11 -ldxgi -lmfplat -lmfuuid -lmf -lole32 -loleaut32 -luuid -o out/tools/g1-dxva-mf.exe
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <mfobjects.h>
#include <codecapi.h>
#include <strmif.h>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>
#include "../../umd/sunxi_video_mft/sunxi_video_mft.h"
#include "ve-mft-transcode.h"

// GUIDs defined here, so that nothing depends on which import library
// carries them.
static const GUID kCLSID_CMSH264DecoderMFT =
    {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
static const GUID kProfileH264VldNoFgt =
    {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID kProfileH264VldFgt =
    {0x1b81be69, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID kCodecApiAccelH264 =
    {0xf7db8a2f, 0x4f48, 0x4ee8, {0xae, 0x31, 0x8b, 0x6e, 0xbe, 0x55, 0x8a, 0xe2}};
static const GUID kMF_SA_D3D_AWARE =
    {0xeaa35c29, 0x775e, 0x488e, {0x9b, 0x61, 0xb3, 0x28, 0x3e, 0x49, 0x58, 0x3b}};
static const GUID kMF_SA_D3D11_AWARE =
    {0x206b4fc8, 0xfcf9, 0x4c51, {0xaf, 0xe3, 0x97, 0x64, 0x36, 0x9e, 0x33, 0xa0}};
static const GUID kMF_TRANSFORM_ASYNC =
    {0xf81a699a, 0x649a, 0x497d, {0x8c, 0x73, 0x29, 0xf8, 0xfe, 0xd6, 0xad, 0x7a}};
static const GUID kIID_ICodecAPI =
    {0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
static const GUID kMFT_FRIENDLY_NAME =
    {0x314ffbae, 0x5b41, 0x4c95, {0x9c, 0x19, 0x4e, 0x7d, 0x58, 0x6f, 0xac, 0xe3}};
static const GUID kCodecApiAccelMpeg2 =
    {0xf7db8a2e, 0x4f48, 0x4ee8, {0xae, 0x31, 0x8b, 0x6e, 0xbe, 0x55, 0x8a, 0xe2}};
// Media subtypes: FOURCC-based ones built here, MPEG-2's fixed GUID.
static GUID fourccSubtype(char a, char b, char c, char d)
{
    GUID g = {0, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    g.Data1 = (DWORD)(uint8_t)a | ((DWORD)(uint8_t)b << 8) | ((DWORD)(uint8_t)c << 16) | ((DWORD)(uint8_t)d << 24);
    return g;
}
static const GUID kSubtypeMpeg2 =
    {0xe06d8026, 0xdb46, 0x11cf, {0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea}};
// Store-packaged decoders (HEVC / VP9 Video Extensions) are listed only with this flag.
static const UINT32 kMFT_ENUM_FLAG_UNTRUSTED_STOREMFT = 0x00000400;

// The codecs --decode takes: how the file is cut into samples, the input
// subtype, and the ICodecAPI acceleration switch the MFT has (if any).
enum Codec { kH264, kHevc, kMpeg2, kMpeg1, kVp8, kVp9, kMjpeg, kMpeg4, kH263, kFlv1, kCodecCount };
struct CodecInfo {
    const char *name;
    GUID subtype;
    const GUID *accel;          // CODECAPI_AVDecVideoAcceleration_*; nullptr: the D3D manager alone decides
};
static CodecInfo codecInfo(Codec c)
{
    switch (c) {
    case kH264: return {"h264", fourccSubtype('H', '2', '6', '4'), &kCodecApiAccelH264};
    case kHevc: return {"hevc", fourccSubtype('H', 'E', 'V', 'C'), nullptr};
    case kMpeg2: return {"mpeg2", kSubtypeMpeg2, &kCodecApiAccelMpeg2};
    case kMpeg1: return {"mpeg1", fourccSubtype('M', 'P', 'G', '1'), &kCodecApiAccelMpeg2};
    case kVp8: return {"vp8", fourccSubtype('V', 'P', '8', '0'), nullptr};
    case kVp9: return {"vp9", fourccSubtype('V', 'P', '9', '0'), nullptr};
    case kMpeg4: return {"mpeg4", fourccSubtype('M', 'P', '4', 'V'), nullptr};
    case kH263: return {"h263", fourccSubtype('H', '2', '6', '3'), nullptr};
    case kFlv1: return {"flv1", fourccSubtype('F', 'L', 'V', '1'), nullptr};
    default: return {"mjpeg", fourccSubtype('M', 'J', 'P', 'G'), nullptr};
    }
}

template <class T> static void SafeRelease(T *&p)
{
    if (p) { p->Release(); p = nullptr; }
}

// ---------------------------------------------------------------------------
// Watchdog: the main thread marks progress around every call that could
// block; if none returns for the timeout, the process ends with exit code 3.

static std::atomic<unsigned long long> g_lastProgress{0};
static std::atomic<const char *> g_op{"start"};
static unsigned long long g_timeoutMs = 10000;

static void progress(const char *op)
{
    g_op.store(op);
    g_lastProgress.store(GetTickCount64());
}

static DWORD WINAPI watchdog(void *)
{
    for (;;) {
        Sleep(250);
        const unsigned long long idle = GetTickCount64() - g_lastProgress.load();
        if (idle > g_timeoutMs) {
            std::printf("TIMEOUT: no progress for %llu ms, last step: %s\n", idle, g_op.load());
            std::fflush(stdout);
            ExitProcess(3);
        }
    }
}

static double nowMs()
{
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

// ---------------------------------------------------------------------------
// Printing helpers.

static int g_failures = 0;

// Prints the result of one call; counts failures.
static bool report(const char *what, HRESULT hr)
{
    std::printf("  %-58s 0x%08lx %s\n", what, (unsigned long)hr, SUCCEEDED(hr) ? "ok" : "FAIL");
    if (FAILED(hr)) ++g_failures;
    return SUCCEEDED(hr);
}

static std::string guidStr(const GUID &g)
{
    char s[64];
    std::snprintf(s, sizeof(s), "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
                  (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2],
                  g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return s;
}

static const char *profileName(const GUID &g)
{
    if (g == kProfileH264VldNoFgt) return "H264_VLD_NOFGT";
    if (g == kProfileH264VldFgt) return "H264_VLD_FGT";
    return "";
}

static const char *formatName(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_NV12: return "NV12";
    case DXGI_FORMAT_P010: return "P010";
    case DXGI_FORMAT_420_OPAQUE: return "420_OPAQUE";
    case DXGI_FORMAT_YUY2: return "YUY2";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case DXGI_FORMAT_B8G8R8X8_UNORM: return "BGRX8";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
    default: return "?";
    }
}

// ---------------------------------------------------------------------------
// Device on our adapter.

static IDXGIAdapter1 *findAdapter(const wchar_t *needle)
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!found && wcsstr(desc.Description, needle)) found = adapter;
        else adapter->Release();
    }
    factory->Release();
    return found;
}

static bool createDevice(const wchar_t *adapterName, ID3D11Device **dev, ID3D11DeviceContext **ctx)
{
    IDXGIAdapter1 *adapter = nullptr;
    if (adapterName) adapter = findAdapter(adapterName);
    else {
        adapter = findAdapter(L"PowerVR");
        if (!adapter) adapter = findAdapter(L"Allwinner");
    }
    if (!adapter) {
        std::printf("FAIL no adapter matching \"%ls\"\n", adapterName ? adapterName : L"PowerVR/Allwinner");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad;
    adapter->GetDesc1(&ad);
    std::printf("adapter: %ls (vendor 0x%04x device 0x%04x)\n", ad.Description, ad.VendorId, ad.DeviceId);
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_10_0;
    progress("D3D11CreateDevice");
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, 4,
                                   D3D11_SDK_VERSION, dev, &got, ctx);
    if (hr == E_INVALIDARG)
        hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels + 1, 3,
                               D3D11_SDK_VERSION, dev, &got, ctx);
    progress("D3D11CreateDevice done");
    adapter->Release();
    report("D3D11CreateDevice(VIDEO_SUPPORT | BGRA_SUPPORT)", hr);
    if (FAILED(hr)) return false;
    std::printf("  feature level 0x%x\n", (unsigned)got);
    return true;
}

// ---------------------------------------------------------------------------
// BMP / YUV files.

static bool writeBmp(const std::string &path, const std::vector<uint8_t> &bgra, UINT w, UINT h)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) { std::printf("FAIL cannot write %s\n", path.c_str()); return false; }
    BITMAPFILEHEADER fh = {};
    BITMAPINFOHEADER ih = {};
    const DWORD bytes = (DWORD)w * h * 4u;
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + bytes;
    ih.biSize = sizeof(ih);
    ih.biWidth = (LONG)w;
    ih.biHeight = -(LONG)h;                     // top-down
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = bytes;
    std::fwrite(&fh, sizeof(fh), 1, f);
    std::fwrite(&ih, sizeof(ih), 1, f);
    std::fwrite(bgra.data(), 1, bytes, f);
    std::fclose(f);
    std::printf("  wrote %s\n", path.c_str());
    return true;
}

static uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// Packed NV12 (w x h luma, then w x h/2 interleaved chroma) to BGRA, BT.601 limited range.
static void nv12ToBgra(const std::vector<uint8_t> &nv12, UINT w, UINT h, std::vector<uint8_t> &bgra)
{
    bgra.resize((size_t)w * h * 4u);
    const uint8_t *Y = nv12.data(), *UV = nv12.data() + (size_t)w * h;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const int c = Y[(size_t)y * w + x] - 16;
            const int d = UV[(size_t)(y / 2) * w + (x & ~1u)] - 128;
            const int e = UV[(size_t)(y / 2) * w + (x & ~1u) + 1] - 128;
            uint8_t *p = &bgra[((size_t)y * w + x) * 4u];
            p[0] = clamp8((298 * c + 516 * d + 128) >> 8);
            p[1] = clamp8((298 * c - 100 * d - 208 * e + 128) >> 8);
            p[2] = clamp8((298 * c + 409 * e + 128) >> 8);
            p[3] = 255;
        }
}

// ---------------------------------------------------------------------------
// Video processor: one NV12 texture slice -> BGRA, read back.
// src: the visible rectangle within the slice.

static bool vpToBgra(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, UINT slice,
                     const RECT &src, std::vector<uint8_t> &bgra)
{
    const UINT w = (UINT)(src.right - src.left), h = (UINT)(src.bottom - src.top);
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    ID3D11VideoDevice *vd = nullptr;
    ID3D11VideoContext *vc = nullptr;
    ID3D11VideoProcessorEnumerator *en = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    ID3D11Texture2D *out = nullptr, *staging = nullptr, *copy = nullptr;
    ID3D11VideoProcessorInputView *iv = nullptr;
    ID3D11VideoProcessorOutputView *ov = nullptr;
    bool ok = false;
    HRESULT hr;
    do {
        if (!report("vp: QueryInterface(ID3D11VideoDevice)", dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&vd))) break;
        if (!report("vp: QueryInterface(ID3D11VideoContext)", ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void **)&vc))) break;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputFrameRate = {25, 1};
        cd.InputWidth = td.Width;
        cd.InputHeight = td.Height;
        cd.OutputFrameRate = {25, 1};
        cd.OutputWidth = w;
        cd.OutputHeight = h;
        cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        progress("CreateVideoProcessorEnumerator");
        if (!report("vp: CreateVideoProcessorEnumerator", vd->CreateVideoProcessorEnumerator(&cd, &en))) break;
        progress("CreateVideoProcessor");
        if (!report("vp: CreateVideoProcessor(rate conversion 0)", vd->CreateVideoProcessor(en, 0, &vp))) break;

        D3D11_TEXTURE2D_DESC od = {};
        od.Width = w;
        od.Height = h;
        od.MipLevels = 1;
        od.ArraySize = 1;
        od.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        od.SampleDesc.Count = 1;
        od.Usage = D3D11_USAGE_DEFAULT;
        od.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (!report("vp: CreateTexture2D(BGRA render target)", dev->CreateTexture2D(&od, nullptr, &out))) break;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (!report("vp: CreateVideoProcessorOutputView", vd->CreateVideoProcessorOutputView(out, en, &ovd, &ov))) break;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = slice;
        hr = vd->CreateVideoProcessorInputView(tex, en, &ivd, &iv);
        report("vp: CreateVideoProcessorInputView(source slice)", hr);
        if (FAILED(hr)) {
            // Again on a copy of the slice in a plain NV12 texture.
            --g_failures;
            std::printf("  vp: retrying on a copy of the slice (not counted as a failure yet)\n");
            D3D11_TEXTURE2D_DESC cdsc = td;
            cdsc.ArraySize = 1;
            cdsc.MipLevels = 1;
            cdsc.MiscFlags = 0;
            cdsc.CPUAccessFlags = 0;
            cdsc.Usage = D3D11_USAGE_DEFAULT;
            cdsc.BindFlags = D3D11_BIND_DECODER;
            if (FAILED(dev->CreateTexture2D(&cdsc, nullptr, &copy))) {
                cdsc.BindFlags = 0;
                if (!report("vp: CreateTexture2D(NV12 copy)", dev->CreateTexture2D(&cdsc, nullptr, &copy))) break;
            }
            ctx->CopySubresourceRegion(copy, 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, td.MipLevels), nullptr);
            ivd.Texture2D.ArraySlice = 0;
            if (!report("vp: CreateVideoProcessorInputView(copy)", vd->CreateVideoProcessorInputView(copy, en, &ivd, &iv))) break;
        }

        vc->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vc->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &src);
        const RECT dst = {0, 0, (LONG)w, (LONG)h};
        vc->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst);
        vc->VideoProcessorSetOutputTargetRect(vp, TRUE, &dst);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs = {};
        inCs.YCbCr_Matrix = 0;                  // BT.601
        inCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs = {};
        outCs.RGB_Range = 0;                    // 0-255
        vc->VideoProcessorSetStreamColorSpace(vp, 0, &inCs);
        vc->VideoProcessorSetOutputColorSpace(vp, &outCs);
        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = iv;
        progress("VideoProcessorBlt");
        if (!report("vp: VideoProcessorBlt(NV12 -> BGRA)", vc->VideoProcessorBlt(vp, ov, 0, 1, &stream))) break;

        D3D11_TEXTURE2D_DESC sd = od;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (!report("vp: CreateTexture2D(BGRA staging)", dev->CreateTexture2D(&sd, nullptr, &staging))) break;
        ctx->CopyResource(staging, out);
        D3D11_MAPPED_SUBRESOURCE m;
        progress("Map(BGRA staging)");
        if (!report("vp: Map(BGRA staging)", ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) break;
        progress("Map(BGRA staging) done");
        bgra.resize((size_t)w * h * 4u);
        for (UINT y = 0; y < h; ++y)
            std::memcpy(&bgra[(size_t)y * w * 4u], (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4u);
        ctx->Unmap(staging, 0);
        ok = true;
    } while (0);
    SafeRelease(iv); SafeRelease(ov); SafeRelease(copy); SafeRelease(staging); SafeRelease(out);
    SafeRelease(vp); SafeRelease(en); SafeRelease(vc); SafeRelease(vd);
    return ok;
}

// ---------------------------------------------------------------------------
// --probe

static int probe(const wchar_t *adapterName)
{
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    if (!createDevice(adapterName, &dev, &ctx)) return 1;
    ID3D11VideoDevice *vd = nullptr;
    ID3D11VideoContext *vc = nullptr;
    if (!report("QueryInterface(ID3D11VideoDevice)", dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&vd))) {
        std::printf("RESULT FAIL: no ID3D11VideoDevice\n");
        return 1;
    }
    report("QueryInterface(ID3D11VideoContext)", ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void **)&vc));

    // Decoder profiles.
    const UINT nProfiles = vd->GetVideoDecoderProfileCount();
    std::printf("  GetVideoDecoderProfileCount = %u\n", nProfiles);
    if (!nProfiles) { std::printf("  FAIL no decoder profile\n"); ++g_failures; }
    bool haveH264 = false;
    for (UINT i = 0; i < nProfiles; ++i) {
        GUID g = {};
        const HRESULT hr = vd->GetVideoDecoderProfile(i, &g);
        char what[64];
        std::snprintf(what, sizeof(what), "GetVideoDecoderProfile(%u)", i);
        report(what, hr);
        if (SUCCEEDED(hr)) std::printf("    %s %s\n", guidStr(g).c_str(), profileName(g));
        if (SUCCEEDED(hr) && g == kProfileH264VldNoFgt) haveH264 = true;
    }
    if (!haveH264) { std::printf("  FAIL D3D11_DECODER_PROFILE_H264_VLD_NOFGT not listed\n"); ++g_failures; }

    BOOL nv12 = FALSE;
    report("CheckVideoDecoderFormat(H264_VLD_NOFGT, NV12)", vd->CheckVideoDecoderFormat(&kProfileH264VldNoFgt, DXGI_FORMAT_NV12, &nv12));
    std::printf("    supported = %d\n", nv12);
    if (!nv12) { std::printf("  FAIL NV12 output not supported\n"); ++g_failures; }
    BOOL p010 = FALSE;
    vd->CheckVideoDecoderFormat(&kProfileH264VldNoFgt, DXGI_FORMAT_P010, &p010);
    std::printf("    (P010 supported = %d, informational)\n", p010);

    // What decoder MFTs check before they use the device.
    for (DXGI_FORMAT f : {DXGI_FORMAT_NV12, DXGI_FORMAT_B8G8R8A8_UNORM}) {
        UINT fs = 0;
        char what[64];
        std::snprintf(what, sizeof(what), "CheckFormatSupport(%s)", formatName(f));
        report(what, dev->CheckFormatSupport(f, &fs));
        std::printf("    0x%08x%s%s%s%s\n", fs, fs & D3D11_FORMAT_SUPPORT_TEXTURE2D ? " TEXTURE2D" : "",
                    fs & D3D11_FORMAT_SUPPORT_DECODER_OUTPUT ? " DECODER_OUTPUT" : "",
                    fs & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT ? " VP_INPUT" : "",
                    fs & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT ? " VP_OUTPUT" : "");
        if (f == DXGI_FORMAT_NV12 && !(fs & D3D11_FORMAT_SUPPORT_DECODER_OUTPUT)) {
            std::printf("    FAIL NV12 without D3D11_FORMAT_SUPPORT_DECODER_OUTPUT\n");
            ++g_failures;
        }
    }

    D3D11_VIDEO_DECODER_DESC desc = {};
    desc.Guid = kProfileH264VldNoFgt;
    desc.SampleWidth = 1920;
    desc.SampleHeight = 1080;
    desc.OutputFormat = DXGI_FORMAT_NV12;
    UINT nConfigs = 0;
    report("GetVideoDecoderConfigCount(1920x1080 NV12)", vd->GetVideoDecoderConfigCount(&desc, &nConfigs));
    std::printf("    count = %u\n", nConfigs);
    D3D11_VIDEO_DECODER_CONFIG chosen = {};
    bool haveConfig = false;
    for (UINT i = 0; i < nConfigs; ++i) {
        D3D11_VIDEO_DECODER_CONFIG c = {};
        char what[64];
        std::snprintf(what, sizeof(what), "GetVideoDecoderConfig(%u)", i);
        if (!report(what, vd->GetVideoDecoderConfig(&desc, i, &c))) continue;
        std::printf("    BitstreamRaw %u MBcontrolRasterOrder %u ResidDiffHost %u SpatialResid8 %u Resid8Subtraction %u\n"
                    "    SpatialHost8or9Clipping %u SpatialResidInterleaved %u IntraResidUnsigned %u ResidDiffAccelerator %u\n"
                    "    HostInverseScan %u SpecificIDCT %u 4GroupedCoefs %u MinRenderTargetBuffCount %u DecoderSpecific %u\n"
                    "    BitstreamEncryption %s\n",
                    c.ConfigBitstreamRaw, c.ConfigMBcontrolRasterOrder, c.ConfigResidDiffHost, c.ConfigSpatialResid8,
                    c.ConfigResid8Subtraction, c.ConfigSpatialHost8or9Clipping, c.ConfigSpatialResidInterleaved,
                    c.ConfigIntraResidUnsigned, c.ConfigResidDiffAccelerator, c.ConfigHostInverseScan,
                    c.ConfigSpecificIDCT, c.Config4GroupedCoefs, c.ConfigMinRenderTargetBuffCount,
                    c.ConfigDecoderSpecific, guidStr(c.guidConfigBitstreamEncryption).c_str());
        if (!haveConfig || c.ConfigBitstreamRaw == 2) { chosen = c; haveConfig = true; }
    }
    if (!haveConfig) { std::printf("  FAIL no decoder configuration\n"); ++g_failures; }

    ID3D11VideoDecoder *dec = nullptr;
    if (haveConfig) {
        std::printf("  using the configuration with ConfigBitstreamRaw %u\n", chosen.ConfigBitstreamRaw);
        progress("CreateVideoDecoder");
        if (report("CreateVideoDecoder(H264 1920x1080 NV12)", vd->CreateVideoDecoder(&desc, &chosen, &dec))) {
            HANDLE h = nullptr;
            report("ID3D11VideoDecoder::GetDriverHandle", dec->GetDriverHandle(&h));
            std::printf("    driver handle %p\n", h);
        }
    }

    // Output views on an NV12 texture array.
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 1920;
    td.Height = 1088;
    td.MipLevels = 1;
    td.ArraySize = 8;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DECODER;
    ID3D11Texture2D *arr = nullptr;
    if (report("CreateTexture2D(NV12 1920x1088, ArraySize 8, BIND_DECODER)", dev->CreateTexture2D(&td, nullptr, &arr))) {
        for (UINT i = 0; i < td.ArraySize; ++i) {
            D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vdesc = {};
            vdesc.DecodeProfile = kProfileH264VldNoFgt;
            vdesc.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
            vdesc.Texture2D.ArraySlice = i;
            ID3D11VideoDecoderOutputView *view = nullptr;
            char what[64];
            std::snprintf(what, sizeof(what), "CreateVideoDecoderOutputView(slice %u)", i);
            report(what, vd->CreateVideoDecoderOutputView(arr, &vdesc, &view));
            SafeRelease(view);
        }
    }

    // Video processor enumerator for 1920x1080.
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = {30, 1};
    cd.InputWidth = 1920;
    cd.InputHeight = 1080;
    cd.OutputFrameRate = {30, 1};
    cd.OutputWidth = 1920;
    cd.OutputHeight = 1080;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    ID3D11VideoProcessorEnumerator *en = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    if (report("CreateVideoProcessorEnumerator(1920x1080 progressive)", vd->CreateVideoProcessorEnumerator(&cd, &en))) {
        const DXGI_FORMAT fmts[] = {DXGI_FORMAT_NV12, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_P010, DXGI_FORMAT_YUY2,
                                    DXGI_FORMAT_R10G10B10A2_UNORM};
        const struct { DXGI_FORMAT f; bool in, out; } expect[] = {
            {DXGI_FORMAT_NV12, true, false}, {DXGI_FORMAT_B8G8R8A8_UNORM, true, true},
            {DXGI_FORMAT_R8G8B8A8_UNORM, true, true}, {DXGI_FORMAT_B8G8R8X8_UNORM, false, true},
        };
        for (DXGI_FORMAT f : fmts) {
            UINT flags = 0;
            const HRESULT hr = en->CheckVideoProcessorFormat(f, &flags);
            std::printf("  CheckVideoProcessorFormat(%-10s) 0x%08lx flags 0x%x%s%s\n", formatName(f), (unsigned long)hr,
                        flags, flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT ? " input" : "",
                        flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT ? " output" : "");
            for (const auto &e : expect)
                if (e.f == f && ((e.in && !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) ||
                                 (e.out && !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)))) {
                    std::printf("    FAIL expected%s%s\n", e.in ? " input" : "", e.out ? " output" : "");
                    ++g_failures;
                }
        }
        D3D11_VIDEO_PROCESSOR_CAPS caps = {};
        if (report("GetVideoProcessorCaps", en->GetVideoProcessorCaps(&caps)))
            std::printf("    DeviceCaps 0x%x FeatureCaps 0x%x FilterCaps 0x%x InputFormatCaps 0x%x AutoStreamCaps 0x%x\n"
                        "    StereoCaps 0x%x RateConversionCapsCount %u MaxInputStreams %u MaxStreamStates %u\n",
                        caps.DeviceCaps, caps.FeatureCaps, caps.FilterCaps, caps.InputFormatCaps, caps.AutoStreamCaps,
                        caps.StereoCaps, caps.RateConversionCapsCount, caps.MaxInputStreams, caps.MaxStreamStates);
        D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rc = {};
        if (report("GetVideoProcessorRateConversionCaps(0)", en->GetVideoProcessorRateConversionCaps(0, &rc)))
            std::printf("    PastFrames %u FutureFrames %u ProcessorCaps 0x%x ITelecineCaps 0x%x CustomRateCount %u\n",
                        rc.PastFrames, rc.FutureFrames, rc.ProcessorCaps, rc.ITelecineCaps, rc.CustomRateCount);
        progress("CreateVideoProcessor");
        report("CreateVideoProcessor(rate conversion 0)", vd->CreateVideoProcessor(en, 0, &vp));
    }

    // One real blit: an NV12 grey ramp (Y 16..235 left to right, U = V = 128).
    {
        std::printf("  VideoProcessorBlt test: NV12 256x64 grey ramp -> BGRA\n");
        const UINT w = 256, h = 64;
        std::vector<uint8_t> nv12((size_t)w * h * 3u / 2u, 128);
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) nv12[(size_t)y * w + x] = (uint8_t)(16 + x * 219 / (w - 1));
        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = w;
        rd.Height = h;
        rd.MipLevels = 1;
        rd.ArraySize = 1;
        rd.Format = DXGI_FORMAT_NV12;
        rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SUBRESOURCE_DATA init = {nv12.data(), w, 0};
        ID3D11Texture2D *ramp = nullptr;
        if (report("CreateTexture2D(NV12 256x64 with data)", dev->CreateTexture2D(&rd, &init, &ramp))) {
            std::vector<uint8_t> bgra;
            const RECT src = {0, 0, (LONG)w, (LONG)h};
            if (vpToBgra(dev, ctx, ramp, 0, src, bgra)) {
                bool good = true;
                int prev = -1;
                std::printf("    row 32, x = 0, 64, 128, 192, 255 (B,G,R):");
                for (UINT x : {0u, 64u, 128u, 192u, 255u}) {
                    const uint8_t *p = &bgra[((size_t)32 * w + x) * 4u];
                    std::printf(" (%u,%u,%u)", p[0], p[1], p[2]);
                    if (std::abs(p[0] - p[1]) > 8 || std::abs(p[1] - p[2]) > 8 || p[1] < prev) good = false;
                    prev = p[1];
                }
                const uint8_t *first = &bgra[(size_t)32 * w * 4u], *last = &bgra[((size_t)32 * w + w - 1) * 4u];
                if (first[1] > 24 || last[1] < 231) good = false;  // black to white (limited -> full range)
                std::printf("\n    %s\n", good ? "ramp ok (grey, black to white, increasing)" : "FAIL ramp wrong");
                if (!good) ++g_failures;
            }
        }
        SafeRelease(ramp);
    }

    SafeRelease(vp); SafeRelease(en); SafeRelease(arr); SafeRelease(dec);
    SafeRelease(vc); SafeRelease(vd); SafeRelease(ctx); SafeRelease(dev);
    std::printf("RESULT %s (%d failing step%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Annex B access units.

struct Span { size_t off, len; };

static std::vector<Span> splitAccessUnits(const std::vector<uint8_t> &d, unsigned *nalCount)
{
    struct Nal { size_t begin, payload; };
    std::vector<Nal> nals;
    for (size_t i = 0; i + 3 <= d.size();) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            const size_t begin = (i > 0 && d[i - 1] == 0) ? i - 1 : i;
            nals.push_back({begin, i + 3});
            i += 3;
        } else ++i;
    }
    *nalCount = (unsigned)nals.size();
    std::vector<Span> aus;
    if (nals.empty()) return aus;
    size_t auStart = nals[0].begin;
    bool haveVcl = false;
    for (const Nal &n : nals) {
        if (n.payload >= d.size()) break;
        const unsigned type = d[n.payload] & 0x1f;
        const bool vcl = type == 1 || type == 5;
        bool newAu = false;
        if (haveVcl) {
            if (type == 9 || type == 7 || type == 8 || type == 6 || (type >= 14 && type <= 18)) newAu = true;
            // first_mb_in_slice == 0: ue(v) "1", the first bit after the header.
            else if (vcl && n.payload + 1 < d.size() && (d[n.payload + 1] & 0x80)) newAu = true;
        }
        if (newAu) {
            aus.push_back({auStart, n.begin - auStart});
            auStart = n.begin;
            haveVcl = false;
        }
        if (vcl) haveVcl = true;
    }
    aus.push_back({auStart, d.size() - auStart});
    return aus;
}

// HEVC Annex B access units: a new one at a VPS/SPS/PPS/AUD/prefix SEI or
// reserved prefix NAL after a slice, or at a slice with
// first_slice_segment_in_pic_flag (the first bit after the 2-byte header).
static std::vector<Span> splitHevcAccessUnits(const std::vector<uint8_t> &d, unsigned *nalCount)
{
    struct Nal { size_t begin, payload; };
    std::vector<Nal> nals;
    for (size_t i = 0; i + 3 <= d.size();) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            const size_t begin = (i > 0 && d[i - 1] == 0) ? i - 1 : i;
            nals.push_back({begin, i + 3});
            i += 3;
        } else ++i;
    }
    *nalCount = (unsigned)nals.size();
    std::vector<Span> aus;
    if (nals.empty()) return aus;
    size_t auStart = nals[0].begin;
    bool haveVcl = false;
    for (const Nal &n : nals) {
        if (n.payload + 2 >= d.size()) break;
        const unsigned type = (d[n.payload] >> 1) & 0x3f;
        const bool vcl = type < 32;
        bool newAu = false;
        if (haveVcl) {
            if ((type >= 32 && type <= 35) || type == 39 || (type >= 41 && type <= 44) || (type >= 48 && type <= 55))
                newAu = true;
            else if (vcl && (d[n.payload + 2] & 0x80)) newAu = true;
        }
        if (newAu) {
            aus.push_back({auStart, n.begin - auStart});
            auStart = n.begin;
            haveVcl = false;
        }
        if (vcl) haveVcl = true;
    }
    aus.push_back({auStart, d.size() - auStart});
    return aus;
}

// The coded size from the first HEVC SPS (pic_width/height_in_luma_samples):
// the HEVC Video Extension decoder takes no output type before it knows the
// size (SetOutputType = MF_E_TRANSFORM_TYPE_NOT_SET with a 0x0 input type).
struct BitReader {
    std::vector<uint8_t> b;
    size_t pos = 0;
    bool bad = false;
    unsigned bit()
    {
        if (pos >= b.size() * 8) { bad = true; return 0; }
        const unsigned v = (b[pos >> 3] >> (7 - (pos & 7))) & 1u;
        ++pos;
        return v;
    }
    unsigned bits(unsigned n) { unsigned v = 0; while (n--) v = (v << 1) | bit(); return v; }
    unsigned ue()
    {
        unsigned zeros = 0;
        while (!bit() && !bad) if (++zeros > 31) { bad = true; return 0; }
        return zeros ? (1u << zeros) - 1u + bits(zeros) : 0u;
    }
};

static bool hevcSpsSize(const std::vector<uint8_t> &d, UINT *w, UINT *h)
{
    for (size_t i = 0; i + 5 < d.size(); ++i) {
        if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1 || ((d[i + 3] >> 1) & 0x3f) != 33) continue;
        BitReader r;
        for (size_t k = i + 5, zeros = 0; k < d.size() && r.b.size() < 512; ++k) {
            if (zeros >= 2 && d[k] == 3) { zeros = 0; continue; }      // emulation prevention
            if (zeros >= 2 && d[k] <= 2) break;                       // next start code
            zeros = d[k] == 0 ? zeros + 1 : 0;
            r.b.push_back(d[k]);
        }
        r.bits(4);                                  // sps_video_parameter_set_id
        const unsigned maxSubLayers = r.bits(3);    // sps_max_sub_layers_minus1
        r.bits(1);                                  // sps_temporal_id_nesting_flag
        r.bits(8);                                  // general profile space, tier, idc
        r.bits(32);                                 // general_profile_compatibility_flags
        r.bits(16); r.bits(16); r.bits(16);         // 48 bits of constraint flags
        r.bits(8);                                  // general_level_idc
        bool profilePresent[8] = {}, levelPresent[8] = {};
        for (unsigned s = 0; s < maxSubLayers; ++s) { profilePresent[s] = r.bit(); levelPresent[s] = r.bit(); }
        if (maxSubLayers) for (unsigned s = maxSubLayers; s < 8; ++s) r.bits(2);
        for (unsigned s = 0; s < maxSubLayers; ++s) {
            if (profilePresent[s]) { r.bits(8); r.bits(32); r.bits(16); r.bits(16); r.bits(16); }
            if (levelPresent[s]) r.bits(8);
        }
        r.ue();                                     // sps_seq_parameter_set_id
        if (r.ue() == 3) r.bit();                   // chroma_format_idc, separate_colour_plane_flag
        const unsigned pw = r.ue(), ph = r.ue();
        if (r.bad || !pw || !ph || pw > 16384 || ph > 16384) return false;
        *w = pw;
        *h = ph;
        return true;
    }
    return false;
}

// MPEG-1/2 elementary stream: one sample per picture, the sequence and GOP
// headers in front of it going with it. The coded size from the first
// sequence header.
static std::vector<Span> splitMpegPictures(const std::vector<uint8_t> &d, unsigned *count, UINT *w, UINT *h)
{
    std::vector<Span> units;
    *count = 0;
    size_t unitStart = SIZE_MAX;
    bool havePicture = false;
    for (size_t i = 0; i + 4 <= d.size(); ++i) {
        if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1) continue;
        const uint8_t code = d[i + 3];
        ++*count;
        if (code == 0xB3 && !*w && i + 7 <= d.size()) {
            *w = ((UINT)d[i + 4] << 4) | (d[i + 5] >> 4);
            *h = ((UINT)(d[i + 5] & 15) << 8) | d[i + 6];
        }
        if (code == 0xB3 || code == 0xB8 || code == 0x00) {
            if (unitStart == SIZE_MAX) unitStart = i;
            else if (havePicture) {
                units.push_back({unitStart, i - unitStart});
                unitStart = i;
                havePicture = false;
            }
            if (code == 0x00) havePicture = true;
        }
        i += 3;
    }
    if (unitStart != SIZE_MAX) units.push_back({unitStart, d.size() - unitStart});
    return units;
}

static unsigned le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

// IVF (VP8 / VP9): one sample per frame record (a VP9 superframe stays one sample).
static std::vector<Span> splitIvf(const std::vector<uint8_t> &d, char fourcc[5], UINT *w, UINT *h)
{
    std::vector<Span> frames;
    fourcc[0] = 0;
    if (d.size() < 32 || std::memcmp(d.data(), "DKIF", 4)) return frames;
    std::memcpy(fourcc, &d[8], 4);
    fourcc[4] = 0;
    *w = le16(&d[12]);
    *h = le16(&d[14]);
    size_t pos = le16(&d[6]) ? le16(&d[6]) : 32u;
    while (pos + 12 <= d.size()) {
        const size_t len = le32(&d[pos]);
        if (len == 0 || pos + 12 + len > d.size()) break;
        frames.push_back({pos + 12, len});
        pos += 12 + len;
    }
    return frames;
}

// MSB-first bit reader over a buffer (picture headers of H.263 / FLV1).
static unsigned readBits(const uint8_t *p, size_t n, size_t *bit, unsigned count)
{
    unsigned v = 0;
    for (unsigned k = 0; k < count; ++k, ++*bit) {
        const size_t byte = *bit / 8;
        v = v << 1 | (byte < n ? (p[byte] >> (7 - *bit % 8)) & 1u : 0u);
    }
    return v;
}

// ITU-T H.263 stream: one sample per picture, from its (byte-aligned) picture
// start code 0000 0000 0000 0000 1000 00 to the next. The size from the
// first picture's source format (5.1.3; PLUSTYPE pictures give none here).
static std::vector<Span> splitH263Pictures(const std::vector<uint8_t> &d, UINT *w, UINT *h)
{
    static const UINT kSizes[6][2] = { {0, 0}, {128, 96}, {176, 144}, {352, 288}, {704, 576}, {1408, 1152} };
    std::vector<Span> units;
    size_t start = SIZE_MAX;
    for (size_t i = 0; i + 3 <= d.size(); ++i) {
        if (d[i] != 0 || d[i + 1] != 0 || (d[i + 2] & 0xFC) != 0x80) continue;
        if (start != SIZE_MAX) units.push_back({start, i - start});
        start = i;
        if (!*w) {
            size_t bit = 30;   // PSC 22, TR 8
            readBits(&d[i], d.size() - i, &bit, 5);   // 1 0, split, document camera, freeze
            const unsigned fmt = readBits(&d[i], d.size() - i, &bit, 3);
            if (fmt >= 1 && fmt <= 5) { *w = kSizes[fmt][0]; *h = kSizes[fmt][1]; }
        }
        i += 2;
    }
    if (start != SIZE_MAX) units.push_back({start, d.size() - start});
    return units;
}

// FLV file with Sorenson Spark video (codec id 2): one sample per video tag,
// its data after the one-byte video tag header. The size from the first
// picture header (PSC 17, version 5, TR 8, format 3; 0 / 1: explicit 8 / 16
// bit width and height).
static std::vector<Span> splitFlvTags(const std::vector<uint8_t> &d, UINT *w, UINT *h)
{
    static const UINT kSizes[7][2] = { {0, 0}, {0, 0}, {352, 288}, {176, 144}, {128, 96}, {320, 240}, {160, 120} };
    std::vector<Span> units;
    if (d.size() < 13 || std::memcmp(d.data(), "FLV", 3)) return units;
    size_t at = 13;
    while (at + 11 <= d.size()) {
        const size_t size = (size_t)d[at + 1] << 16 | (size_t)d[at + 2] << 8 | d[at + 3];
        if (at + 11 + size + 4 > d.size()) break;
        if (d[at] == 9 && size >= 2 && (d[at + 11] & 0x0F) == 2) {
            const size_t off = at + 12;
            units.push_back({off, size - 1});
            if (!*w) {
                size_t bit = 30;   // PSC 17, version 5, TR 8
                const unsigned fmt = readBits(&d[off], size - 1, &bit, 3);
                if (fmt <= 1) {
                    const unsigned b = fmt ? 16 : 8;
                    *w = readBits(&d[off], size - 1, &bit, b);
                    *h = readBits(&d[off], size - 1, &bit, b);
                } else if (fmt <= 6) {
                    *w = kSizes[fmt][0];
                    *h = kSizes[fmt][1];
                }
            }
        }
        at += 11 + size + 4;
    }
    return units;
}

// MPEG-4 Part 2 elementary stream: one sample per VOP (0x1B6), the headers in
// front of it (VOS / VO / VOL / GOV) going with it. *seqLen: the bytes before
// the first VOP (MF_MT_MPEG_SEQUENCE_HEADER). The size from the first
// rectangular VOL (ISO/IEC 14496-2 6.2.3).
static bool mpeg4VolSize(const uint8_t *p, size_t n, UINT *w, UINT *h)
{
    size_t bit = 0;
    auto get = [&](unsigned k) -> unsigned {
        unsigned v = 0;
        for (unsigned j = 0; j < k; ++j, ++bit)
            v = (v << 1) | (bit / 8 < n ? (p[bit / 8] >> (7 - bit % 8)) & 1u : 0u);
        return v;
    };
    get(1);                                     // random_accessible_vol
    get(8);                                     // video_object_type_indication
    unsigned verid = 1;
    if (get(1)) { verid = get(4); get(3); }     // is_object_layer_identifier
    if (get(4) == 15) get(16);                  // aspect_ratio_info, extended PAR
    if (get(1)) {                               // vol_control_parameters
        get(3);                                 // chroma_format, low_delay
        if (get(1)) get(79);                    // vbv_parameters
    }
    const unsigned shape = get(2);
    if (shape == 3 && verid != 1) get(4);
    get(1);
    const unsigned res = get(16);               // vop_time_increment_resolution
    get(1);
    if (get(1)) {                               // fixed_vop_rate
        unsigned bits = 1;
        while ((1u << bits) < res) ++bits;
        get(bits);
    }
    if (shape != 0) return false;
    get(1);
    *w = get(13);
    get(1);
    *h = get(13);
    return bit / 8 <= n && *w && *h;
}

static std::vector<Span> splitMpeg4Vops(const std::vector<uint8_t> &d, unsigned *count, UINT *w, UINT *h, size_t *seqLen)
{
    std::vector<Span> units;
    *count = 0;
    *seqLen = 0;
    size_t unitStart = 0;
    bool haveVop = false;
    for (size_t i = 0; i + 4 <= d.size(); ++i) {
        if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1) continue;
        const uint8_t code = d[i + 3];
        ++*count;
        if (code >= 0x20 && code <= 0x2F && !*w) mpeg4VolSize(&d[i + 4], d.size() - i - 4, w, h);
        // a header or a VOP after a VOP ends the unit
        if (code == 0xB6 || code == 0xB0 || code == 0xB3 || code <= 0x2F) {
            if (haveVop) {
                units.push_back({unitStart, i - unitStart});
                unitStart = i;
                haveVop = false;
            }
            if (code == 0xB6) {
                if (units.empty() && !*seqLen) *seqLen = i;
                haveVop = true;
            }
        }
        i += 3;
    }
    if (haveVop) units.push_back({unitStart, d.size() - unitStart});
    return units;
}

// Concatenated JPEG images (MJPEG): each from its SOI through its EOI, found
// by walking the markers (segment lengths, entropy-coded data up to the
// next marker that is not a stuffed 0xFF00 or a restart marker). The size
// from the first frame header (SOF0..15 but DHT, JPG, DAC).
static std::vector<Span> splitJpegImages(const std::vector<uint8_t> &d, UINT *w, UINT *h)
{
    std::vector<Span> images;
    size_t i = 0;
    while (i + 4 <= d.size()) {
        if (d[i] != 0xFF || d[i + 1] != 0xD8) { ++i; continue; }
        const size_t start = i;
        size_t p = i + 2;
        bool done = false;
        while (!done && p + 2 <= d.size()) {
            if (d[p] != 0xFF) { p = d.size(); break; }
            const uint8_t m = d[p + 1];
            if (m == 0xFF) { ++p; continue; }                       // fill byte
            if (m == 0xD9) { p += 2; done = true; break; }          // (the last image's EOI ends the file)
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { p += 2; continue; }
            if (p + 4 > d.size()) { p = d.size(); break; }
            const size_t len = ((size_t)d[p + 2] << 8) | d[p + 3];
            if (len < 2 || p + 2 + len > d.size()) { p = d.size(); break; }
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC && !*w && len >= 7) {
                *h = ((UINT)d[p + 5] << 8) | d[p + 6];
                *w = ((UINT)d[p + 7] << 8) | d[p + 8];
            }
            p += 2 + len;
            if (m == 0xDA) {                                        // entropy-coded data
                while (p + 1 < d.size() && !(d[p] == 0xFF && d[p + 1] != 0x00 && !(d[p + 1] >= 0xD0 && d[p + 1] <= 0xD7)))
                    ++p;
            }
        }
        if (!done) break;
        images.push_back({start, p - start});
        i = p;
    }
    return images;
}

// ---------------------------------------------------------------------------
// --decode

struct Frame { int n; UINT w, h; uint32_t crc; };

struct Decoder {
    bool sw = false, verbose = false, dxvaSeen = false, nonDxvaSeen = false;
    UINT32 direct = 0;
    bool mjpeg = false;
    VeTranscode transcode;
    IMFDXGIBuffer *held = nullptr;
    RECT heldArea = {};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    IMFTransform *mft = nullptr;
    // Output type.
    UINT frameW = 0, frameH = 0;            // MF_MT_FRAME_SIZE
    RECT vis = {};                          // visible area
    LONG stride = 0;                        // MF_MT_DEFAULT_STRIDE (software buffers)
    UINT bpc = 1;                           // bytes a sample: 1 NV12, 2 P010 (10-bit streams)
    bool providesSamples = false;
    DWORD outCb = 0;
    // Readback.
    ID3D11Texture2D *staging = nullptr;
    D3D11_TEXTURE2D_DESC stagingDesc = {};
    std::vector<Frame> frames;
    std::string dumpDir;
    double readbackMs = 0.0;
    bool bmpDone = false;
    int maxFrames = 0;
    // --ref-dir: pixel compare against the frames a --sw --dump-dir run wrote.
    std::string refDir;
    int tolerance = 0;                      // largest |difference| per sample allowed (0: exact)
    int pixelMismatches = 0, pixelCompared = 0, pixelMissing = 0;
};

// One frame against DIR\frame<n>.yuv of the reference run: differing bytes,
// the largest difference and PSNR over Y+UV. A frame passes when its largest
// difference is within the tolerance and, with a tolerance, PSNR is above
// 50 dB (IDCT rounding of MPEG-1/2/4, which IEEE 1180 allows, stays at 1).
static void compareFrame(Decoder &x, int n, const std::vector<uint8_t> &packed)
{
    char name[64];
    std::snprintf(name, sizeof(name), "\\frame%d.yuv", n);
    const std::string path = x.refDir + name;
    std::vector<uint8_t> ref;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (f) {
        std::fseek(f, 0, SEEK_END);
        const long len = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        ref.resize(len > 0 ? (size_t)len : 0u);
        if (!ref.empty() && std::fread(ref.data(), 1, ref.size(), f) != ref.size()) ref.clear();
        std::fclose(f);
    }
    if (ref.size() != packed.size()) {
        std::printf("compare frame %d: reference %s %s\n", n, path.c_str(),
                    ref.empty() ? "missing" : "has another size");
        ++x.pixelMissing;
        ++x.pixelMismatches;
        return;
    }
    size_t differ = 0;
    int maxDiff = 0;
    double sse = 0.0;
    for (size_t i = 0; i < packed.size(); ++i) {
        const int d = (int)packed[i] - (int)ref[i];
        if (d) {
            ++differ;
            const int a = d < 0 ? -d : d;
            if (a > maxDiff) maxDiff = a;
            sse += (double)d * d;
        }
    }
    const double mse = sse / (double)packed.size();
    const double psnr = mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 999.0;
    const bool ok = maxDiff <= x.tolerance && (x.tolerance == 0 || psnr > 50.0);
    ++x.pixelCompared;
    if (!ok) ++x.pixelMismatches;
    std::printf("compare frame %d: %zu of %zu bytes differ, max %d, PSNR %.2f dB -> %s\n", n, differ, packed.size(), maxDiff,
                psnr, ok ? "ok" : "MISMATCH");
}

static uint32_t fnv1a(uint32_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static bool setOutputType(Decoder &x)
{
    IMFMediaType *t = nullptr;
    HRESULT hr = E_FAIL;
    for (DWORD i = 0;; ++i) {
        progress("GetOutputAvailableType");
        hr = x.mft->GetOutputAvailableType(0, i, &t);
        if (FAILED(hr)) break;
        GUID sub = {};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        // NV12, or P010 for a 10-bit stream (HEVC Main 10): the first of the two the MFT lists.
        if (sub == MFVideoFormat_NV12 || sub == MFVideoFormat_P010) {
            x.bpc = sub == MFVideoFormat_P010 ? 2u : 1u;
            break;
        }
        SafeRelease(t);
    }
    if (!t) { std::printf("FAIL GetOutputAvailableType: no NV12 or P010 output type (0x%08lx)\n", (unsigned long)hr); return false; }
    progress("SetOutputType");
    if (x.direct && !x.transcode.bindHint) hr = t->SetUINT32(SUNXI_VIDEO_DIRECT_OUTPUT, x.direct);
    if (SUCCEEDED(hr) && x.transcode.stats) hr = t->SetUINT32(SUNXI_VIDEO_DECODE_TIMING, TRUE);
    if (SUCCEEDED(hr)) hr = x.mft->SetOutputType(0, t, 0);
    if (FAILED(hr)) { std::printf("FAIL SetOutputType(%s) = 0x%08lx\n", x.bpc == 2 ? "P010" : "NV12", (unsigned long)hr); SafeRelease(t); return false; }
    if (x.bpc == 2) std::printf("output type P010 (frames are dumped as packed P010, 16-bit samples)\n");
    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &x.frameW, &x.frameH);
    x.vis = {0, 0, (LONG)x.frameW, (LONG)x.frameH};
    MFVideoArea area = {};
    UINT32 cb = 0;
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof(area), &cb)) && cb == sizeof(area)) {
        x.vis.left = area.OffsetX.value;
        x.vis.top = area.OffsetY.value;
        x.vis.right = x.vis.left + area.Area.cx;
        x.vis.bottom = x.vis.top + area.Area.cy;
    }
    UINT32 s = 0;
    x.stride = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) ? (LONG)s : (LONG)x.frameW;
    SafeRelease(t);
    MFT_OUTPUT_STREAM_INFO si = {};
    x.mft->GetOutputStreamInfo(0, &si);
    x.providesSamples = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    x.outCb = si.cbSize;
    std::printf("output type NV12: frame %ux%u, visible (%ld,%ld)-(%ld,%ld), stride %ld, stream flags 0x%lx%s, cbSize %lu\n",
                x.frameW, x.frameH, x.vis.left, x.vis.top, x.vis.right, x.vis.bottom, (long)x.stride,
                (unsigned long)si.dwFlags, x.providesSamples ? " (MFT provides samples)" : "", (unsigned long)si.cbSize);
    return true;
}

// Retain the buffer alone across DPB rotation and MFT destruction. A pin
// attached only to the IMFSample would be released too early.
static bool checkHeld(Decoder &x)
{
    if (!x.held || x.frames.empty()) return false;
    ID3D11Texture2D *tex = nullptr, *readback = nullptr;
    UINT slice = 0;
    D3D11_TEXTURE2D_DESC desc = {};
    bool ok = false;
    if (SUCCEEDED(x.held->GetSubresourceIndex(&slice)) &&
        SUCCEEDED(x.held->GetResource(__uuidof(ID3D11Texture2D), (void **)&tex))) {
        tex->GetDesc(&desc);
        desc.ArraySize = 1;
        desc.BindFlags = desc.MiscFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(x.dev->CreateTexture2D(&desc, nullptr, &readback))) {
            x.ctx->CopySubresourceRegion(readback, 0, 0, 0, 0, tex, slice, nullptr);
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(x.ctx->Map(readback, 0, D3D11_MAP_READ, 0, &m))) {
                const RECT &r = x.heldArea;
                const UINT h = UINT(r.bottom - r.top), w = UINT(r.right - r.left);
                const auto *p = static_cast<const uint8_t *>(m.pData) + (UINT(r.left) & ~1u);
                uint32_t crc = 2166136261u;
                for (UINT y = 0; y < h; ++y)
                    crc = fnv1a(crc, p + size_t((UINT(r.top) & ~1u) + y) * m.RowPitch, w);
                for (UINT y = 0; y < (h + 1) / 2; ++y)
                    crc = fnv1a(crc, p + size_t(desc.Height + UINT(r.top) / 2 + y) * m.RowPitch, w);
                x.ctx->Unmap(readback, 0);
                ok = crc == x.frames.front().crc;
                std::printf("retained slice %u after decoder release crc %08x %s\n", slice, crc, ok ? "PASS" : "FAIL");
            }
        }
    }
    SafeRelease(readback);
    SafeRelease(tex);
    return ok;
}

// Visible NV12 area from planes (Y at y with pitch, UV at uv with pitch) into
// a packed buffer, and its checksum.
static void takeFrame(Decoder &x, const uint8_t *y, const uint8_t *uv, size_t pitch)
{
    const UINT vw = (UINT)(x.vis.right - x.vis.left), vh = (UINT)(x.vis.bottom - x.vis.top);
    const UINT ox = (UINT)x.vis.left & ~1u, oy = (UINT)x.vis.top & ~1u;
    // Rows of vw samples of x.bpc bytes (P010: 16-bit little-endian, the value in the high ten bits).
    const size_t rb = (size_t)vw * x.bpc, ob = (size_t)ox * x.bpc;
    std::vector<uint8_t> packed(rb * vh + rb * ((vh + 1) / 2));
    for (UINT r = 0; r < vh; ++r) std::memcpy(&packed[(size_t)r * rb], y + (size_t)(oy + r) * pitch + ob, rb);
    for (UINT r = 0; r < (vh + 1) / 2; ++r)
        std::memcpy(&packed[rb * vh + (size_t)r * rb], uv + (size_t)(oy / 2 + r) * pitch + ob, rb);
    const uint32_t crc = fnv1a(2166136261u, packed.data(), packed.size());
    const int n = (int)x.frames.size();
    x.frames.push_back({n, vw, vh, crc});
    std::printf("frame %d %ux%u crc %08x\n", n, vw, vh, crc);
    if (!x.refDir.empty()) compareFrame(x, n, packed);
    if (x.dumpDir.empty()) return;
    char name[64];
    std::snprintf(name, sizeof(name), "\\frame%d.yuv", n);
    const std::string path = x.dumpDir + name;
    if (FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(packed.data(), 1, packed.size(), f);
        std::fclose(f);
    } else std::printf("FAIL cannot write %s\n", path.c_str());
    if (n == 0 && x.bpc == 1) {
        std::vector<uint8_t> bgra;
        nv12ToBgra(packed, vw, vh & ~1u, bgra);
        writeBmp(x.dumpDir + "\\frame0-cpu.bmp", bgra, vw, vh & ~1u);
    }
}

// First frame through the video processor (hardware: the decoder's own
// texture slice; software: the frame uploaded to an NV12 texture).
static void vpBmp(Decoder &x, ID3D11Texture2D *tex, UINT slice, const uint8_t *sysmem, size_t pitch)
{
    if (x.bmpDone || x.dumpDir.empty() || !x.dev || x.bpc != 1) return;   // the BMP paths are NV12 only
    x.bmpDone = true;
    std::printf("first frame through the video processor:\n");
    ID3D11Texture2D *upload = nullptr;
    if (!tex) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = x.frameW;
        d.Height = x.frameH;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_NV12;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SUBRESOURCE_DATA init = {sysmem, (UINT)pitch, 0};
        if (!report("CreateTexture2D(NV12 upload of the software frame)", x.dev->CreateTexture2D(&d, &init, &upload))) return;
        tex = upload;
        slice = 0;
    }
    RECT src = x.vis;
    src.left &= ~1L;
    src.top &= ~1L;
    src.bottom = src.top + ((src.bottom - src.top) & ~1L);
    std::vector<uint8_t> bgra;
    if (vpToBgra(x.dev, x.ctx, tex, slice, src, bgra))
        writeBmp(x.dumpDir + "\\frame0-vp.bmp", bgra, (UINT)(src.right - src.left), (UINT)(src.bottom - src.top));
    SafeRelease(upload);
}

static bool handleSample(Decoder &x, IMFSample *sample)
{
    const double t0 = nowMs();
    if (x.verbose) {
        LONGLONG time = 0, dur = 0;
        const bool ht = SUCCEEDED(sample->GetSampleTime(&time)), hd = SUCCEEDED(sample->GetSampleDuration(&dur));
        std::printf("  sample time %s%.3f s duration %s%.1f ms\n", ht ? "" : "(none) ", time / 1e7, hd ? "" : "(none) ", dur / 1e4);
    }
    IMFMediaBuffer *buf = nullptr;
    HRESULT hr = sample->GetBufferByIndex(0, &buf);
    if (FAILED(hr)) { std::printf("FAIL IMFSample::GetBufferByIndex(0) = 0x%08lx\n", (unsigned long)hr); return false; }
    bool ok = false;
    IMFDXGIBuffer *dx = nullptr;
    if (SUCCEEDED(buf->QueryInterface(__uuidof(IMFDXGIBuffer), (void **)&dx))) {
        ID3D11Texture2D *tex = nullptr;
        UINT sub = 0;
        do {
            if (FAILED(hr = dx->GetResource(__uuidof(ID3D11Texture2D), (void **)&tex))) {
                std::printf("FAIL IMFDXGIBuffer::GetResource(ID3D11Texture2D) = 0x%08lx\n", (unsigned long)hr);
                break;
            }
            if (FAILED(hr = dx->GetSubresourceIndex(&sub))) {
                std::printf("FAIL IMFDXGIBuffer::GetSubresourceIndex = 0x%08lx\n", (unsigned long)hr);
                break;
            }
            D3D11_TEXTURE2D_DESC d;
            tex->GetDesc(&d);
            ID3D11Device *owner = nullptr;
            tex->GetDevice(&owner);
            const bool ours = owner == x.dev;
            SafeRelease(owner);
            const DXGI_FORMAT want = x.bpc == 2 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
            const bool dxva = ours && (d.BindFlags & D3D11_BIND_DECODER) && d.Format == want;
            if (x.direct) {
                const UINT textureHeight = (x.frameH + 15u) & ~15u;
                const bool evenOnly = x.direct == 2 && (textureHeight & 31u);
                const UINT layers = x.direct == 2 && x.mjpeg ? (evenOnly ? 5u : 3u) : (evenOnly ? 11u : 8u);
                if (!dxva || d.Format != DXGI_FORMAT_NV12 || d.ArraySize != layers ||
                    sub >= d.ArraySize || (evenOnly && (sub & 1u)) ||
                    (x.direct == 2 && (d.Width != x.frameW || d.Height != textureHeight)) ||
                    (x.direct == 2 && !(d.BindFlags & D3D11_BIND_VIDEO_ENCODER)) ||
                    MFGetAttributeUINT32(sample, SUNXI_VIDEO_DIRECT_OUTPUT, 0) != x.direct) {
                    std::printf("FAIL expected direct decoder slice at frame %zu\n", x.frames.size());
                    break;
                }
                if (x.transcode.path) {
                    progress("VE2 direct encode");
                    HRESULT encode = x.transcode.Encode(sample, x.frameW, x.frameH);
                    ok = (SUCCEEDED(encode) && x.transcode.stats) || report("VE2 encode decoder slice", encode);
                    if (ok) {
                        x.dxvaSeen = true;
                        x.frames.push_back({(int)x.frames.size(), x.frameW, x.frameH, 0});
                    }
                    break;
                }
                if (!x.held) {
                    x.held = dx;
                    dx->AddRef();
                    x.heldArea = x.vis;
                }
            }
            if (x.frames.empty())
                std::printf("output texture: %ux%u %s ArraySize %u Bind 0x%x Misc 0x%x, subresource %u, %s device -> %s\n",
                            d.Width, d.Height, formatName(d.Format), d.ArraySize, d.BindFlags, d.MiscFlags, sub,
                            ours ? "our" : "ANOTHER", dxva ? "hardware decoding (DXVA)" : "NOT a decoder output texture");
            if (dxva) x.dxvaSeen = true; else x.nonDxvaSeen = true;
            if (!ours || d.Format != want) { std::printf("FAIL cannot read this texture back\n"); break; }
            if (!x.staging || x.stagingDesc.Width != d.Width || x.stagingDesc.Height != d.Height) {
                SafeRelease(x.staging);
                D3D11_TEXTURE2D_DESC s = {};
                s.Width = d.Width;
                s.Height = d.Height;
                s.MipLevels = 1;
                s.ArraySize = 1;
                s.Format = want;
                s.SampleDesc.Count = 1;
                s.Usage = D3D11_USAGE_STAGING;
                s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(hr = x.dev->CreateTexture2D(&s, nullptr, &x.staging))) {
                    std::printf("FAIL CreateTexture2D(%s staging %ux%u) = 0x%08lx\n", formatName(want), d.Width, d.Height, (unsigned long)hr);
                    break;
                }
                x.stagingDesc = s;
            }
            progress("CopySubresourceRegion");
            x.ctx->CopySubresourceRegion(x.staging, 0, 0, 0, 0, tex, sub, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            progress("Map(NV12 staging)");
            if (FAILED(hr = x.ctx->Map(x.staging, 0, D3D11_MAP_READ, 0, &m))) {
                std::printf("FAIL Map(NV12 staging) = 0x%08lx\n", (unsigned long)hr);
                break;
            }
            progress("Map(NV12 staging) done");
            const uint8_t *y = (const uint8_t *)m.pData;
            takeFrame(x, y, y + (size_t)m.RowPitch * d.Height, m.RowPitch);
            x.ctx->Unmap(x.staging, 0);
            vpBmp(x, tex, sub / (d.MipLevels ? d.MipLevels : 1), nullptr, 0);
            ok = true;
        } while (0);
        SafeRelease(tex);
        SafeRelease(dx);
    } else {
        x.nonDxvaSeen = true;
        if (x.frames.empty()) std::printf("output buffer: system memory (no IMFDXGIBuffer) -> software decoding\n");
        IMF2DBuffer *b2 = nullptr;
        BYTE *p = nullptr;
        LONG pitch = 0;
        DWORD len = 0;
        if (SUCCEEDED(buf->QueryInterface(__uuidof(IMF2DBuffer), (void **)&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch))) {
            takeFrame(x, p, p + (size_t)pitch * x.frameH, (size_t)pitch);
            vpBmp(x, nullptr, 0, p, (size_t)pitch);
            b2->Unlock2D();
            ok = true;
        } else if (SUCCEEDED(hr = buf->Lock(&p, nullptr, &len))) {
            pitch = x.stride > 0 ? x.stride : (LONG)x.frameW;
            if ((size_t)len < (size_t)pitch * x.frameH * 3u / 2u)
                std::printf("FAIL output buffer %lu bytes < %ld x %u x 1.5\n", (unsigned long)len, (long)pitch, x.frameH);
            else {
                takeFrame(x, p, p + (size_t)pitch * x.frameH, (size_t)pitch);
                vpBmp(x, nullptr, 0, p, (size_t)pitch);
                ok = true;
            }
            buf->Unlock();
        } else std::printf("FAIL IMFMediaBuffer::Lock = 0x%08lx\n", (unsigned long)hr);
        SafeRelease(b2);
    }
    SafeRelease(buf);
    if (!x.transcode.path) x.readbackMs += nowMs() - t0;
    return ok;
}

// ProcessOutput until MF_E_TRANSFORM_NEED_MORE_INPUT.
// Returns 0 (needs input), 1 (frame limit reached), -1 (error).
static int pullOutputs(Decoder &x)
{
    int changes = 0;
    static bool retriedSampleMode = false;
    IMFSample *own = nullptr;
    IMFMediaBuffer *ownBuf = nullptr;
    int result = -1;
    for (int guard = 0; guard < 100000; ++guard) {
        MFT_OUTPUT_DATA_BUFFER db = {};
        db.dwStreamID = 0;
        if (!x.providesSamples) {
            if (!own) {
                HRESULT hr = MFCreateSample(&own);
                if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(x.outCb ? x.outCb : x.frameW * x.frameH * 3u / 2u, &ownBuf);
                if (SUCCEEDED(hr)) hr = own->AddBuffer(ownBuf);
                if (FAILED(hr)) { std::printf("FAIL creating an output sample = 0x%08lx\n", (unsigned long)hr); break; }
            }
            ownBuf->SetCurrentLength(0);
            db.pSample = own;
        }
        DWORD status = 0;
        progress("ProcessOutput");
        const double decodeStart = x.transcode.path ? nowMs() : 0;
        const HRESULT hr = x.mft->ProcessOutput(0, 1, &db, &status);
        if (x.transcode.path) x.transcode.decodeMs += nowMs() - decodeStart;
        progress("ProcessOutput done");
        SafeRelease(db.pEvents);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { result = 0; break; }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            std::printf("ProcessOutput: MF_E_TRANSFORM_STREAM_CHANGE\n");
            if (++changes > 8) { std::printf("FAIL stream change does not settle\n"); break; }
            if (!setOutputType(x)) break;
            SafeRelease(ownBuf);
            SafeRelease(own);
            continue;
        }
        if (hr == E_INVALIDARG && !retriedSampleMode) {
            /* The other way round once: our sample where the MFT wanted to give its own (a D3D-aware
             * MFT with a device manager), or none where it wants the caller's. */
            retriedSampleMode = true;
            if (x.providesSamples) SafeRelease(db.pSample);
            x.providesSamples = !x.providesSamples;
            std::printf("ProcessOutput = E_INVALIDARG with %s sample: retrying with %s\n",
                        x.providesSamples ? "our" : "no", x.providesSamples ? "none (the MFT's)" : "ours");
            continue;
        }
        if (FAILED(hr)) {
            std::printf("FAIL ProcessOutput = 0x%08lx (status 0x%lx, buffer status 0x%lx, %s sample, cbSize %lu)\n",
                        (unsigned long)hr, (unsigned long)status, (unsigned long)db.dwStatus,
                        x.providesSamples ? "the MFT's" : "our", (unsigned long)x.outCb);
            if (x.providesSamples) SafeRelease(db.pSample);
            break;
        }
        changes = 0;
        if (db.pSample) {
            const bool ok = handleSample(x, db.pSample);
            if (x.providesSamples) SafeRelease(db.pSample);
            if (!ok) break;
        } else std::printf("ProcessOutput: 0x%08lx without a sample (buffer status 0x%lx)\n", (unsigned long)hr,
                           (unsigned long)db.dwStatus);
        if (x.maxFrames && (int)x.frames.size() >= x.maxFrames) { result = 1; break; }
    }
    SafeRelease(ownBuf);
    SafeRelease(own);
    return result;
}

static bool readFile(const char *path, std::vector<uint8_t> &out)
{
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0u);
    const bool ok = n > 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

static bool readRef(const char *path, std::vector<Frame> &ref)
{
    std::vector<uint8_t> bytes;
    if (!readFile(path, bytes)) return false;
    const bool le = bytes.size() >= 2 && bytes[0] == 0xff && bytes[1] == 0xfe;
    const bool be = bytes.size() >= 2 && bytes[0] == 0xfe && bytes[1] == 0xff;
    if (le || be) {
        if (bytes.size() % 2) return false;
        // Only frame records are parsed. Keep non-ASCII diagnostics opaque.
        size_t dst = 0;
        for (size_t i = 2; i < bytes.size(); i += 2) {
            const uint8_t low = bytes[i + (be ? 1 : 0)], high = bytes[i + (le ? 1 : 0)];
            bytes[dst++] = high || low > 127 ? '?' : low;
        }
        bytes.resize(dst);
    }
    if (bytes.empty()) return false;
    std::string_view text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (text.substr(0, 3) == "\xef\xbb\xbf") text.remove_prefix(3);
    if (text.find('\0') != text.npos) return false;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        auto line = text.substr(0, end);
        text.remove_prefix(end == text.npos ? text.size() : end + 1);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.remove_suffix(1);
        if (line.substr(0, 6) != "frame ") continue;
        line.remove_prefix(6);
        auto number = [&](auto &value, std::string_view sep, int base = 10) {
            const auto parsed = std::from_chars(line.data(), line.data() + line.size(), value, base);
            if (parsed.ec != std::errc{}) return false;
            line.remove_prefix(size_t(parsed.ptr - line.data()));
            if (line.substr(0, sep.size()) != sep) return false;
            line.remove_prefix(sep.size());
            return true;
        };
        Frame fr{};
        if (!number(fr.n, " ") || fr.n < 0 || size_t(fr.n) != ref.size() ||
            !number(fr.w, "x") || !fr.w || !number(fr.h, " crc ") || !fr.h ||
            line.size() != 8 || !number(fr.crc, "", 16) || !line.empty()) {
            std::printf("FAIL malformed or out-of-order reference at frame %zu\n", ref.size());
            return false;
        }
        ref.push_back(fr);
    }
    return !ref.empty();
}

// The decoder MFT for the codec: Microsoft's H.264 decoder by CLSID, else
// (and for every other codec) the first synchronous decoder MFTEnumEx
// offers for the input subtype, Store-packaged ones (HEVC / VP9 Video
// Extensions) included. nullptr: none installed. --mft-dll: sunxi_video_mft.dll
// (umd/sunxi_video_mft) loaded directly, no registration.
static const char *g_mftDll = nullptr;
static const GUID kCLSID_SunxiVideoDecoderMFT =
    {0xf49bba49, 0x5889, 0x4ef4, {0xb9, 0xe7, 0xfb, 0x19, 0x3e, 0x6f, 0x8a, 0x2a}};

static IMFTransform *createMft(Codec codec)
{
    IMFTransform *mft = nullptr;
    HRESULT hr;
    if (g_mftDll) {
        progress("LoadLibrary(--mft-dll)");
        HMODULE m = LoadLibraryA(g_mftDll);
        if (!m) { std::printf("FAIL LoadLibrary(%s) = %lu\n", g_mftDll, GetLastError()); return nullptr; }
        typedef HRESULT(__stdcall * GetClassObject)(REFCLSID, REFIID, void **);
        GetClassObject get = (GetClassObject)(void *)GetProcAddress(m, "DllGetClassObject");
        IClassFactory *f = nullptr;
        hr = get ? get(kCLSID_SunxiVideoDecoderMFT, __uuidof(IClassFactory), (void **)&f) : E_NOINTERFACE;
        if (SUCCEEDED(hr)) hr = f->CreateInstance(nullptr, __uuidof(IMFTransform), (void **)&mft);
        if (f) f->Release();
        std::printf("%s: DllGetClassObject / CreateInstance = 0x%08lx\n", g_mftDll, (unsigned long)hr);
        return SUCCEEDED(hr) ? mft : nullptr;
    }
    if (codec == kH264) {
        progress("CoCreateInstance(CLSID_CMSH264DecoderMFT)");
        hr = CoCreateInstance(kCLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMFTransform), (void **)&mft);
        std::printf("CoCreateInstance(CLSID_CMSH264DecoderMFT %s) = 0x%08lx\n", guidStr(kCLSID_CMSH264DecoderMFT).c_str(), (unsigned long)hr);
        if (SUCCEEDED(hr)) return mft;
    }
    const CodecInfo ci = codecInfo(codec);
    MFT_REGISTER_TYPE_INFO in = {MFMediaType_Video, ci.subtype};
    IMFActivate **acts = nullptr;
    UINT32 n = 0;
    progress("MFTEnumEx");
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER | kMFT_ENUM_FLAG_UNTRUSTED_STOREMFT,
                   &in, nullptr, &acts, &n);
    std::printf("MFTEnumEx(%s -> any, sync) = 0x%08lx, %u transform(s)\n", ci.name, (unsigned long)hr, n);
    for (UINT32 i = 0; i < n; ++i) {
        WCHAR *name = nullptr;
        UINT32 len = 0;
        acts[i]->GetAllocatedString(kMFT_FRIENDLY_NAME, &name, &len);
        std::printf("  %u: %ls\n", i, name ? name : L"(no name)");
        if (!mft && SUCCEEDED(acts[i]->ActivateObject(__uuidof(IMFTransform), (void **)&mft)))
            std::printf("     activated\n");
        CoTaskMemFree(name);
        acts[i]->Release();
    }
    CoTaskMemFree(acts);
    return mft;
}

static int decode(const char *path, Codec codecId, const wchar_t *adapterName, Decoder &x, const char *refPath, bool times)
{
    std::vector<uint8_t> data;
    if (!readFile(path, data)) { std::printf("FAIL cannot read %s\n", path); return 2; }
    const CodecInfo ci = codecInfo(codecId);
    x.mjpeg = codecId == kMjpeg;
    unsigned nals = 0;
    UINT codedW = 0, codedH = 0;
    size_t seqLen = 0;          // MPEG-4: the headers before the first VOP
    std::vector<Span> aus;
    switch (codecId) {
    case kH264:
        aus = splitAccessUnits(data, &nals);
        std::printf("%s: %zu bytes, %u NAL units, %zu access units\n", path, data.size(), nals, aus.size());
        break;
    case kHevc:
        aus = splitHevcAccessUnits(data, &nals);
        hevcSpsSize(data, &codedW, &codedH);
        std::printf("%s: %zu bytes, %u NAL units, %zu access units (HEVC), SPS %ux%u\n", path, data.size(), nals, aus.size(),
                    codedW, codedH);
        break;
    case kMpeg2:
    case kMpeg1:
        aus = splitMpegPictures(data, &nals, &codedW, &codedH);
        std::printf("%s: %zu bytes, %u start codes, %zu pictures, %ux%u\n", path, data.size(), nals, aus.size(), codedW, codedH);
        break;
    case kVp8:
    case kVp9: {
        char fourcc[5];
        aus = splitIvf(data, fourcc, &codedW, &codedH);
        std::printf("%s: %zu bytes, IVF %s %ux%u, %zu frames\n", path, data.size(), fourcc[0] ? fourcc : "(not IVF)", codedW, codedH,
                    aus.size());
        const char *want = codecId == kVp8 ? "VP80" : "VP90";
        if (fourcc[0] && std::strcmp(fourcc, want)) { std::printf("FAIL the file holds %s, not %s\n", fourcc, want); return 2; }
        break;
    }
    case kH263:
        aus = splitH263Pictures(data, &codedW, &codedH);
        std::printf("%s: %zu bytes, %zu H.263 pictures, %ux%u\n", path, data.size(), aus.size(), codedW, codedH);
        break;
    case kFlv1:
        aus = splitFlvTags(data, &codedW, &codedH);
        std::printf("%s: %zu bytes, %zu Sorenson Spark pictures, %ux%u\n", path, data.size(), aus.size(), codedW, codedH);
        break;
    case kMpeg4:
        aus = splitMpeg4Vops(data, &nals, &codedW, &codedH, &seqLen);
        std::printf("%s: %zu bytes, %u start codes, %zu VOPs, %ux%u, %zu header bytes\n", path, data.size(), nals, aus.size(),
                    codedW, codedH, seqLen);
        break;
    default:
        aus = splitJpegImages(data, &codedW, &codedH);
        std::printf("%s: %zu bytes, %zu JPEG images, %ux%u\n", path, data.size(), aus.size(), codedW, codedH);
        break;
    }
    if (aus.empty()) { std::printf("FAIL nothing to decode in %s as %s\n", path, ci.name); return 2; }
    std::vector<Frame> ref;
    if (refPath && !readRef(refPath, ref)) { std::printf("FAIL cannot read %s\n", refPath); return 2; }
    if (!x.dumpDir.empty()) CreateDirectoryA(x.dumpDir.c_str(), nullptr);

    progress("CoInitializeEx");
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { std::printf("FAIL CoInitializeEx = 0x%08lx\n", (unsigned long)hr); return 1; }
    progress("MFStartup");
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) { std::printf("FAIL MFStartup = 0x%08lx\n", (unsigned long)hr); return 1; }

    // Our device: for decoding (hardware), and for the video processor in both modes.
    if (!createDevice(adapterName, &x.dev, &x.ctx)) {
        if (!x.sw) return 1;
        std::printf("(software mode: going on without a device, so no video processor bitmap)\n");
        g_failures = 0;
    }
    IMFDXGIDeviceManager *mgr = nullptr;
    UINT token = 0;
    if (x.dev) {
        ID3D11Multithread *mt = nullptr;
        if (SUCCEEDED(x.dev->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt))) {
            mt->SetMultithreadProtected(TRUE);
            const bool protectedContext = mt->GetMultithreadProtected() != FALSE;
            mt->Release();
            if (x.transcode.pipeline && !protectedContext) return 1;
        } else if (x.transcode.pipeline) {
            std::printf("FAIL pipeline requires ID3D11Multithread protection\n");
            return 1;
        } else std::printf("warning: no ID3D11Multithread\n");
    }
    if (!x.sw) {
        if (!report("MFCreateDXGIDeviceManager", MFCreateDXGIDeviceManager(&token, &mgr))) return 1;
        if (!report("IMFDXGIDeviceManager::ResetDevice(our device)", mgr->ResetDevice(x.dev, token))) return 1;
    }

    x.mft = createMft(codecId);
    if (!x.mft) {
        // Not a failure of ours: Windows has no decoder for it here (HEVC, VP8, VP9 need Store extensions).
        std::printf("RESULT SKIP no %s decoder MFT installed\n", ci.name);
        SafeRelease(mgr);
        SafeRelease(x.ctx);
        SafeRelease(x.dev);
        MFShutdown();
        CoUninitialize();
        return 4;
    }
    IMFAttributes *attr = nullptr;
    if (SUCCEEDED(x.mft->GetAttributes(&attr)) && attr) {
        const UINT32 d3d9 = MFGetAttributeUINT32(attr, kMF_SA_D3D_AWARE, 0);
        const UINT32 d3d11 = MFGetAttributeUINT32(attr, kMF_SA_D3D11_AWARE, 0);
        const UINT32 async = MFGetAttributeUINT32(attr, kMF_TRANSFORM_ASYNC, 0);
        std::printf("MFT attributes: MF_SA_D3D_AWARE %u MF_SA_D3D11_AWARE %u MF_TRANSFORM_ASYNC %u\n", d3d9, d3d11, async);
        if (async) { std::printf("FAIL the transform is asynchronous; this program drives it synchronously\n"); return 1; }
        if (!x.sw && !d3d11) std::printf("warning: the MFT does not say MF_SA_D3D11_AWARE\n");
        // Low latency off, as players default; nothing else changed.
        SafeRelease(attr);
    }
    ICodecAPI *codec = nullptr;
    if (SUCCEEDED(x.mft->QueryInterface(kIID_ICodecAPI, (void **)&codec))) {
        if (ci.accel) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = x.sw ? 0 : 1;
            hr = codec->SetValue(ci.accel, &v);
            std::printf("ICodecAPI::SetValue(CODECAPI_AVDecVideoAcceleration %s, %lu) = 0x%08lx\n", guidStr(*ci.accel).c_str(),
                        (unsigned long)v.ulVal, (unsigned long)hr);
        }
    } else std::printf("warning: the MFT has no ICodecAPI\n");

    if (!x.sw) {
        progress("ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER)");
        hr = x.mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr);
        progress("SET_D3D_MANAGER done");
        report("ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, our manager)", hr);
        if (FAILED(hr)) std::printf("  -> the MFT refused the device: it would decode in software\n");
    }

    IMFMediaType *in = nullptr;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, ci.subtype);
    if (codedW && codedH) MFSetAttributeSize(in, MF_MT_FRAME_SIZE, codedW, codedH);
    if (seqLen) in->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, data.data(), (UINT32)seqLen);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
    MFSetAttributeRatio(in, MF_MT_FRAME_RATE, x.transcode.clock.num, x.transcode.clock.den);
    MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    progress("SetInputType");
    hr = x.mft->SetInputType(0, in, 0);
    SafeRelease(in);
    {
        char what[96];
        std::snprintf(what, sizeof(what), "SetInputType(%s, frame size %ux%u)", ci.name, codedW, codedH);
        if (!report(what, hr)) return 1;
    }
    if (!setOutputType(x)) return 1;
    if (x.transcode.path && !report("VE2 open", x.transcode.Open(mgr, x.frameW, x.frameH, x.mft))) return 1;

    if (codec && ci.accel) {
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(codec->GetValue(ci.accel, &v)))
            std::printf("ICodecAPI::GetValue(CODECAPI_AVDecVideoAcceleration %s) = %lu (vt %u)\n", guidStr(*ci.accel).c_str(),
                        (unsigned long)v.ulVal, v.vt);
        VariantClear(&v);
    }

    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    bool failed = false, limit = false;
    size_t next = 0;
    int refusals = 0;
    const double start = nowMs();
    if (x.transcode.reserveOutput || x.transcode.initializeOutput) {
        const size_t units = x.maxFrames > 0 && size_t(x.maxFrames) < aus.size() ? size_t(x.maxFrames) : aus.size();
        const auto &last = aus[units - 1];
        const LONGLONG estimate = LONGLONG(last.off) + last.len;
        if (x.transcode.initializeOutput) {
            if (!report("VE2 initialize output", x.transcode.Initialize(estimate))) failed = true;
        } else if (!report("VE2 reserve output", x.transcode.Reserve(estimate))) failed = true;
    }
    while (next < aus.size() && !failed && !limit) {
        IMFSample *s = nullptr;
        IMFMediaBuffer *b = nullptr;
        BYTE *p = nullptr;
        hr = MFCreateMemoryBuffer((DWORD)aus[next].len, &b);
        if (SUCCEEDED(hr)) hr = b->Lock(&p, nullptr, nullptr);
        if (SUCCEEDED(hr)) {
            std::memcpy(p, &data[aus[next].off], aus[next].len);
            b->Unlock();
            b->SetCurrentLength((DWORD)aus[next].len);
            hr = MFCreateSample(&s);
        }
        if (SUCCEEDED(hr)) hr = s->AddBuffer(b);
        /* Times always for the codecs after H.264, as players give them (the MJPEG Decoder MFT failed
         * ProcessOutput with E_INVALIDARG on the A7Z with untimed samples: one suspect). */
        if (SUCCEEDED(hr) && (times || codecId != kH264 || x.transcode.signalRate)) {
            const auto &clock = x.transcode.clock;
            const LONGLONG pts = clock.Time(next);
            hr = s->SetSampleTime(pts);
            if (SUCCEEDED(hr)) hr = s->SetSampleDuration(clock.Time(UINT64(next) + 1) - pts);
        }
        SafeRelease(b);
        if (FAILED(hr)) { std::printf("FAIL building input sample %zu = 0x%08lx\n", next, (unsigned long)hr); SafeRelease(s); failed = true; break; }
        if (!refusals && FAILED(hr = x.transcode.PaceInput(next))) {
            report("VE2 pace input",hr);
            SafeRelease(s);
            failed = true;
            break;
        }
        progress("ProcessInput");
        hr = x.mft->ProcessInput(0, s, 0);
        progress("ProcessInput done");
        SafeRelease(s);
        if (hr == MF_E_NOTACCEPTING) {
            if (++refusals > 2) { std::printf("FAIL ProcessInput keeps returning MF_E_NOTACCEPTING (deadlock)\n"); failed = true; break; }
        } else if (FAILED(hr)) {
            std::printf("FAIL ProcessInput(access unit %zu, %zu bytes at %zu) = 0x%08lx\n", next, aus[next].len, aus[next].off,
                        (unsigned long)hr);
            failed = true;
            break;
        } else {
            x.transcode.AcceptedInput();
            refusals = 0;
            ++next;
        }
        const int r = pullOutputs(x);
        if (r < 0) failed = true;
        if (r > 0) limit = true;
    }
    if (!failed && !limit) {
        x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        progress("MFT_MESSAGE_COMMAND_DRAIN");
        x.mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        const int r = pullOutputs(x);
        if (r < 0) failed = true;
    }
    if (x.transcode.path) {
        if (!failed && !report("VE2 drain", x.transcode.Drain())) failed = true;
        x.transcode.Close();
    }
    const double total = nowMs() - start;
    if (x.transcode.path && !failed) x.transcode.ReportOutput();
    x.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);

    // Summary.
    const size_t n = x.frames.size();
    std::printf("summary: %zu frame(s) from %zu of %zu access unit(s), %s decoding%s\n", n, next, aus.size(),
                x.sw ? "software" : (x.dxvaSeen && !x.nonDxvaSeen ? "hardware (DXVA)" : "NOT hardware"),
                x.sw ? "" : (x.dxvaSeen ? (x.nonDxvaSeen ? " (dxva mixed)" : " (dxva yes)") : " (dxva no)"));
    if (n && x.transcode.path)
        std::printf("direct transcode: %zu frames, %.1f ms total, %.2f fps, no NV12 readback\n",
                    n, total, 1000.0 * n / total);
    else if (n)
        std::printf("summary: %.1f ms total, %.2f ms/frame (%.2f fps); of it read-back and checksum %.2f ms/frame, decode alone %.2f ms/frame\n",
                    total, total / n, 1000.0 * n / total, x.readbackMs / n, (total - x.readbackMs) / n);
    int mismatches = 0;
    if (refPath) {
        const size_t common = n < ref.size() ? n : ref.size();
        for (size_t i = 0; i < common; ++i)
            if (x.frames[i].crc != ref[i].crc || x.frames[i].w != ref[i].w || x.frames[i].h != ref[i].h) {
                if (mismatches < 20)
                    std::printf("mismatch frame %zu: %ux%u crc %08x, reference %ux%u crc %08x\n", i, x.frames[i].w,
                                x.frames[i].h, x.frames[i].crc, ref[i].w, ref[i].h, ref[i].crc);
                ++mismatches;
            }
        const size_t expected = x.maxFrames && (size_t)x.maxFrames < ref.size() ? (size_t)x.maxFrames : ref.size();
        std::printf("summary: %d mismatching frame(s) of %zu compared; %zu frame(s) here, %zu in the reference%s\n",
                    mismatches, common, n, ref.size(), n == expected ? "" : " (frame count mismatch)");
        if (!common || n != expected) failed = true;
    }
    if (!x.refDir.empty()) {
        /* The pixel compare decides; CRC mismatches above are then only informative. */
        std::printf("summary: pixel compare against %s (tolerance %d): %d of %d frame(s) outside it, %d reference(s) missing\n",
                    x.refDir.c_str(), x.tolerance, x.pixelMismatches, x.pixelCompared + x.pixelMissing, x.pixelMissing);
        mismatches = x.pixelMismatches;
        if (x.pixelCompared + x.pixelMissing == 0) failed = true;
    }
    if (x.direct && !x.transcode.path) {
        SafeRelease(codec);
        SafeRelease(x.mft);
        if (!checkHeld(x)) failed = true;
        SafeRelease(x.held);
    }
    if (g_failures) std::printf("summary: %d failing call(s) above\n", g_failures);
    const bool pass = !failed && !g_failures && n > 0 && !mismatches && (x.sw || (x.dxvaSeen && !x.nonDxvaSeen));
    std::printf("RESULT %s\n", pass ? "PASS" : "FAIL");

    SafeRelease(x.staging);
    SafeRelease(codec);
    SafeRelease(x.mft);
    SafeRelease(mgr);
    SafeRelease(x.ctx);
    SafeRelease(x.dev);
    MFShutdown();
    CoUninitialize();
    return pass ? 0 : 1;
}

static void usage(const char *argv0)
{
    std::printf("usage: %s --probe [--adapter NAME]\n"
                "       %s --decode FILE [--codec h264|hevc|mpeg2|mpeg1|vp8|vp9|mjpeg|mpeg4|h263|flv1] [--mft-dll DLL] [--frames N]\n"
                "                  [--direct-output|--encoder-output|--ve2-h264 NEW_FILE|--ve2-hevc NEW_FILE|--ve2-mjpeg Q NEW_FILE] [--pipeline] [--bind-hint]\n"
                "                  [--ve2-quality-at INDEX Q] (MJPEG only, Q=1..100, zero-based INDEX)\n"
                "                  [--ve2-fps N/D [--pace-input]] [--async-write|--queue-output|--test-queue-hold] [--stage-times] [--reserve-output|--initialize-output] [--flush-output] [--write-details]\n"
                "              [--dump-dir DIR]\n"
                "              [--sw] [--ref crcs.txt] [--ref-dir DIR [--tolerance N]] [--timeout S] [--times]\n"
                "              [--adapter NAME] [-v]\n", argv0, argv0);
}

// The codec from the file name: .h264/.264/.avc, .hevc/.265/.h265, .m2v/.mpg/.mpeg, .m1v,
// .ivf (VP8 or VP9 from the IVF header), .mjpeg/.mjpg/.jpg/.jpeg, .m4v/.cmp (MPEG-4 Part 2).
static Codec codecFromFile(const char *path)
{
    const char *dot = std::strrchr(path, '.');
    if (!dot) return kH264;
    std::string e(dot + 1);
    for (char &c : e) c = (char)std::tolower((unsigned char)c);
    if (e == "h264" || e == "264" || e == "avc") return kH264;
    if (e == "hevc" || e == "265" || e == "h265") return kHevc;
    if (e == "m2v" || e == "mpg" || e == "mpeg") return kMpeg2;
    if (e == "m1v") return kMpeg1;
    if (e == "m4v" || e == "cmp") return kMpeg4;
    if (e == "h263" || e == "263") return kH263;
    if (e == "flv") return kFlv1;
    if (e == "mjpeg" || e == "mjpg" || e == "jpg" || e == "jpeg") return kMjpeg;
    if (e == "ivf") {
        uint8_t h[12] = {};
        if (FILE *f = std::fopen(path, "rb")) {
            const size_t n = std::fread(h, 1, sizeof(h), f);
            std::fclose(f);
            if (n == sizeof(h) && !std::memcmp(h + 8, "VP80", 4)) return kVp8;
        }
        return kVp9;
    }
    return kCodecCount;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    bool doProbe = false;
    const char *file = nullptr, *refPath = nullptr;
    bool times = false;
    std::wstring adapter;
    const char *codecName = nullptr;
    Decoder x;
    auto number = [](const char *arg, UINT &value, UINT maximum) {
        const char *end = arg + std::strlen(arg);
        auto result = std::from_chars(arg, end, value);
        return result.ec == std::errc() && result.ptr == end && value && value <= maximum;
    };
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        const bool more = i + 1 < argc;
        if (!std::strcmp(a, "--probe")) doProbe = true;
        else if (!std::strcmp(a, "--decode") && more) file = argv[++i];
        else if (!std::strcmp(a, "--codec") && more) codecName = argv[++i];
        else if (!std::strcmp(a, "--mft-dll") && more) g_mftDll = argv[++i];
        else if (!std::strcmp(a, "--direct-output") && !x.direct) x.direct = 1;
        else if (!std::strcmp(a, "--encoder-output") && !x.direct) x.direct = 2;
        else if (!std::strcmp(a, "--pace-input")) x.transcode.clock.paced = true;
        else if (!std::strcmp(a, "--ve2-fps") && more) {
            if (x.transcode.signalRate || !x.transcode.clock.Parse(argv[++i])) { usage(argv[0]); return 2; }
            x.transcode.signalRate = true;
        }
        else if (!std::strcmp(a, "--bind-hint")) x.transcode.bindHint = true;
        else if (!std::strcmp(a, "--pipeline")) x.transcode.pipeline = true;
        else if (!std::strcmp(a, "--async-write")) x.transcode.asyncWrite = true;
        else if (!std::strcmp(a, "--queue-output") || !std::strcmp(a, "--test-queue-hold")) {
            if (!std::strcmp(a, "--test-queue-hold")) x.transcode.holdQueue = true;
            x.transcode.queueOutput = x.transcode.pipeline = x.transcode.asyncWrite = true;
        }
        else if (!std::strcmp(a, "--stage-times")) x.transcode.stats = true;
        else if (!std::strcmp(a, "--reserve-output")) x.transcode.reserveOutput = true;
        else if (!std::strcmp(a, "--initialize-output")) x.transcode.initializeOutput = true;
        else if (!std::strcmp(a, "--flush-output")) x.transcode.flushOutput = true;
        else if (!std::strcmp(a, "--write-details")) x.transcode.writeDetails = true;
        else if ((!std::strcmp(a, "--ve2-h264") || !std::strcmp(a, "--ve2-hevc")) && more && !x.direct) {
            x.direct = 2;
            x.transcode.path = argv[++i];
            x.transcode.hevc = !std::strcmp(a, "--ve2-hevc");
        }
        else if (!std::strcmp(a, "--ve2-mjpeg") && i+2 < argc && !x.direct) {
            if (!number(argv[++i], x.transcode.jpegQuality, 100)) { usage(argv[0]); return 2; }
            x.direct = 2;
            x.transcode.path = argv[++i];
        }
        else if (!std::strcmp(a, "--ve2-quality-at") && i+2 < argc && !x.transcode.nextQuality) {
            if (!number(argv[++i], x.transcode.qualityAt, UINT_MAX-1) ||
                !number(argv[++i], x.transcode.nextQuality, 100)) { usage(argv[0]); return 2; }
        }
        else if (!std::strcmp(a, "--frames") && more) x.maxFrames = std::atoi(argv[++i]);
        else if (!std::strcmp(a, "--dump-dir") && more) x.dumpDir = argv[++i];
        else if (!std::strcmp(a, "--ref") && more) refPath = argv[++i];
        else if (!std::strcmp(a, "--ref-dir") && more) x.refDir = argv[++i];
        else if (!std::strcmp(a, "--tolerance") && more) x.tolerance = std::atoi(argv[++i]);
        else if (!std::strcmp(a, "--timeout") && more) g_timeoutMs = (unsigned long long)std::atoi(argv[++i]) * 1000ull;
        else if (!std::strcmp(a, "--adapter") && more) {
            const char *s = argv[++i];
            adapter.assign(s, s + std::strlen(s));
        } else if (!std::strcmp(a, "--sw")) x.sw = true;
        else if (!std::strcmp(a, "--times")) times = true;
        else if (!std::strcmp(a, "-v")) x.verbose = true;
        else { usage(argv[0]); return 2; }
    }
    if (doProbe == !!file || (x.direct && (x.sw || doProbe || !g_mftDll))) { usage(argv[0]); return 2; }
    if ((x.transcode.signalRate || x.transcode.pipeline || x.transcode.asyncWrite || x.transcode.stats || x.transcode.reserveOutput ||
         x.transcode.initializeOutput || x.transcode.flushOutput || x.transcode.writeDetails) && !x.transcode.path) { usage(argv[0]); return 2; }
    if (x.transcode.clock.paced && (!x.transcode.signalRate || x.transcode.holdQueue)) { usage(argv[0]); return 2; }
    if (x.transcode.bindHint && (!x.transcode.path || x.transcode.queueOutput)) { usage(argv[0]); return 2; }
    if ((x.transcode.nextQuality && !x.transcode.jpegQuality) ||
        (x.transcode.jpegQuality && x.transcode.queueOutput)) { usage(argv[0]); return 2; }
    if (x.transcode.initializeOutput && x.transcode.reserveOutput) { usage(argv[0]); return 2; }
    if (x.transcode.path && (refPath || !x.refDir.empty() || !x.dumpDir.empty())) { usage(argv[0]); return 2; }
    if (g_timeoutMs < 1000) g_timeoutMs = 1000;
    while (!x.dumpDir.empty() && (x.dumpDir.back() == '\\' || x.dumpDir.back() == '/')) x.dumpDir.pop_back();
    while (!x.refDir.empty() && (x.refDir.back() == '\\' || x.refDir.back() == '/')) x.refDir.pop_back();

    progress("start");
    HANDLE wd = CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr);
    if (wd) CloseHandle(wd);
    const wchar_t *an = adapter.empty() ? nullptr : adapter.c_str();
    if (doProbe) return probe(an);
    Codec codec = kCodecCount;
    if (codecName) {
        for (int c = 0; c < kCodecCount; ++c)
            if (!std::strcmp(codecName, codecInfo((Codec)c).name)) codec = (Codec)c;
    } else codec = codecFromFile(file);
    if (codec == kCodecCount) {
        std::printf("unknown codec %s (h264 hevc mpeg2 mpeg1 vp8 vp9 mjpeg mpeg4 h263 flv1)\n", codecName ? codecName : "for this file name");
        usage(argv[0]);
        return 2;
    }
    return decode(file, codec, an, x, refPath, times);
}

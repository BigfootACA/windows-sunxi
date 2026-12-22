// SPDX-License-Identifier: MIT
//
// g1-wmv-encode: make a VC-1 / WMV9 test clip on the board with the
// encoder Windows ships (WMV9 / VC-1 encoder MFT) through the Media
// Foundation Sink Writer, so the VC-1 DXVA path has streams to decode
// without a conformance suite (FFmpeg has no WMV3 / VC-1 encoder).
//
//   g1-wmv-encode OUT.wmv [--size WxH] [--frames N] [--bitrate BPS]
//                 [--codec wmv3|wvc1] [--bframes N] [--gop N]
//
// The picture: a moving colour gradient, a sliding checker block and a
// bouncing box, so P / B pictures get motion vectors and texture. The
// encoder's own choices (profile tools, quantiser) are left to it; the
// tool prints what the encoder accepted (ICodecAPI B-frame count, GOP).
// Exit 0 on a finished file.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

template <class T> static void SafeRelease(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// One picture at time n (in frames). Interlaced: each field is its own instant (top at 2n,
// bottom at 2n + 1, in half-frame steps), so the fields differ the way camera fields do.
static void Fill(std::vector<DWORD> &px, UINT w, UINT h, UINT n, bool interlace)
{
    for (UINT y = 0; y < h; ++y) {
        const UINT t2 = interlace ? 2u * n + (y & 1u) : 2u * n;   // time in half frames
        const UINT tn = t2 / 2u;
        for (UINT x = 0; x < w; ++x) {
            const UINT r = (x * 255u / (w ? w : 1u) + tn * 3u) & 255u;
            const UINT g = (y * 255u / (h ? h : 1u) + tn * 2u) & 255u;
            const UINT b = ((x + y) / 2u + tn * 5u) & 255u;
            px[(size_t)y * w + x] = 0xFF000000u | r << 16 | g << 8 | b;
        }
        // a sliding checker block (texture with motion)
        const UINT cx = (t2 * 2u) % (w > 96u ? w - 96u : 1u), cy = h / 4u;
        if (y >= cy && y < cy + 96u)
            for (UINT x = 0; x < 96u && cx + x < w; ++x)
                px[(size_t)y * w + cx + x] = (((x / 8u) ^ ((y - cy) / 8u)) & 1u) ? 0xFFF0F0F0u : 0xFF101010u;
        // a bouncing box
        const UINT span = h > 64u ? h - 64u : 1u, t = (t2 * 3u) % (2u * span);
        const UINT by = t < span ? t : 2u * span - t, bx = w * 2u / 3u;
        if (y >= by && y < by + 64u)
            for (UINT x = 0; x < 64u && bx + x < w; ++x)
                px[(size_t)y * w + bx + x] = 0xFFE03020u;
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: g1-wmv-encode OUT.wmv [--size WxH] [--frames N] [--bitrate BPS] "
                             "[--codec wmv3|wvc1] [--bframes N] [--gop N] [--interlace]\n");
        return 1;
    }
    const wchar_t *out = argv[1];
    UINT w = 640, h = 480, frames = 60, bitrate = 2000000, bframes = 0, gop = 0;
    bool wvc1 = false, interlace = false;
    for (int i = 2; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--size") && i + 1 < argc) {
            swscanf(argv[++i], L"%ux%u", &w, &h);
        } else if (!wcscmp(argv[i], L"--frames") && i + 1 < argc) {
            frames = (UINT)_wtoi(argv[++i]);
        } else if (!wcscmp(argv[i], L"--bitrate") && i + 1 < argc) {
            bitrate = (UINT)_wtoi(argv[++i]);
        } else if (!wcscmp(argv[i], L"--codec") && i + 1 < argc) {
            wvc1 = !_wcsicmp(argv[++i], L"wvc1");
        } else if (!wcscmp(argv[i], L"--bframes") && i + 1 < argc) {
            bframes = (UINT)_wtoi(argv[++i]);
        } else if (!wcscmp(argv[i], L"--interlace")) {
            interlace = true;
        } else if (!wcscmp(argv[i], L"--gop") && i + 1 < argc) {
            gop = (UINT)_wtoi(argv[++i]);
        } else {
            std::fprintf(stderr, "unknown argument %ls\n", argv[i]);
            return 1;
        }
    }
    if (!w || !h || (w & 1u) || (h & 1u) || !frames) {
        std::fprintf(stderr, "bad size or frame count\n");
        return 1;
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr))
        hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        std::fprintf(stderr, "MF startup: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }
    IMFSinkWriter *wr = nullptr;
    IMFMediaType *ot = nullptr, *it = nullptr;
    DWORD stream = 0;
    int rc = 1;
    do {
        hr = MFCreateSinkWriterFromURL(out, nullptr, nullptr, &wr);
        if (FAILED(hr)) { std::fprintf(stderr, "MFCreateSinkWriterFromURL: 0x%08lx\n", (unsigned long)hr); break; }
        MFCreateMediaType(&ot);
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        ot->SetGUID(MF_MT_SUBTYPE, wvc1 ? MFVideoFormat_WVC1 : MFVideoFormat_WMV3);
        ot->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, interlace ? MFVideoInterlace_FieldInterleavedUpperFirst : MFVideoInterlace_Progressive);
        MFSetAttributeSize(ot, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(ot, MF_MT_FRAME_RATE, 25, 1);
        MFSetAttributeRatio(ot, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = wr->AddStream(ot, &stream);
        if (FAILED(hr)) { std::fprintf(stderr, "AddStream (%s): 0x%08lx\n", wvc1 ? "WVC1" : "WMV3", (unsigned long)hr); break; }
        MFCreateMediaType(&it);
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        it->SetUINT32(MF_MT_INTERLACE_MODE, interlace ? MFVideoInterlace_FieldInterleavedUpperFirst : MFVideoInterlace_Progressive);
        MFSetAttributeSize(it, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(it, MF_MT_FRAME_RATE, 25, 1);
        MFSetAttributeRatio(it, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        it->SetUINT32(MF_MT_DEFAULT_STRIDE, w * 4u);
        // Encoding parameters: the Sink Writer hands them to the encoder's ICodecAPI before the
        // output type (and its STRUCT_C, which carries MAXBFRAMES) is final. Set afterwards
        // (below), the B pictures are coded but the ASF header still says MAXBFRAMES 0.
        IMFAttributes *enc = nullptr;
        MFCreateAttributes(&enc, 2);
        if (bframes)
            enc->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, bframes);
        if (gop)
            enc->SetUINT32(CODECAPI_AVEncMPVGOPSize, gop);
        hr = wr->SetInputMediaType(stream, it, enc);
        SafeRelease(enc);
        if (FAILED(hr)) { std::fprintf(stderr, "SetInputMediaType (RGB32): 0x%08lx\n", (unsigned long)hr); break; }

        // B pictures / GOP through the encoder's ICodecAPI (if it has one)
        IMFSinkWriterEx *wx = nullptr;
        if (SUCCEEDED(wr->QueryInterface(IID_PPV_ARGS(&wx)))) {
            for (DWORD k = 0;; ++k) {
                GUID cat = GUID_NULL;
                IMFTransform *t = nullptr;
                if (FAILED(wx->GetTransformForStream(stream, k, &cat, &t)))
                    break;
                if (cat == MFT_CATEGORY_VIDEO_ENCODER) {
                    ICodecAPI *api = nullptr;
                    if (SUCCEEDED(t->QueryInterface(IID_PPV_ARGS(&api)))) {
                        VARIANT v;
                        if (bframes) {
                            VariantInit(&v);
                            v.vt = VT_UI4;
                            v.ulVal = bframes;
                            std::printf("B pictures %u: 0x%08lx\n", bframes,
                                        (unsigned long)api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v));
                        }
                        if (gop) {
                            VariantInit(&v);
                            v.vt = VT_UI4;
                            v.ulVal = gop;
                            std::printf("GOP %u: 0x%08lx\n", gop,
                                        (unsigned long)api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v));
                        }
                        SafeRelease(api);
                    } else if (bframes || gop) {
                        std::printf("the encoder has no ICodecAPI: B pictures / GOP left at its defaults\n");
                    }
                }
                SafeRelease(t);
            }
            SafeRelease(wx);
        }

        hr = wr->BeginWriting();
        if (FAILED(hr)) { std::fprintf(stderr, "BeginWriting: 0x%08lx\n", (unsigned long)hr); break; }
        std::vector<DWORD> px((size_t)w * h);
        const LONGLONG dur = 10000000LL / 25;
        UINT n = 0;
        for (; n < frames; ++n) {
            Fill(px, w, h, n, interlace);
            IMFMediaBuffer *buf = nullptr;
            IMFSample *s = nullptr;
            const DWORD bytes = w * h * 4u;
            hr = MFCreateMemoryBuffer(bytes, &buf);
            BYTE *p = nullptr;
            if (SUCCEEDED(hr))
                hr = buf->Lock(&p, nullptr, nullptr);
            if (SUCCEEDED(hr)) {
                // RGB32 in Media Foundation is bottom-up only with a negative stride; ours is top-down (positive)
                std::memcpy(p, px.data(), bytes);
                buf->Unlock();
                buf->SetCurrentLength(bytes);
                hr = MFCreateSample(&s);
            }
            if (SUCCEEDED(hr)) {
                s->AddBuffer(buf);
                s->SetSampleTime(n * dur);
                s->SetSampleDuration(dur);
                hr = wr->WriteSample(stream, s);
            }
            SafeRelease(s);
            SafeRelease(buf);
            if (FAILED(hr)) {
                std::fprintf(stderr, "frame %u: 0x%08lx\n", n, (unsigned long)hr);
                break;
            }
        }
        if (n < frames)
            break;
        hr = wr->Finalize();
        if (FAILED(hr)) { std::fprintf(stderr, "Finalize: 0x%08lx\n", (unsigned long)hr); break; }
        std::printf("%ls: %u frames %ux%u %s %u bit/s\n", out, frames, w, h, wvc1 ? "WVC1" : "WMV3", bitrate);
        rc = 0;
    } while (false);
    SafeRelease(it);
    SafeRelease(ot);
    SafeRelease(wr);
    MFShutdown();
    CoUninitialize();
    return rc;
}

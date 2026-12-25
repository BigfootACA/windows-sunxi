/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d12-vproc.cpp - ID3D12VideoProcessCommandList::ProcessFrames against computed colours:
 * the eight orientations, source / target rectangles, background, blending, fields, 8 and 10 bit,
 * YCbCr -> RGB and back.
 */
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

using Microsoft::WRL::ComPtr;

struct Rgb { int R, G, B; };
static const Rgb kTl = { 200, 40, 40 }, kTr = { 40, 200, 40 }, kBl = { 40, 40, 200 }, kBr = { 180, 180, 180 };

static ComPtr<ID3D12Device> g_dev;
static ComPtr<ID3D12VideoDevice> g_vdev;
static ComPtr<ID3D12CommandQueue> g_copyQ, g_vpQ;
static ComPtr<ID3D12Fence> g_fence;
static HANDLE g_event;
static UINT64 g_value;
static int g_cases, g_failed;
static double g_processMs;

static void Flush(ID3D12CommandQueue *q)
{
    ++g_value;
    q->Signal(g_fence.Get(), g_value);
    if (g_fence->GetCompletedValue() < g_value) {
        g_fence->SetEventOnCompletion(g_value, g_event);
        WaitForSingleObject(g_event, 10000);
    }
}

static bool IsPlanar(DXGI_FORMAT f) { return f == DXGI_FORMAT_NV12 || f == DXGI_FORMAT_P010; }

struct Image {
    ComPtr<ID3D12Resource> Tex, Buf;
    UINT W, H;
    DXGI_FORMAT Fmt;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Fp[2];
    UINT Planes;
    UINT64 Bytes;
};

static HRESULT MakeImage(Image *im, UINT w, UINT h, DXGI_FORMAT fmt, bool readback)
{
    im->W = w; im->H = h; im->Fmt = fmt; im->Planes = IsPlanar(fmt) ? 2u : 1u;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = fmt; rd.SampleDesc.Count = 1;
    HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&im->Tex));
    if (FAILED(hr)) return hr;
    g_dev->GetCopyableFootprints(&rd, 0, im->Planes, 0, im->Fp, nullptr, nullptr, &im->Bytes);
    hp.Type = readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = im->Bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
        readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&im->Buf));
}

static void CopyImage(Image &im, bool toTexture)
{
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> cl;
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&a));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, a.Get(), nullptr, IID_PPV_ARGS(&cl));
    for (UINT p = 0; p < im.Planes; ++p) {
        D3D12_TEXTURE_COPY_LOCATION t = {}, b = {};
        t.pResource = im.Tex.Get(); t.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; t.SubresourceIndex = p;
        b.pResource = im.Buf.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; b.PlacedFootprint = im.Fp[p];
        cl->CopyTextureRegion(toTexture ? &t : &b, 0, 0, 0, toTexture ? &b : &t, nullptr);
    }
    cl->Close();
    ID3D12CommandList *l[] = { cl.Get() };
    g_copyQ->ExecuteCommandLists(1, l);
    Flush(g_copyQ.Get());
}

/* BT.709 studio range */
static void ToYuv(const Rgb &c, int bits, int out[3])
{
    const double r = c.R / 255.0, g = c.G / 255.0, b = c.B / 255.0, k = 1 << (bits - 8);
    const double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    out[0] = (int)floor((16.0 + 219.0 * y) * k + 0.5);
    out[1] = (int)floor((128.0 + 224.0 * (b - y) / 1.8556) * k + 0.5);
    out[2] = (int)floor((128.0 + 224.0 * (r - y) / 1.5748) * k + 0.5);
}

/* colour(x, y) for every pixel; the chroma of a 2 x 2 block (or of the rows of one field) is that of its first pixel */
template <typename F> static void Fill(Image &im, F colour, int alpha = 255)
{
    BYTE *p = nullptr;
    im.Buf->Map(0, nullptr, reinterpret_cast<void **>(&p));
    for (UINT y = 0; y < im.H; ++y) {
        for (UINT x = 0; x < im.W; ++x) {
            const Rgb c = colour(x, y);
            BYTE *row = p + im.Fp[0].Offset + (SIZE_T)im.Fp[0].Footprint.RowPitch * y;
            if (!IsPlanar(im.Fmt)) {
                UINT v;
                if (im.Fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
                    v = (UINT)(c.R * 1023 / 255) | ((UINT)(c.G * 1023 / 255) << 10) | ((UINT)(c.B * 1023 / 255) << 20) | (3u << 30);
                } else if (im.Fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
                    v = (UINT)c.R | ((UINT)c.G << 8) | ((UINT)c.B << 16) | ((UINT)alpha << 24);
                } else {
                    v = (UINT)c.B | ((UINT)c.G << 8) | ((UINT)c.R << 16) | ((UINT)alpha << 24);
                }
                memcpy(row + x * 4, &v, 4);
                continue;
            }
            const bool wide = im.Fmt == DXGI_FORMAT_P010;
            int yuv[3];
            ToYuv(c, wide ? 10 : 8, yuv);
            if (wide) { const UINT16 v = (UINT16)(yuv[0] << 6); memcpy(row + x * 2, &v, 2); }
            else row[x] = (BYTE)yuv[0];
        }
    }
    if (IsPlanar(im.Fmt)) {
        const bool wide = im.Fmt == DXGI_FORMAT_P010;
        for (UINT y = 0; y < im.H / 2; ++y) {
            BYTE *row = p + im.Fp[1].Offset + (SIZE_T)im.Fp[1].Footprint.RowPitch * y;
            for (UINT x = 0; x < im.W / 2; ++x) {
                int yuv[3];
                /* chroma row y belongs to field y & 1, like luma row y * 2 + (y & 1) */
                ToYuv(colour(x * 2, (y & ~1u) * 2 + (y & 1)), wide ? 10 : 8, yuv);
                for (int i = 0; i < 2; ++i) {
                    if (wide) { const UINT16 v = (UINT16)(yuv[1 + i] << 6); memcpy(row + (x * 2 + i) * 2, &v, 2); }
                    else row[x * 2 + i] = (BYTE)yuv[1 + i];
                }
            }
        }
    }
    im.Buf->Unmap(0, nullptr);
}

struct Sampler {
    Image &Im;
    BYTE *P = nullptr;
    explicit Sampler(Image &im) : Im(im) { im.Buf->Map(0, nullptr, reinterpret_cast<void **>(&P)); }
    ~Sampler() { Im.Buf->Unmap(0, nullptr); }
    Rgb At(UINT x, UINT y, int *alpha = nullptr) const
    {
        const BYTE *row = P + Im.Fp[0].Offset + (SIZE_T)Im.Fp[0].Footprint.RowPitch * y;
        if (!IsPlanar(Im.Fmt)) {
            UINT v;
            memcpy(&v, row + x * 4, 4);
            if (Im.Fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
                return { (int)((v & 1023) * 255 / 1023), (int)(((v >> 10) & 1023) * 255 / 1023), (int)(((v >> 20) & 1023) * 255 / 1023) };
            }
            if (alpha) *alpha = (int)(v >> 24);
            const int a = (int)(v & 255), g = (int)((v >> 8) & 255), b = (int)((v >> 16) & 255);
            return Im.Fmt == DXGI_FORMAT_R8G8B8A8_UNORM ? Rgb{ a, g, b } : Rgb{ b, g, a };
        }
        const bool wide = Im.Fmt == DXGI_FORMAT_P010;
        const BYTE *uv = P + Im.Fp[1].Offset + (SIZE_T)Im.Fp[1].Footprint.RowPitch * (y / 2);
        const auto load = [wide](const BYTE *r, UINT i) {
            if (!wide) return (double)r[i];
            UINT16 v;
            memcpy(&v, r + i * 2, 2);
            return (v >> 6) / 4.0;
        };
        const double Y = (load(row, x) - 16.0) / 219.0, U = (load(uv, x & ~1u) - 128.0) / 224.0, V = (load(uv, x | 1u) - 128.0) / 224.0;
        const double r = Y + 1.5748 * V, b = Y + 1.8556 * U, g = (Y - 0.2126 * r - 0.0722 * b) / 0.7152;
        const auto c = [](double v) { return (int)floor((v < 0 ? 0 : v > 1 ? 1 : v) * 255.0 + 0.5); };
        return { c(r), c(g), c(b) };
    }
};

struct Setup {
    DXGI_FORMAT In = DXGI_FORMAT_NV12, Out = DXGI_FORMAT_B8G8R8A8_UNORM;
    D3D12_VIDEO_PROCESS_ALPHA_FILL_MODE Fill = D3D12_VIDEO_PROCESS_ALPHA_FILL_MODE_OPAQUE;
    float Background[4] = { 0, 0, 0, 1 };
    UINT Streams = 1;
    D3D12_VIDEO_FIELD_TYPE Field = D3D12_VIDEO_FIELD_TYPE_NONE;
    UINT OutputIndex = 0;
    bool RecordFirst = false;
};

static DXGI_COLOR_SPACE_TYPE SpaceOf(DXGI_FORMAT f)
{
    return IsPlanar(f) ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

static HRESULT Process(const Setup &s, Image *src, Image &dst, const RECT &target, const D3D12_VIDEO_PROCESS_TRANSFORM *tr,
                       const D3D12_VIDEO_PROCESS_ALPHA_BLENDING *blend = nullptr)
{
    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_DESC od = {};
    od.Format = dst.Fmt; od.ColorSpace = SpaceOf(dst.Fmt); od.AlphaFillMode = s.Fill; od.FrameRate = { 30, 1 };
    memcpy(od.BackgroundColor, s.Background, sizeof(od.BackgroundColor));
    D3D12_VIDEO_PROCESS_INPUT_STREAM_DESC id[2] = {};
    for (UINT i = 0; i < s.Streams; ++i) {
        id[i].Format = src[i].Fmt; id[i].ColorSpace = SpaceOf(src[i].Fmt);
        id[i].SourceAspectRatio = { 1, 1 }; id[i].DestinationAspectRatio = { 1, 1 }; id[i].FrameRate = { 30, 1 };
        id[i].SourceSizeRange = { 4096, 2304, 16, 16 }; id[i].DestinationSizeRange = { 4096, 2304, 16, 16 };
        id[i].EnableOrientation = TRUE;
        id[i].EnableAlphaBlending = blend != nullptr;
        id[i].FieldType = s.Field;
        id[i].DeinterlaceMode = s.Field ? D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_BOB : D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_NONE;
    }
    ComPtr<ID3D12VideoProcessor> vp;
    HRESULT hr = g_vdev->CreateVideoProcessor(0, &od, s.Streams, id, IID_PPV_ARGS(&vp));
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12VideoProcessCommandList> cl;
    if (FAILED(hr = g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS, IID_PPV_ARGS(&a)))) return hr;
    if (FAILED(hr = g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS, a.Get(), nullptr, IID_PPV_ARGS(&cl)))) return hr;

    if (!s.RecordFirst) for (UINT i = 0; i < s.Streams; ++i) CopyImage(src[i], true);

    D3D12_RESOURCE_BARRIER b[3] = {};
    for (UINT i = 0; i <= s.Streams; ++i) {
        const bool out = i == s.Streams;
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition.pResource = out ? dst.Tex.Get() : src[i].Tex.Get();
        b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b[i].Transition.StateAfter = out ? D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE : D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ;
    }
    cl->ResourceBarrier(s.Streams + 1, b);
    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS oa = {};
    oa.OutputStream[0].pTexture2D = dst.Tex.Get();
    oa.TargetRectangle = target;
    D3D12_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS ia[2] = {};
    for (UINT i = 0; i < s.Streams; ++i) {
        ia[i].InputStream[0].pTexture2D = src[i].Tex.Get();
        ia[i].Transform = tr[i];
        ia[i].RateInfo.OutputIndex = s.OutputIndex;
        if (blend) ia[i].AlphaBlending = blend[i];
    }
    cl->ProcessFrames(vp.Get(), &oa, s.Streams, ia);
    for (UINT i = 0; i <= s.Streams; ++i) {
        const D3D12_RESOURCE_STATES t = b[i].Transition.StateBefore;
        b[i].Transition.StateBefore = b[i].Transition.StateAfter;
        b[i].Transition.StateAfter = t;
    }
    cl->ResourceBarrier(s.Streams + 1, b);
    if (FAILED(hr = cl->Close())) return hr;
    if (s.RecordFirst) for (UINT i = 0; i < s.Streams; ++i) CopyImage(src[i], true);
    ID3D12CommandList *l[] = { cl.Get() };
    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    g_vpQ->ExecuteCommandLists(1, l);
    Flush(g_vpQ.Get());
    QueryPerformanceCounter(&t1);
    g_processMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    CopyImage(dst, false);
    return g_dev->GetDeviceRemovedReason();
}

static bool Near(const Rgb &a, const Rgb &b, int tol) { return abs(a.R - b.R) <= tol && abs(a.G - b.G) <= tol && abs(a.B - b.B) <= tol; }

struct Probe { UINT X, Y; Rgb Want; int Alpha; };

static void Report(const char *name, HRESULT hr, Image &dst, const std::vector<Probe> &probes, int tol = 3)
{
    ++g_cases;
    bool ok = SUCCEEDED(hr);
    char detail[160] = "";
    if (ok) {
        Sampler s(dst);
        for (const Probe &p : probes) {
            int alpha = 255;
            const Rgb got = s.At(p.X, p.Y, &alpha);
            if (Near(got, p.Want, tol) && (p.Alpha < 0 || abs(alpha - p.Alpha) <= 1)) continue;
            ok = false;
            snprintf(detail, sizeof(detail), "at %u,%u: %d,%d,%d a%d, want %d,%d,%d a%d", p.X, p.Y, got.R, got.G, got.B, alpha,
                     p.Want.R, p.Want.G, p.Want.B, p.Alpha);
            break;
        }
    }
    if (!ok) ++g_failed;
    printf("%s %s hr=0x%08lx %s\n", ok ? "ok  " : "FAIL", name, (unsigned long)hr, detail);
}

static D3D12_VIDEO_PROCESS_TRANSFORM Move(RECT src, RECT dst, int orientation = 0)
{
    return { src, dst, (D3D12_VIDEO_PROCESS_ORIENTATION)orientation };
}


int main()
{
    ComPtr<IDXGIFactory4> f;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&f));
    ComPtr<IDXGIAdapter1> ad;
    for (UINT i = 0; f && f->EnumAdapters1(i, ad.ReleaseAndGetAddressOf()) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d;
        ad->GetDesc1(&d);
        if (d.VendorId == 0x1414 || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        if (SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_dev))) && SUCCEEDED(g_dev.As(&g_vdev))) break;
        g_dev.Reset();
    }
    if (!g_vdev) { printf("FAIL no D3D12 video device\n"); return 1; }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    HRESULT hr = g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_copyQ));
    qd.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS;
    if (SUCCEEDED(hr)) hr = g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_vpQ));
    if (SUCCEEDED(hr)) hr = g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    if (FAILED(hr)) { printf("FAIL queues 0x%08lx\n", (unsigned long)hr); return 1; }
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    const UINT W = 64, H = 48;
    const auto quadrants = [](UINT x, UINT y) { return y < H / 2 ? (x < W / 2 ? kTl : kTr) : (x < W / 2 ? kBl : kBr); };
    const RECT all = { 0, 0, (LONG)W, (LONG)H };

    /* the eight orientations, scaled to 160 x 96; the list is recorded before the picture is there */
    for (int o = 0; o < 8; ++o) {
        Rgb q[4] = { kTl, kTr, kBl, kBr };
        for (int t = 0; t < (o >> 1); ++t) { const Rgb r[4] = { q[2], q[0], q[3], q[1] }; memcpy(q, r, sizeof(q)); }
        if (o & 1) { const Rgb r[4] = { q[1], q[0], q[3], q[2] }; memcpy(q, r, sizeof(q)); }
        Image src, dst;
        hr = MakeImage(&src, W, H, DXGI_FORMAT_NV12, false);
        if (SUCCEEDED(hr)) hr = MakeImage(&dst, 160, 96, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        if (SUCCEEDED(hr)) {
            Fill(src, quadrants);
            Setup s;
            s.RecordFirst = true;
            const auto tr = Move(all, { 0, 0, 160, 96 }, o);
            hr = Process(s, &src, dst, { 0, 0, 160, 96 }, &tr);
        }
        char name[32];
        snprintf(name, sizeof(name), "orientation %d", o);
        Report(name, hr, dst, { { 40, 24, q[0], 255 }, { 120, 24, q[1], 255 }, { 40, 72, q[2], 255 }, { 120, 72, q[3], 255 } });
        if (hr == DXGI_ERROR_DEVICE_REMOVED) return 1;
    }

    /* the lower right quarter, turned by 90 degrees: the rectangle is in the input surface */
    {
        Image src, dst;
        hr = MakeImage(&src, W, H, DXGI_FORMAT_NV12, false);
        if (SUCCEEDED(hr)) hr = MakeImage(&dst, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, true);
        if (SUCCEEDED(hr)) {
            Fill(src, quadrants);
            const auto tr = Move({ (LONG)W / 2, (LONG)H / 2, (LONG)W, (LONG)H }, { 0, 0, 64, 64 }, 2);
            hr = Process({}, &src, dst, { 0, 0, 64, 64 }, &tr);
        }
        Report("source rectangle turned by 90 degrees", hr, dst, { { 8, 8, kBr, 255 }, { 32, 32, kBr, 255 }, { 56, 56, kBr, 255 } });
    }

    /* letterbox: background in the target rectangle, the rest of the surface keeps what it had */
    {
        Image src, dst, old;
        hr = MakeImage(&src, W, H, DXGI_FORMAT_NV12, false);
        if (SUCCEEDED(hr)) hr = MakeImage(&dst, 128, 128, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        if (SUCCEEDED(hr)) hr = MakeImage(&old, 128, 128, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        if (SUCCEEDED(hr)) {
            Fill(src, quadrants);
            Fill(old, [](UINT, UINT) { return Rgb{ 11, 22, 33 }; }, 77);
            ComPtr<ID3D12Resource> t = old.Tex;
            old.Tex = dst.Tex;
            CopyImage(old, true);
            old.Tex = t;
            Setup s;
            s.Fill = D3D12_VIDEO_PROCESS_ALPHA_FILL_MODE_BACKGROUND;
            const float bg[4] = { 1.0f, 0.5f, 0.0f, 0.25f };
            memcpy(s.Background, bg, sizeof(bg));
            const auto tr = Move(all, { 16, 32, 80, 80 });
            hr = Process(s, &src, dst, { 0, 16, 96, 112 }, &tr);
        }
        Report("letterbox, background, target rectangle", hr, dst,
               { { 32, 44, kTl, 64 }, { 64, 68, kBr, 64 }, { 8, 20, { 255, 128, 0 }, 64 }, { 90, 100, { 255, 128, 0 }, 64 },
                 { 100, 60, { 11, 22, 33 }, 77 }, { 50, 8, { 11, 22, 33 }, 77 }, { 50, 120, { 11, 22, 33 }, 77 } });
    }

    /* two streams: BGRA with alpha 128 and planar alpha 0.5 over NV12 */
    {
        Image src[2], dst;
        hr = MakeImage(&src[0], W, H, DXGI_FORMAT_NV12, false);
        if (SUCCEEDED(hr)) hr = MakeImage(&src[1], 32, 32, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        if (SUCCEEDED(hr)) hr = MakeImage(&dst, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        if (SUCCEEDED(hr)) {
            Fill(src[0], quadrants);
            Fill(src[1], [](UINT, UINT) { return Rgb{ 255, 255, 255 }; }, 128);
            Setup s;
            s.Streams = 2;
            const D3D12_VIDEO_PROCESS_TRANSFORM tr[2] = { Move(all, all), Move({ 0, 0, 32, 32 }, { 0, 0, 20, 20 }) };
            const D3D12_VIDEO_PROCESS_ALPHA_BLENDING bl[2] = { { TRUE, 1.0f }, { TRUE, 0.5f } };
            hr = Process(s, src, dst, all, tr, bl);
        }
        const double a = 128.0 / 255.0 * 0.5;
        const auto over = [a](int c) { return (int)(c + (255 - c) * a + 0.5); };
        Report("two streams, blended", hr, dst, { { 10, 10, { over(kTl.R), over(kTl.G), over(kTl.B) }, 255 }, { 26, 10, kTl, 255 }, { 50, 40, kBr, 255 } });
    }

    /* fields: top rows red, bottom rows blue */
    for (UINT index = 0; index < 2; ++index) {
        for (int order = 1; order <= 2; ++order) {
            Image src, dst;
            hr = MakeImage(&src, W, H, DXGI_FORMAT_NV12, false);
            if (SUCCEEDED(hr)) hr = MakeImage(&dst, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, true);
            if (SUCCEEDED(hr)) {
                Fill(src, [](UINT, UINT y) { return (y & 1) ? kBl : kTl; });
                Setup s;
                s.Field = (D3D12_VIDEO_FIELD_TYPE)order;
                s.OutputIndex = index;
                const auto tr = Move(all, all);
                hr = Process(s, &src, dst, all, &tr);
            }
            const Rgb want = ((index == 0) == (order == 1)) ? kTl : kBl;
            char name[48];
            snprintf(name, sizeof(name), "bob, %s field first, output %u", order == 1 ? "top" : "bottom", index);
            Report(name, hr, dst, { { 20, 20, want, 255 }, { 20, 21, want, 255 }, { 40, 23, want, 255 }, { 60, 46, want, 255 }, { 3, 1, want, 255 } });
        }
    }

    /* formats, 1:1 and scaled down */
    const struct { DXGI_FORMAT In, Out; const char *Name; } fmts[] = {
        { DXGI_FORMAT_NV12, DXGI_FORMAT_B8G8R8A8_UNORM, "NV12 -> BGRA8" },
        { DXGI_FORMAT_P010, DXGI_FORMAT_R10G10B10A2_UNORM, "P010 -> RGB10A2" },
        { DXGI_FORMAT_P010, DXGI_FORMAT_NV12, "P010 -> NV12" },
        { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_NV12, "BGRA8 -> NV12" },
        { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_P010, "RGBA8 -> P010" },
        { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, "BGRA8 -> RGBA8" },
    };
    for (const auto &c : fmts) {
        for (UINT div = 1; div <= 2; ++div) {
            const UINT w = W * 2 / div, h = H * 2 / div;
            Image src, dst;
            hr = MakeImage(&src, W * 2, H * 2, c.In, false);
            if (SUCCEEDED(hr)) hr = MakeImage(&dst, w, h, c.Out, true);
            if (SUCCEEDED(hr)) {
                Fill(src, [&](UINT x, UINT y) { return quadrants(x / 2, y / 2); });
                const auto tr = Move({ 0, 0, (LONG)W * 2, (LONG)H * 2 }, { 0, 0, (LONG)w, (LONG)h });
                hr = Process({}, &src, dst, { 0, 0, (LONG)w, (LONG)h }, &tr);
            }
            char name[48];
            snprintf(name, sizeof(name), "%s 1:%u", c.Name, div);
            Report(name, hr, dst, { { 5, 5, kTl, -1 }, { w / 2 + 6, 7, kTr, -1 }, { w / 4, h - 3, kBl, -1 }, { w - 1, h - 1, kBr, -1 } }, 4);
        }
    }

    /* what is announced has to match: no tone mapping */
    const struct { DXGI_COLOR_SPACE_TYPE In, Out; bool Want; } caps[] = {
        { DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, true },
        { DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, true },
        { DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false },
    };
    for (const auto &c : caps) {
        D3D12_FEATURE_DATA_VIDEO_PROCESS_SUPPORT d = {};
        d.InputSample = { 1920, 1080, { DXGI_FORMAT_NV12, c.In } };
        d.InputFrameRate = { 30, 1 };
        d.OutputFormat = { DXGI_FORMAT_B8G8R8A8_UNORM, c.Out };
        d.OutputFrameRate = { 30, 1 };
        hr = g_vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_PROCESS_SUPPORT, &d, sizeof(d));
        const bool got = SUCCEEDED(hr) && (d.SupportFlags & D3D12_VIDEO_PROCESS_SUPPORT_FLAG_SUPPORTED);
        ++g_cases;
        if (got != c.Want) ++g_failed;
        printf("%s support, colour space %d -> %d: %d hr=0x%08lx\n", got == c.Want ? "ok  " : "FAIL", (int)c.In, (int)c.Out, (int)got, (unsigned long)hr);
    }

    /* cost of one 1080p frame on the processor cores */
    {
        Image src, dst;
        hr = MakeImage(&src, 1920, 1080, DXGI_FORMAT_NV12, false);
        if (SUCCEEDED(hr)) hr = MakeImage(&dst, 1920, 1080, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        LARGE_INTEGER t0, t1, fq;
        QueryPerformanceFrequency(&fq);
        if (SUCCEEDED(hr)) {
            Fill(src, [](UINT, UINT) { return kTl; });
            const RECT r = { 0, 0, 1920, 1080 };
            const auto tr = Move(r, r);
            QueryPerformanceCounter(&t0);
            hr = Process({}, &src, dst, r, &tr);
            QueryPerformanceCounter(&t1);
            printf("     1080p: processing %.1f ms, with upload and read-back %.1f ms\n", g_processMs, (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart);
        }
        Report("1080p", hr, dst, { { 0, 0, kTl, 255 }, { 1919, 1079, kTl, 255 } });
    }

    printf("%s d3d12 vproc: %d of %d cases failed\n", g_failed ? "FAIL" : "PASS", g_failed, g_cases);
    return g_failed ? 1 : 0;
}

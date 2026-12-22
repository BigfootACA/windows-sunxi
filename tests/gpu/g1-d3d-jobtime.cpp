/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 timing of the submit-and-wait path: each frame clears a
// render target, draws `tris` triangles, and then waits for the GPU in one
// of three ways. Prints the time per frame, so that two driver versions can
// be compared (kick latency in the kernel driver, fence wait in the UMD).
//
//   query  Flush, then spin on a D3D11_QUERY_EVENT until the GPU is done
//   map      CopyResource to a staging texture and Map it (a read-back); one pixel is read
//   mapread  the same, and the whole mapped image is copied out
//   flush    Flush only; the last frame is waited for with an event query
//   vbdiscard / vbappend / vbwhole / vbpartial   Update a 64 KiB vertex
//   buffer after submission (even frames) or after completion (odd frames).
// With the prefix "srv" (srvmap, srvmapread, ...) the render target can also
// be sampled, as the ones of applications and of DWM are: the PowerVR driver
// stores those compressed, and reads them back through another path.
// The checksum sums the pixels looked at over all frames (mapread: the first,
// the centre and the last one). Compare it between runs with the same
// arguments; WARP may round colours differently.
//
// Build with /DJOBTIME_ETW and advapi32.lib for optional per-frame QPC
// timestamps (query and flush). Events are written outside the timed loop.
// usage: g1-d3d-jobtime.exe hw|warp [mode] [frames] [width] [height] [tris]
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    std::printf("FAIL %s = 0x%08lx (line %d)\n", #expr, (unsigned long)hr_, __LINE__); return 1; } } while (0)

struct Vtx { float x, y; float r, g, b, a; };

static IDXGIAdapter *findAdapter(const wchar_t *needle)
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

static double nowMs()
{
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

struct FrameTime {
    LONGLONG start, draw, endQuery, flush, done;
    unsigned retries;
    LONGLONG updateStart, mapped, updateEnd;
};

#ifdef JOBTIME_ETW
#include <TraceLoggingProvider.h>
TRACELOGGING_DEFINE_PROVIDER(jobTime, "WindowsSunxi.JobTime",
    (0xea574f3e, 0xc575, 0x4808, 0x93, 0xe0, 0x71, 0xbb, 0xaa, 0xf5, 0x3d, 0x00));

static LONGLONG ticks()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Bound the ETW/QPC offset by bracketing each event with two counter reads.
static void clockSamples()
{
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    for (int i = 0; i < 8; ++i) {
        const LONGLONG before = ticks();
        TraceLoggingWrite(jobTime, "JobClock", TraceLoggingInt64(before, "Before"),
                          TraceLoggingInt64(freq.QuadPart, "Hz"));
        const LONGLONG after = ticks();
        TraceLoggingWrite(jobTime, "JobClockEnd", TraceLoggingInt64(after, "After"));
    }
}
#else
static constexpr LONGLONG ticks() { return 0; }
#endif

// Returns false if the GPU did not finish within five seconds.
static bool pollQuery(ID3D11DeviceContext *ctx, ID3D11Query *query, FrameTime *frame)
{
    const double start = nowMs();
    BOOL done = FALSE;
    while (ctx->GetData(query, &done, sizeof(done), 0) != S_OK || !done) {
        if (frame) ++frame->retries;
        if (nowMs() - start > 5000.0) return false;
        SwitchToThread();
    }
    return true;
}

static bool waitQuery(ID3D11DeviceContext *ctx, ID3D11Query *query, FrameTime *frame = nullptr)
{
    ctx->End(query);
    if (frame) frame->endQuery = ticks();
    ctx->Flush();
    if (frame) frame->flush = ticks();
    return pollQuery(ctx, query, frame);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::printf("usage: %s hw|warp [[srv]query|map|mapread|flush|vbdiscard|vbappend|vbwhole|vbpartial|vbmiddle|vboutside|vbcheck|vbstress] [frames] [width] [height] [tris] [cpu]\n", argv[0]);
        return 2;
    }
    const bool warp = !std::strcmp(argv[1], "warp");
    const char *mode = argc > 2 ? argv[2] : "query";
    const int frames = argc > 3 ? std::max(1, std::atoi(argv[3])) : 200;
    const UINT W = argc > 4 ? (UINT)std::atoi(argv[4]) : 640u;
    const UINT H = argc > 5 ? (UINT)std::atoi(argv[5]) : 480u;
    const UINT tris = argc > 6 ? (UINT)std::atoi(argv[6]) : 12u;
    if (argc > 7) {
        const unsigned cpu = (unsigned)std::atoi(argv[7]);
        if (cpu >= sizeof(DWORD_PTR) * 8 || !SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu))
            return 2;
    }
    // srv...: the render target can also be sampled (what applications and
    // DWM draw into); ...read: copy the whole mapped image out.
    const bool modeSrv = !std::strncmp(mode, "srv", 3);
    const char *baseMode = modeSrv ? mode + 3 : mode;
    const bool modeRead = !std::strcmp(baseMode, "mapread");
    const bool modeMap = modeRead || !std::strcmp(baseMode, "map");
    const bool modeFlush = !std::strcmp(baseMode, "flush");
    const bool discard = !std::strcmp(mode, "vbdiscard");
    const bool append = !std::strcmp(mode, "vbappend");
    const bool middle = !std::strcmp(mode, "vbmiddle");
    const bool outside = !std::strcmp(mode, "vboutside");
    const bool fullStress = !std::strcmp(mode, "vbfullstress");
    const bool waitStress = !std::strcmp(mode, "vbwaitstress");
    const bool lateStress = !std::strcmp(mode, "vblatestress");
    const bool stress = fullStress || waitStress || lateStress || !std::strcmp(mode, "vbstress");
    const bool check = !std::strcmp(mode, "vbcheck");
    const bool partial = middle || outside || check || !std::strcmp(mode, "vbpartial");
    const bool dynamic = discard || append;
    const bool buffer = dynamic || stress || partial || !std::strcmp(mode, "vbwhole");
    if (buffer && (tris == 0 || tris > 256)) return 2;
    if (!buffer && !modeMap && !modeFlush && std::strcmp(baseMode, "query")) { std::printf("FAIL unknown mode %s\n", mode); return 2; }
    std::vector<unsigned char> readBack(modeRead ? (size_t)W * H * 4u : 0u);

    IDXGIAdapter *adapter = warp ? nullptr : findAdapter(L"PowerVR"); if (!warp && !adapter) adapter = findAdapter(L"Allwinner");
    if (!warp && !adapter) { std::printf("FAIL no Allwinner adapter\n"); return 1; }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    CHECK(D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    const char source[] =
        "struct V { float4 p: SV_POSITION; float4 c: COLOR; };"
        "V vs(float2 p: POSITION, float4 c: COLOR) { V o; o.p = float4(p,0,1); o.c = c; return o; }"
        "float4 ps(V i): SV_TARGET { return i.c; }";
    ID3DBlob *vsCode = nullptr, *psCode = nullptr;
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsCode, nullptr));
    CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psCode, nullptr));
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    CHECK(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
    CHECK(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps));
    const D3D11_INPUT_ELEMENT_DESC attrs[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout *layout = nullptr;
    CHECK(dev->CreateInputLayout(attrs, 2, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout));

    // Small triangles on a grid, so that the fragment work stays light and
    // the time measured is the driver's, not the fill rate.
    std::vector<Vtx> v(tris * 3u);
    for (UINT t = 0; t < tris; ++t) {
        const float cx = -0.9f + 1.8f * (float)(t % 16u) / 15.0f;
        const float cy = -0.9f + 1.8f * (float)((t / 16u) % 16u) / 15.0f;
        const Vtx tri[3] = {
            {cx - 0.04f, cy - 0.04f, 1, 0, 0, 1}, {cx, cy + 0.04f, 0, 1, 0, 1}, {cx + 0.04f, cy - 0.04f, 0, 0, 1, 1}};
        std::memcpy(&v[t * 3u], tri, sizeof(tri));
    }
    const UINT drawnBytes = (UINT)(v.size() * sizeof(Vtx));
    const UINT bufferBytes = (stress && argc > 8 && !std::strcmp(argv[8], "large")) ? 131072u : 65536u;
    constexpr UINT first = 1024;
    const UINT base = (middle || outside || check) ? first : 0;
    if (buffer) {
        v.resize((bufferBytes + sizeof(Vtx) - 1) / sizeof(Vtx));
        if (base) std::memcpy(v.data() + base, v.data(), drawnBytes);
        // Keep a nonzero suffix as a guard against a discarded tail.
        if (base) v[2000].r = 0.8125f;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = buffer ? bufferBytes : drawnBytes;
    bd.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
    if (dynamic) bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = v.data();
    ID3D11Buffer *vbuf = nullptr;
    CHECK(dev->CreateBuffer(&bd, &init, &vbuf));

    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | (modeSrv ? D3D11_BIND_SHADER_RESOURCE : 0u);
    ID3D11Texture2D *rt = nullptr, *staging = nullptr;
    CHECK(dev->CreateTexture2D(&td, nullptr, &rt));
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(dev->CreateTexture2D(&td, nullptr, &staging));
    ID3D11RenderTargetView *rtv = nullptr;
    CHECK(dev->CreateRenderTargetView(rt, nullptr, &rtv));
    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    ID3D11Query *query = nullptr;
    CHECK(dev->CreateQuery(&qd, &query));

    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);
    UINT stride = sizeof(Vtx), offset = (middle || check) ? base * (UINT)sizeof(Vtx) : 0;
    ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);

    if (stress) {
        // Each draw reads one of eight index triples. Overwrite either the
        // indices or the selected vertices before reading the previous image.
        Vtx tri[3] = {{-1,-1,1,0,0,1}, {-1,3,1,0,0,1}, {3,-1,1,0,0,1}};
        for (UINT j = 0; j < 24; ++j) {
            for (Vtx &p : tri) {
                p.r = (float)(j & 1u);
                p.g = 1 - p.r;
                p.b = (float)(j + 1) / 255;
            }
            std::memcpy(v.data() + j * 3, tri, sizeof(tri));
        }
        ctx->UpdateSubresource(vbuf, 0, nullptr, v.data(), 0, 0);
        std::vector<UINT> indices(bufferBytes / sizeof(UINT), 0xa55a5aa5u);
        for (UINT j = 0; j < 8; ++j)
            for (UINT k = 0; k < 3; ++k) indices[256 + j * 3 + k] = j * 9 + k;
        ID3D11Buffer *ib = nullptr, *copy = nullptr;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        init.pSysMem = indices.data();
        CHECK(dev->CreateBuffer(&bd, &init, &ib));
        bd.BindFlags = 0;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        CHECK(dev->CreateBuffer(&bd, nullptr, &copy));
        ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0);
        unsigned errors = 0;
        auto colorOf = [&](unsigned vert) {
            const auto &p = v[vert];
            return 0xff000000u | (unsigned)(p.r * 255 + 0.5f) << 16 |
                   (unsigned)(p.g * 255 + 0.5f) << 8 | (unsigned)(p.b * 255 + 0.5f);
        };
        D3D11_VIEWPORT center{(float)W/4, (float)H/4, (float)W/2, (float)H/2, 0, 1};
        ctx->RSSetViewports(1, &center);
        for (int i = 0; i < frames; ++i) {
            const UINT at = 256 + (i % 8) * 3;
            const UINT firstVertex = indices[at];
            const unsigned expected = colorOf(firstVertex);
            const double before = nowMs();
            const float border[4] = {0, 0, (float)(i & 255)/255, 1};
            ctx->ClearRenderTargetView(rtv, border);
            ctx->DrawIndexed(3, at, 0);
            if (waitStress) {
                if (!waitQuery(ctx, query)) return 1;
            } else if (i & 2) ctx->Flush();
            const bool changeIndex = (i & 8) != 0;
            ID3D11Buffer *dst = changeIndex ? ib : vbuf;
            const auto *data = changeIndex ? (const unsigned char *)indices.data() : (const unsigned char *)v.data();
            const UINT start = changeIndex ? at * 4u : firstVertex * (UINT)sizeof(Vtx);
            const UINT length = changeIndex ? 12u : (UINT)sizeof(tri);
            D3D11_BOX range{start, 0, 0, start + length, 1, 1};
            if (changeIndex) {
                for (UINT k = 0; k < 3; ++k)
                    indices[at + k] = (firstVertex % 9u == 6u ? firstVertex - 6u : firstVertex + 3u) + k;
            } else {
                for (UINT k = 0; k < 3; ++k) {
                    v[firstVertex + k].r = (float)(i & 255) / 255;
                    v[firstVertex + k].g = (float)(i >> 8 & 255) / 255;
                }
            }
            auto update = [&]() {
            if (fullStress || i % 29 == 13) {
                if (changeIndex) indices.back() ^= (UINT)i;
                else v[2000].r = (float)i;
                ctx->UpdateSubresource(dst, 0, nullptr, data, 0, 0);
            } else {
                ctx->UpdateSubresource(dst, 0, &range, data + start, 0, 0);
            }
            };
            const double updateAt = nowMs();
            if (!lateStress) update();
            const double after = nowMs();
            ctx->CopyResource(staging, rt);
            D3D11_MAPPED_SUBRESOURCE read{};
            CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &read));
            unsigned pixel;
            std::memcpy(&pixel, (const unsigned char *)read.pData + read.RowPitch * (H / 2u) + 4u * (W / 2u), 4);
            const unsigned tick = *(const unsigned char *)read.pData;
            ctx->Unmap(staging, 0);
            if (pixel != expected || tick != (unsigned)(i & 255)) {
                ctx->CopyResource(staging, rt);
                CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &read));
                unsigned retry;
                std::memcpy(&retry, (const unsigned char *)read.pData + read.RowPitch * (H / 2u) + 4u * (W / 2u), 4);
                ctx->Unmap(staging, 0);
                if (++errors <= 6) std::printf("FAIL stress draw %d expected %08x pixel %08x after %08x border %u retry %08x before %.1f update %.1f us\n", i, expected, pixel, colorOf(indices[at]), tick, retry, 1e3*(updateAt-before),1e3*(after-updateAt));
            }
            if (lateStress) update();
            if (i % 8 == 7 || i == frames - 1 || pixel != expected) {
                for (auto *from : {ib, vbuf}) {
                    ctx->CopyResource(copy, from);
                    CHECK(ctx->Map(copy, 0, D3D11_MAP_READ, 0, &read));
                    const void *ref = from == ib ? (const void *)indices.data() : (const void *)v.data();
                    const bool ok = !std::memcmp(ref, read.pData, bufferBytes);
                    ctx->Unmap(copy, 0);
                    if (!ok) {
                        std::printf("FAIL stress %s frame %d\n", from == ib ? "IB" : "VB", i);
                        return 1;
                    }
                }
            }
        }
        if (errors) { std::printf("Wrong images %u of %d, data readback OK\n", errors, frames); return 1; }
        std::printf("Rotating VB/IB data and prior draws OK (%d frames)\n", frames);
        return dev->GetDeviceRemovedReason() == S_OK ? 0 : 1;
    }

    if (check) {
        // The earlier draw must retain its storage even if an overlapping
        // update is issued before it is submitted or before the fence signals.
        const float black[4] = {0, 0, 0, 1};
        D3D11_BOX patch{offset, 0, 0, offset + 3u * (UINT)sizeof(Vtx), 1, 1};
        Vtx triangle[3] = {{-1,-1,1,0,0,1}, {-1,3,1,0,0,1}, {3,-1,1,0,0,1}};
        ctx->UpdateSubresource(vbuf, 0, &patch, triangle, 0, 0);
        for (int i = 0; i < frames; ++i) {
            ctx->ClearRenderTargetView(rtv, black);
            ctx->Draw(3, 0);
            if (i & 2) ctx->Flush();
            for (auto &vertex : triangle) {
                vertex.r = (float)(i & 1);
                vertex.g = 1 - vertex.r;
            }
            ctx->UpdateSubresource(vbuf, 0, &patch, triangle, 0, 0);
            ctx->CopyResource(staging, rt);
            D3D11_MAPPED_SUBRESOURCE image{};
            CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &image));
            const auto *row = (const unsigned char *)image.pData + image.RowPitch * (H / 2u);
            unsigned pixel;
            std::memcpy(&pixel, row + 4u * (W / 2u), sizeof(pixel));
            ctx->Unmap(staging, 0);
            if (pixel != ((i & 1) ? 0xff00ff00u : 0xffff0000u)) {
                std::printf("FAIL earlier draw %d pixel %08x\n", i, pixel);
                return 1;
            }
        }
        std::printf("Old vertex data OK (%d draws)\n", frames);
        return dev->GetDeviceRemovedReason() == S_OK ? 0 : 1;
    }

    // Warm up: shader variants, first-use allocations.
    for (int i = 0; i < 3; ++i) {
        const float c[4] = {0, 0, 0, 1};
        ctx->ClearRenderTargetView(rtv, c);
        ctx->Draw(tris * 3u, 0);
        if (!waitQuery(ctx, query)) { std::printf("FAIL warm-up frame %d did not complete in 5 s\n", i); return 1; }
    }

    std::vector<double> ms((size_t)frames);
    unsigned checksum = 0;
#ifdef JOBTIME_ETW
    if (TraceLoggingRegister(jobTime) != ERROR_SUCCESS) return 1;
    const bool record = !modeMap && TraceLoggingProviderEnabled(jobTime, 0, 0);
    std::vector<FrameTime> samples((record || buffer) ? (size_t)frames : 0u);
    if (record) clockSamples();
#endif
    const double begin = nowMs();
    for (int f = 0; f < frames; ++f) {
        FrameTime *frame = nullptr;
#ifdef JOBTIME_ETW
        if (record || buffer) frame = &samples[(size_t)f];
#endif
        const double t0 = nowMs();
        if (frame) frame->start = ticks();
        const float c[4] = {(float)(f & 15) / 15.0f, 0.25f, 0.5f, 1};
        ctx->ClearRenderTargetView(rtv, c);
        ctx->Draw(tris * 3u, 0);
        if (frame) frame->draw = ticks();
        if (buffer) {
            const bool idle = (f & 1) != 0;
            ctx->End(query);
            if (frame) frame->endQuery = ticks();
            ctx->Flush();
            if (frame) frame->flush = ticks();
            if (idle && !pollQuery(ctx, query, frame)) return 1;
            // Append writes only past the range referenced by Draw. A partial
            // update overwrites the vertices that the GPU was just given.
            v[base].r = (float)((f + 1) & 15) / 16.0f;
            if (frame) frame->updateStart = ticks();
            if (dynamic) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                CHECK(ctx->Map(vbuf, 0, discard ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped));
                if (frame) frame->mapped = ticks();
                auto *dst = static_cast<unsigned char *>(mapped.pData);
                std::memcpy(dst + (append ? drawnBytes : 0), v.data(), append ? drawnBytes : bufferBytes);
                ctx->Unmap(vbuf, 0);
            } else {
                const UINT left = base * (UINT)sizeof(Vtx);
                D3D11_BOX box{left, 0, 0, left + drawnBytes, 1, 1};
                ctx->UpdateSubresource(vbuf, 0, partial ? &box : nullptr, v.data() + base, 0, 0);
            }
            if (frame) frame->updateEnd = ticks();
            if (!idle && !pollQuery(ctx, query, frame)) return 1;
        } else if (modeMap) {
            ctx->CopyResource(staging, rt);
            D3D11_MAPPED_SUBRESOURCE map;
            CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
            if (modeRead) {
                for (UINT y = 0; y < H; ++y)
                    std::memcpy(&readBack[(size_t)y * W * 4u], (const unsigned char *)map.pData + (size_t)y * map.RowPitch, (size_t)W * 4u);
                // Centre of the image: inside the triangles' area or the clear colour, both known.
                unsigned px;
                std::memcpy(&px, &readBack[((size_t)(H / 2u) * W + W / 2u) * 4u], 4);
                checksum += px + readBack[0] + readBack[readBack.size() - 1u];
            } else {
                checksum += *(const unsigned *)map.pData;
            }
            ctx->Unmap(staging, 0);
        } else if (modeFlush) {
            ctx->Flush();
            if (frame) {
                frame->endQuery = frame->draw;
                frame->flush = ticks();
            }
        } else if (!waitQuery(ctx, query, frame)) {
            std::printf("FAIL frame %d did not complete in 5 s\n", f);
            return 1;
        }
        if (frame) frame->done = ticks();
        ms[(size_t)f] = nowMs() - t0;
    }
    if (modeFlush && !waitQuery(ctx, query)) { std::printf("FAIL the last frame did not complete in 5 s\n"); return 1; }
    const double total = nowMs() - begin;
    const HRESULT removed = dev->GetDeviceRemovedReason();

#ifdef JOBTIME_ETW
    if (record) {
        clockSamples();
        for (int i = 0; i < frames; ++i) {
            const FrameTime &frame = samples[(size_t)i];
            TraceLoggingWrite(jobTime, "JobFrame",
                TraceLoggingString(mode, "Mode"), TraceLoggingInt32(i, "Frame"),
                TraceLoggingInt64(frame.start, "Start"), TraceLoggingInt64(frame.draw, "Draw"),
                TraceLoggingInt64(frame.endQuery, "EndQuery"), TraceLoggingInt64(frame.flush, "Flush"),
                TraceLoggingInt64(frame.done, "Done"), TraceLoggingUInt32(frame.retries, "Retries"),
                TraceLoggingInt64(frame.updateStart, "UpdateStart"), TraceLoggingInt64(frame.mapped, "Mapped"),
                TraceLoggingInt64(frame.updateEnd, "UpdateEnd"));
        }
    }
    TraceLoggingUnregister(jobTime);
    if (buffer && frames > 1) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        std::vector<double> updates[2];
        for (int i = 0; i < frames; ++i)
            updates[i & 1].push_back((samples[i].updateEnd - samples[i].updateStart) * 1e6 / frequency.QuadPart);
        for (auto &u : updates) std::sort(u.begin(), u.end());
        std::printf("CPU %lu %s busy %.1f idle %.1f us\n", GetCurrentProcessorNumber(), mode,
                    updates[0][updates[0].size()/2], updates[1][updates[1].size()/2]);
    }
#endif
    if (buffer) {
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bd.BindFlags = 0;
        ID3D11Buffer *copy = nullptr;
        CHECK(dev->CreateBuffer(&bd, nullptr, &copy));
        ctx->CopyResource(copy, vbuf);
        D3D11_MAPPED_SUBRESOURCE read{};
        CHECK(ctx->Map(copy, 0, D3D11_MAP_READ, 0, &read));
        if (append) {
            std::memcpy(v.data() + tris * 3u, v.data(), drawnBytes);
            v[0].r = 1;
        }
        const bool match = !std::memcmp(read.pData, v.data(), bufferBytes);
        ctx->Unmap(copy, 0);
        copy->Release();
        if (!match) { std::printf("FAIL vertex data mismatch\n"); return 1; }
        std::printf("Vertex readback OK (%u bytes)\n", bufferBytes);
    }
    std::sort(ms.begin(), ms.end());
    std::printf("%s %s %ux%u tris=%u frames=%d: total %.1f ms, %.3f ms/frame (%.1f fps); "
                "per frame min %.3f median %.3f p90 %.3f max %.3f ms; removed 0x%08lx checksum %08x\n",
                warp ? "warp" : "hw", mode, W, H, tris, frames, total, total / frames, 1000.0 * frames / total,
                ms.front(), ms[ms.size() / 2], ms[ms.size() * 9 / 10], ms.back(),
                (unsigned long)removed, checksum);
    return removed == S_OK ? 0 : 1;
}

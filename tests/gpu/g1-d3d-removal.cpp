/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-d3d-removal: programs that keep drawing and uploading while the GPU device goes away, as at a
// driver update. The device has to report its removal, nothing may crash, and a new one has to work.
// Needs administrator rights: it restarts the device itself.
//
// usage: g1-d3d-removal.exe INSTANCE_ID [RESTARTS (4)]
//   aarch64-w64-mingw32-clang++ -O1 -static -s -o g1-d3d-removal.exe g1-d3d-removal.cpp -ld3d11 -ldxgi -ld3dcompiler_47 -luuid
#include "g1-d3d-edges.h"
#include <atomic>
#include <thread>

static std::atomic<unsigned> frames, removed, created;
static std::atomic<bool> stop;

static void draw(unsigned kind)
{
    while (!stop) {
        Gpu g;
        if (!open(&g, false)) { SwitchToThread(); continue; }   // Not back yet.
        Scene s(g, "Texture2D t : register(t0); Texture2D none : register(t3); cbuffer C : register(b2) { float4 zero; };\nstruct V { float4 p : SV_Position; };\nV vs(uint id : SV_VertexID) { V v; v.p = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); return v; }\nfloat4 ps(V v) : SV_Target { return t.Load(int3(v.p.xy, 0)) + zero + none.Load(int3(v.p.xy, 0)); }\n");
        const UINT size = kind & 1 ? 1024 : 256;
        ID3D11Texture2D *t = g.tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, size, size);
        ID3D11ShaderResourceView *v = g.srv(t);
        std::vector<UINT> p(size * size, 0xff336699);
        ++created;
        bool short_lived = false;
        for (bool gone = !g.error.empty(); !gone && !stop;) {
            g.ctx->PSSetShaderResources(0, 1, &v);
            for (int i = 0; i < 4; ++i) {
                g.ctx->Draw(3, 0);
                g.ctx->UpdateSubresource(t, 0, nullptr, p.data(), size * 4, 0);   // Between draws: through a staging buffer.
            }
            if (kind & 2) { ID3D11Buffer *b = nullptr; const D3D11_BUFFER_DESC d = {65536, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0}; const D3D11_SUBRESOURCE_DATA init = {p.data(), 0, 0}; if (SUCCEEDED(g.dev->CreateBuffer(&d, &init, &b))) b->Release(); }
            g.ctx->Flush();
            ++frames;
            gone = FAILED(g.dev->GetDeviceRemovedReason());
            if (kind >= 4) { short_lived = !gone; break; }   // A device for one picture: what is made on first use is made all the time.
        }
        if (!stop && !short_lived) ++removed;
        // Everything is released after the removal.
        g.ctx->ClearState();
        if (v) v->Release();
        if (t) t->Release();
        if (s.v) s.v->Release();
        if (s.t) s.t->Release();
        g.ctx->Release();
        g.dev->Release();
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) { std::printf("usage: g1-d3d-removal.exe INSTANCE_ID [RESTARTS]\n"); return 2; }
    const unsigned restarts = argc > 2 ? std::strtoul(argv[2], nullptr, 0) : 4;
    SetUnhandledExceptionFilter(crashed);
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 6; ++i) threads.emplace_back(draw, i);
    const std::string command = std::string("pnputil /restart-device \"") + argv[1] + "\" >nul";
    for (unsigned i = 0; i < restarts; ++i) {
        // Restart while all of them draw.
        for (const unsigned at = frames + 200; frames < at;) SwitchToThread();
        std::system(command.c_str());
    }
    for (const unsigned at = frames + 200; frames < at;) SwitchToThread();
    stop = true;
    for (std::thread &t : threads) t.join();
    // The new device draws what it should.
    Gpu g;
    bool ok = open(&g, false);
    if (ok) { Scene s(g); g.ctx->Draw(3, 0); const Bytes r = g.read(s.t, 4); ok = g.error.empty() && r.size() == N * N * 4 && r[2] == 64 && r[3] == 255; }
    std::printf("%s: %u restarts, %u frames, %u devices, %u saw their removal, picture %s\n", ok && removed >= restarts ? "PASS" : "FAIL", restarts, frames.load(), created.load(), removed.load(), ok ? "right" : "wrong");
    return !ok;
}

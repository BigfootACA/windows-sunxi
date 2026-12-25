/* SPDX-License-Identifier: GPL-2.0-or-later */
// g1-d3d9-depthbias: D3DRS_DEPTHBIAS and D3DRS_SLOPESCALEDEPTHBIAS on every depth format. The bias is an
// absolute depth in Direct3D 9, whatever the format. A triangle at depth 0.5 + distance is drawn
// over a cleared depth of 0.5 with LESS: it shows when distance + bias < 0.
//
//   aarch64-w64-mingw32-clang++ -O1 -static -s -o g1-d3d9-depthbias.exe g1-d3d9-depthbias.cpp -ld3d9 -luser32
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <cstring>

struct Vertex { float x, y, z, w; DWORD color; };

int main()
{
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    HWND window = CreateWindowA("STATIC", "depthbias", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    D3DPRESENT_PARAMETERS pp = {};
    pp.BackBufferWidth = pp.BackBufferHeight = 64; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.Windowed = TRUE; pp.hDeviceWindow = window;
    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = d3d ? d3d->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev) : E_FAIL;
    if (FAILED(hr)) { std::printf("FAIL no device 0x%08lx\n", (unsigned long)hr); return 2; }
    IDirect3DSurface9 *rt = nullptr, *copy = nullptr;
    dev->CreateRenderTarget(64, 64, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr);
    dev->CreateOffscreenPlainSurface(64, 64, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr);
    if (!rt || !copy) { std::printf("FAIL no surfaces\n"); return 2; }
    dev->SetRenderTarget(0, rt);
    static const struct { D3DFORMAT format; const char *name; } formats[] = {{D3DFMT_D16, "D16"}, {D3DFMT_D24S8, "D24S8"}, {D3DFMT_D24X8, "D24X8"}, {(D3DFORMAT)82, "D32F_LOCKABLE"}};
    static const struct { float distance, bias, slope; } cases[] = {
        {0.001f, 0, 0}, {-0.001f, 0, 0}, {0.001f, -0.002f, 0}, {0.001f, -0.0005f, 0}, {-0.001f, 0.002f, 0}, {-0.001f, 0.0005f, 0}, {0.1f, -0.11f, 0}, {0.1f, -0.09f, 0}, {0.001f, 0, -8}, {-0.001f, 0, 8}};
    int failed = 0, run = 0;
    for (const auto &f : formats) {
        IDirect3DSurface9 *depth = nullptr;
        if (FAILED(dev->CreateDepthStencilSurface(64, 64, f.format, D3DMULTISAMPLE_NONE, 0, FALSE, &depth, nullptr))) { std::printf("skip %s\n", f.name); continue; }
        dev->SetDepthStencilSurface(depth);
        for (const auto &c : cases) {
            dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 0.5f, 0);
            dev->BeginScene();
            dev->SetRenderState(D3DRS_LIGHTING, FALSE);
            dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            dev->SetRenderState(D3DRS_ZENABLE, TRUE);
            dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
            DWORD bias, slope;
            std::memcpy(&bias, &c.bias, 4); std::memcpy(&slope, &c.slope, 4);
            dev->SetRenderState(D3DRS_DEPTHBIAS, bias);
            dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, slope);
            dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
            // With a slope the depth changes by 0.00025 a pixel, 0 in the middle of the picture.
            const float z = 0.5f + c.distance, d = c.slope != 0 ? 0.00025f * 32 : 0;
            const Vertex v[6] = {{-0.5f, -0.5f, z - d, 1, ~0u}, {63.5f, -0.5f, z + d, 1, ~0u}, {-0.5f, 63.5f, z - d, 1, ~0u}, {63.5f, -0.5f, z + d, 1, ~0u}, {63.5f, 63.5f, z + d, 1, ~0u}, {-0.5f, 63.5f, z - d, 1, ~0u}};
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, v, sizeof(Vertex));
            dev->EndScene();
            hr = dev->GetRenderTargetData(rt, copy);
            D3DLOCKED_RECT r;
            if (FAILED(hr) || FAILED(copy->LockRect(&r, nullptr, D3DLOCK_READONLY))) { std::printf("FAIL read back 0x%08lx\n", (unsigned long)hr); return 2; }
            const bool shown = ((const DWORD *)((const char *)r.pBits + 32 * r.Pitch))[32] != 0, want = c.distance + c.bias + c.slope * 0.00025f < 0;
            copy->UnlockRect();
            ++run;
            if (shown != want) { ++failed; std::printf("FAIL %s distance %g bias %g slope %g: %s\n", f.name, c.distance, c.bias, c.slope, shown ? "shown" : "hidden"); }
        }
        dev->SetDepthStencilSurface(nullptr);
        depth->Release();
    }
    std::printf("%s: %d of %d failed\n", failed ? "FAIL" : "PASS", failed, run);
    return failed != 0;
}

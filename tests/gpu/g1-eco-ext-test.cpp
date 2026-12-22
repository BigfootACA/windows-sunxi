// SPDX-License-Identifier: MIT
// g1-eco-ext-test.cpp - #60 D3D9 / Vulkan / OpenCL Ecosystem Extensions Verification
// Section A (D3D9):
//   A1. CubeMap 6-face SM 3.0 texCUBE sampling
//   A2. VolumeTexture 3D SM 3.0 tex3D sampling (4 Z-slices)
//   A3. Hardware Instancing (SetStreamSourceFreq INDEXEDDATA + INSTANCEDATA)
//   A4. INTZ Depth Texture (render depth -> unbind DSV -> sample depth as texture)
//   A5. D3D9Ex <-> D3D11 SharedHandle Zero-Copy Interop (WPF D3DImage path, both directions)
// Section B (Vulkan 1.3/1.4):
//   B1. API >= 1.3 + VK_KHR_dynamic_rendering + VK_KHR_timeline_semaphore + VK_KHR_synchronization2
//   B2. Timeline Semaphore (host signal 1 -> GPU QueueSubmit2 wait 1 / signal 2 -> host wait 2)
//   B3. Dynamic Rendering (vkCmdBeginRendering/EndRendering) + Synchronization2 (vkCmdPipelineBarrier2)
//   B4. Win32 WSI VK_PRESENT_MODE_MAILBOX_KHR swapchain present
// Section C (OpenCL 3.0):
//   C1. CL_DEVICE_IMAGE_SUPPORT + cl_khr_3d_image_writes + cl_khr_d3d11_sharing + cl_khr_gl_sharing
//   C2. OpenCL 2D Image GPU kernel (read_imagef / write_imagef / get_image_width)
//   C3. OpenCL 3D Image GPU kernel (read_imagef / write_imagef / get_image_depth across 4 Z-slices)
//   C4. cl_khr_d3d11_sharing (ID3D11Texture2D <-> OpenCL 2D Image GPU kernel invert)
//   C5. cl_khr_gl_sharing (OpenGL 4.0 GL_TEXTURE_2D <-> OpenCL 2D Image GPU kernel invert)

#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#define CL_TARGET_OPENCL_VERSION 300
#define CL_USE_DEPRECATED_OPENCL_1_2_APIS
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <GL/gl.h>
#include <vulkan/vulkan.h>
#include <CL/cl.h>
#include <CL/cl_gl.h>
#include <CL/cl_d3d11.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>

static int g_pass = 0, g_fail = 0;

static void Check(bool cond, const char *name, const char *detail = nullptr) {
    if (cond) {
        g_pass++;
        printf("PASS: %s%s%s\n", name, detail ? " — " : "", detail ? detail : "");
    } else {
        g_fail++;
        printf("FAIL: %s%s%s\n", name, detail ? " — " : "", detail ? detail : "");
    }
    fflush(stdout);
}

static HWND MakeTestWindow(const wchar_t *clsName, int w, int h) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = clsName;
    RegisterClassW(&wc);
    return CreateWindowW(clsName, L"eco-test", WS_OVERLAPPEDWINDOW, 0, 0, w, h,
                         nullptr, nullptr, wc.hInstance, nullptr);
}

static ID3DBlob *CompileHlsl(const char *src, const char *entry, const char *target) {
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &err);
    if (FAILED(hr)) {
        if (err) {
            fprintf(stderr, "HLSL error (%s %s): %s\n", entry, target, (const char *)err->GetBufferPointer());
            err->Release();
        }
        return nullptr;
    }
    if (err) err->Release();
    return code;
}

// ============================================================================
// SECTION A: D3D9 Ecosystem Extensions
// ============================================================================

static bool ReadD3D9RtPixel(IDirect3DDevice9Ex *dev, IDirect3DSurface9 *rt, int x, int y, uint8_t bgra[4]) {
    D3DSURFACE_DESC sd = {};
    rt->GetDesc(&sd);
    IDirect3DSurface9 *sys = nullptr;
    if (FAILED(dev->CreateOffscreenPlainSurface(sd.Width, sd.Height, sd.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)))
        return false;
    bool ok = false;
    if (SUCCEEDED(dev->GetRenderTargetData(rt, sys))) {
        D3DLOCKED_RECT lr = {};
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            memcpy(bgra, (const uint8_t *)lr.pBits + y * lr.Pitch + x * 4, 4);
            sys->UnlockRect();
            ok = true;
        }
    }
    sys->Release();
    return ok;
}

static void RunSectionA_D3D9() {
    printf("\n--- Section A: D3D9 Ecosystem Extensions ---\n");
    HWND hwnd = MakeTestWindow(L"SunxiEcoD3D9", 128, 128);
    IDirect3D9Ex *d3d = nullptr;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d)) || !d3d) {
        Check(false, "A0_D3D9ExInit", "Direct3DCreate9Ex failed");
        DestroyWindow(hwnd);
        return;
    }
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.hDeviceWindow = hwnd;
    IDirect3DDevice9Ex *dev = nullptr;
    if (FAILED(d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
            D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr, &dev)) || !dev) {
        Check(false, "A0_D3D9ExInit", "CreateDeviceEx failed");
        d3d->Release(); DestroyWindow(hwnd);
        return;
    }

    IDirect3DTexture9 *rtTex = nullptr;
    IDirect3DSurface9 *rtSurf = nullptr;
    dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rtTex, nullptr);
    if (rtTex) rtTex->GetSurfaceLevel(0, &rtSurf);
    dev->SetRenderTarget(0, rtSurf);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);

    // Fullscreen quad helper (pos.xy, uv.xy)
    struct QVert { float x, y, z, u, v; };
    const QVert quad[4] = {
        { -1,  1, 0.5f, 0, 0 },
        {  1,  1, 0.5f, 1, 0 },
        { -1, -1, 0.5f, 0, 1 },
        {  1, -1, 0.5f, 1, 1 },
    };

    const char *quadVsSrc =
        "struct VSIn { float3 p : POSITION; float2 uv : TEXCOORD0; };\n"
        "struct VSOut { float4 p : POSITION; float2 uv : TEXCOORD0; };\n"
        "VSOut main(VSIn i) { VSOut o; o.p = float4(i.p, 1.0); o.uv = i.uv; return o; }\n";
    ID3DBlob *qvsB = CompileHlsl(quadVsSrc, "main", "vs_3_0");
    IDirect3DVertexShader9 *qvs = nullptr;
    dev->CreateVertexShader((const DWORD *)qvsB->GetBufferPointer(), &qvs);
    qvsB->Release();

    // A1: CubeMap 6-face texCUBE
    {
        IDirect3DCubeTexture9 *cubeSys = nullptr, *cubeGpu = nullptr;
        HRESULT hr1 = dev->CreateCubeTexture(8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &cubeSys, nullptr);
        HRESULT hr2 = dev->CreateCubeTexture(8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &cubeGpu, nullptr);
        const uint32_t faceCol[6] = {
            0xFFFF0000u, // +X red (BGRA: 0,0,255,255)
            0xFF00FF00u, // -X green
            0xFF0000FFu, // +Y blue
            0xFFFFFF00u, // -Y yellow
            0xFF00FFFFu, // +Z cyan
            0xFFFF00FFu, // -Z magenta
        };
        bool ok = SUCCEEDED(hr1) && SUCCEEDED(hr2) && cubeSys && cubeGpu;
        if (ok) {
            for (int f = 0; f < 6; ++f) {
                D3DLOCKED_RECT lr = {};
                if (SUCCEEDED(cubeSys->LockRect((D3DCUBEMAP_FACES)f, 0, &lr, nullptr, 0))) {
                    for (int y = 0; y < 8; ++y) {
                        uint32_t *row = (uint32_t *)((uint8_t *)lr.pBits + y * lr.Pitch);
                        for (int x = 0; x < 8; ++x) row[x] = faceCol[f];
                    }
                    cubeSys->UnlockRect((D3DCUBEMAP_FACES)f, 0);
                }
            }
            dev->UpdateTexture(cubeSys, cubeGpu);

            const char *psSrc =
                "samplerCUBE s0 : register(s0);\n"
                "float4 dir : register(c0);\n"
                "float4 main(float2 uv : TEXCOORD0) : COLOR { return texCUBE(s0, dir.xyz); }\n";
            ID3DBlob *psB = CompileHlsl(psSrc, "main", "ps_3_0");
            IDirect3DPixelShader9 *ps = nullptr;
            dev->CreatePixelShader((const DWORD *)psB->GetBufferPointer(), &ps);
            psB->Release();

            const float dirs[6][4] = {
                {  1, 0, 0, 0 }, { -1, 0, 0, 0 },
                {  0, 1, 0, 0 }, {  0,-1, 0, 0 },
                {  0, 0, 1, 0 }, {  0, 0,-1, 0 },
            };
            int matched = 0;
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
            dev->SetVertexShader(qvs);
            dev->SetPixelShader(ps);
            dev->SetTexture(0, cubeGpu);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            for (int f = 0; f < 6; ++f) {
                dev->SetPixelShaderConstantF(0, dirs[f], 1);
                dev->BeginScene();
                dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
                dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(QVert));
                dev->EndScene();
                uint8_t bgra[4] = {};
                if (ReadD3D9RtPixel(dev, rtSurf, 32, 32, bgra)) {
                    uint32_t got = (bgra[3] << 24) | (bgra[2] << 16) | (bgra[1] << 8) | bgra[0];
                    if (got == faceCol[f]) matched++;
                }
            }
            ok = (matched == 6);
            char det[96]; snprintf(det, sizeof(det), "faces_matched=%d/6", matched);
            Check(ok, "A1_D3D9_CubeMap_6Faces", det);
            dev->SetTexture(0, nullptr);
            if (ps) ps->Release();
        } else {
            Check(false, "A1_D3D9_CubeMap_6Faces", "CreateCubeTexture failed");
        }
        if (cubeSys) cubeSys->Release();
        if (cubeGpu) cubeGpu->Release();
    }

    // A2: VolumeTexture 3D (4x4x4) tex3D
    {
        IDirect3DVolumeTexture9 *volSys = nullptr, *volGpu = nullptr;
        HRESULT hr1 = dev->CreateVolumeTexture(4, 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &volSys, nullptr);
        HRESULT hr2 = dev->CreateVolumeTexture(4, 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &volGpu, nullptr);
        const uint32_t sliceCol[4] = { 0xFFFF2020u, 0xFF20FF20u, 0xFF2020FFu, 0xFFFFC020u };
        bool ok = SUCCEEDED(hr1) && SUCCEEDED(hr2) && volSys && volGpu;
        if (ok) {
            D3DLOCKED_BOX lb = {};
            if (SUCCEEDED(volSys->LockBox(0, &lb, nullptr, 0))) {
                for (int z = 0; z < 4; ++z) {
                    for (int y = 0; y < 4; ++y) {
                        uint32_t *row = (uint32_t *)((uint8_t *)lb.pBits + z * lb.SlicePitch + y * lb.RowPitch);
                        for (int x = 0; x < 4; ++x) row[x] = sliceCol[z];
                    }
                }
                volSys->UnlockBox(0);
            }
            dev->UpdateTexture(volSys, volGpu);

            const char *psSrc =
                "sampler3D s0 : register(s0);\n"
                "float4 zc : register(c0);\n"
                "float4 main(float2 uv : TEXCOORD0) : COLOR { return tex3D(s0, float3(0.5, 0.5, zc.x)); }\n";
            ID3DBlob *psB = CompileHlsl(psSrc, "main", "ps_3_0");
            IDirect3DPixelShader9 *ps = nullptr;
            dev->CreatePixelShader((const DWORD *)psB->GetBufferPointer(), &ps);
            psB->Release();

            int matched = 0;
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
            dev->SetVertexShader(qvs);
            dev->SetPixelShader(ps);
            dev->SetTexture(0, volGpu);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
            for (int z = 0; z < 4; ++z) {
                float c0[4] = { (z + 0.5f) / 4.0f, 0, 0, 0 };
                dev->SetPixelShaderConstantF(0, c0, 1);
                dev->BeginScene();
                dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
                dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(QVert));
                dev->EndScene();
                uint8_t bgra[4] = {};
                if (ReadD3D9RtPixel(dev, rtSurf, 32, 32, bgra)) {
                    uint32_t got = (bgra[3] << 24) | (bgra[2] << 16) | (bgra[1] << 8) | bgra[0];
                    if (got == sliceCol[z]) matched++;
                }
            }
            char det[96]; snprintf(det, sizeof(det), "slices_matched=%d/4", matched);
            Check(matched == 4, "A2_D3D9_VolumeTexture_3D", det);
            dev->SetTexture(0, nullptr);
            if (ps) ps->Release();
        } else {
            Check(false, "A2_D3D9_VolumeTexture_3D", "CreateVolumeTexture failed");
        }
        if (volSys) volSys->Release();
        if (volGpu) volGpu->Release();
    }

    // A3: Hardware Instancing (SetStreamSourceFreq)
    {
        struct VPos { float x, y; };
        struct VInst { float ox, oy, r, g, b; };
        const VPos vpos[4] = { { -0.45f, -0.45f }, { 0.45f, -0.45f }, { -0.45f, 0.45f }, { 0.45f, 0.45f } };
        const uint16_t idxs[6] = { 0, 1, 2, 2, 1, 3 };
        const VInst insts[4] = {
            { -0.5f,  0.5f, 1, 0, 0 }, // top-left: red
            {  0.5f,  0.5f, 0, 1, 0 }, // top-right: green
            { -0.5f, -0.5f, 0, 0, 1 }, // bottom-left: blue
            {  0.5f, -0.5f, 1, 1, 0 }, // bottom-right: yellow
        };
        IDirect3DVertexBuffer9 *vb0 = nullptr, *vb1 = nullptr;
        IDirect3DIndexBuffer9 *ib = nullptr;
        dev->CreateVertexBuffer(sizeof(vpos), 0, 0, D3DPOOL_DEFAULT, &vb0, nullptr);
        dev->CreateVertexBuffer(sizeof(insts), 0, 0, D3DPOOL_DEFAULT, &vb1, nullptr);
        dev->CreateIndexBuffer(sizeof(idxs), 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr);
        void *p = nullptr;
        vb0->Lock(0, 0, &p, 0); memcpy(p, vpos, sizeof(vpos)); vb0->Unlock();
        vb1->Lock(0, 0, &p, 0); memcpy(p, insts, sizeof(insts)); vb1->Unlock();
        ib->Lock(0, 0, &p, 0); memcpy(p, idxs, sizeof(idxs)); ib->Unlock();

        const D3DVERTEXELEMENT9 elems[] = {
            { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 1, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            { 1, 8, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
            D3DDECL_END()
        };
        IDirect3DVertexDeclaration9 *decl = nullptr;
        dev->CreateVertexDeclaration(elems, &decl);

        const char *vsSrc =
            "struct VSIn { float2 p : POSITION; float2 off : TEXCOORD0; float3 col : COLOR0; };\n"
            "struct VSOut { float4 p : POSITION; float4 col : COLOR0; };\n"
            "VSOut main(VSIn i) { VSOut o; o.p = float4(i.p + i.off, 0.5, 1.0); o.col = float4(i.col, 1.0); return o; }\n";
        const char *psSrc = "float4 main(float4 col : COLOR0) : COLOR { return col; }\n";
        ID3DBlob *vsB = CompileHlsl(vsSrc, "main", "vs_3_0");
        ID3DBlob *psB = CompileHlsl(psSrc, "main", "ps_3_0");
        IDirect3DVertexShader9 *vs = nullptr;
        IDirect3DPixelShader9 *ps = nullptr;
        dev->CreateVertexShader((const DWORD *)vsB->GetBufferPointer(), &vs);
        dev->CreatePixelShader((const DWORD *)psB->GetBufferPointer(), &ps);
        vsB->Release(); psB->Release();

        dev->SetVertexDeclaration(decl);
        dev->SetVertexShader(vs);
        dev->SetPixelShader(ps);
        dev->SetStreamSource(0, vb0, 0, sizeof(VPos));
        dev->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | 4u);
        dev->SetStreamSource(1, vb1, 0, sizeof(VInst));
        dev->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
        dev->SetIndices(ib);

        dev->BeginScene();
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
        dev->EndScene();

        dev->SetStreamSourceFreq(0, 1);
        dev->SetStreamSourceFreq(1, 1);
        uint8_t tl[4]={}, tr[4]={}, bl[4]={}, br[4]={};
        ReadD3D9RtPixel(dev, rtSurf, 16, 16, tl);
        ReadD3D9RtPixel(dev, rtSurf, 48, 16, tr);
        ReadD3D9RtPixel(dev, rtSurf, 16, 48, bl);
        ReadD3D9RtPixel(dev, rtSurf, 48, 48, br);
        // BGRA format
        bool ok = (tl[2]==255 && tl[1]==0 && tl[0]==0) &&
                  (tr[2]==0 && tr[1]==255 && tr[0]==0) &&
                  (bl[2]==0 && bl[1]==0 && bl[0]==255) &&
                  (br[2]==255 && br[1]==255 && br[0]==0);
        char det[128];
        snprintf(det, sizeof(det), "TL=(%u,%u,%u) TR=(%u,%u,%u) BL=(%u,%u,%u) BR=(%u,%u,%u)",
                 tl[2],tl[1],tl[0], tr[2],tr[1],tr[0], bl[2],bl[1],bl[0], br[2],br[1],br[0]);
        Check(ok, "A3_D3D9_HardwareInstancing", det);

        if (vs) vs->Release(); if (ps) ps->Release();
        if (decl) decl->Release(); if (ib) ib->Release();
        if (vb0) vb0->Release(); if (vb1) vb1->Release();
    }

    // A4: INTZ Depth Texture (render depth -> unbind DSV -> sample as texture)
    {
        const D3DFORMAT FMT_INTZ = (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z');
        HRESULT hrFmt = d3d->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                               D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, FMT_INTZ);
        IDirect3DTexture9 *intzTex = nullptr;
        IDirect3DSurface9 *intzSurf = nullptr;
        HRESULT hrTex = SUCCEEDED(hrFmt)
            ? dev->CreateTexture(64, 64, 1, D3DUSAGE_DEPTHSTENCIL, FMT_INTZ, D3DPOOL_DEFAULT, &intzTex, nullptr)
            : hrFmt;
        bool ok = false;
        uint8_t leftPx[4] = {}, rightPx[4] = {};
        if (SUCCEEDED(hrTex) && intzTex && SUCCEEDED(intzTex->GetSurfaceLevel(0, &intzSurf)) && intzSurf) {
            const char *psSolid = "float4 main() : COLOR { return float4(1,1,1,1); }\n";
            const char *psDepth =
                "sampler2D s0 : register(s0);\n"
                "float4 main(float2 uv : TEXCOORD0) : COLOR {\n"
                "  float d = tex2D(s0, uv).r;\n"
                "  return float4(d, d, d, 1.0);\n"
                "}\n";
            ID3DBlob *b1 = CompileHlsl(psSolid, "main", "ps_3_0");
            ID3DBlob *b2 = CompileHlsl(psDepth, "main", "ps_3_0");
            IDirect3DPixelShader9 *ps1 = nullptr, *ps2 = nullptr;
            dev->CreatePixelShader((const DWORD *)b1->GetBufferPointer(), &ps1);
            dev->CreatePixelShader((const DWORD *)b2->GetBufferPointer(), &ps2);
            b1->Release(); b2->Release();

            // Pass 1: write z=0.25 on left half, z=0.75 on right half into INTZ
            const QVert leftQ[4]  = { {-1,1,0.25f,0,0}, {0,1,0.25f,1,0}, {-1,-1,0.25f,0,1}, {0,-1,0.25f,1,1} };
            const QVert rightQ[4] = { { 0,1,0.75f,0,0}, {1,1,0.75f,1,0}, { 0,-1,0.75f,0,1}, {1,-1,0.75f,1,1} };
            dev->SetDepthStencilSurface(intzSurf);
            dev->SetRenderState(D3DRS_ZENABLE, TRUE);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
            dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
            dev->SetVertexShader(qvs);
            dev->SetPixelShader(ps1);
            dev->BeginScene();
            dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, leftQ, sizeof(QVert));
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, rightQ, sizeof(QVert));
            dev->EndScene();

            // Pass 2: unbind INTZ from DSV, sample it as SRV!
            dev->SetDepthStencilSurface(nullptr);
            dev->SetRenderState(D3DRS_ZENABLE, FALSE);
            dev->SetPixelShader(ps2);
            dev->SetTexture(0, intzTex);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            dev->BeginScene();
            dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(QVert));
            dev->EndScene();
            dev->SetTexture(0, nullptr);

            ReadD3D9RtPixel(dev, rtSurf, 16, 32, leftPx);
            ReadD3D9RtPixel(dev, rtSurf, 48, 32, rightPx);
            ok = (abs((int)leftPx[2] - 64) <= 4) && (abs((int)rightPx[2] - 191) <= 4);
            if (ps1) ps1->Release(); if (ps2) ps2->Release();
            intzSurf->Release();
        }
        char det[128];
        snprintf(det, sizeof(det), "fmt_hr=0x%X tex_hr=0x%X left=%u(exp~64) right=%u(exp~191)",
                 (unsigned)hrFmt, (unsigned)hrTex, leftPx[2], rightPx[2]);
        Check(ok, "A4_D3D9_INTZ_DepthTexture", det);
        if (intzTex) intzTex->Release();
    }

    // A5: D3D9Ex <-> D3D11 SharedHandle Interop (WPF D3DImage path, both directions)
    {
        ID3D11Device *d11 = nullptr;
        ID3D11DeviceContext *d11ctx = nullptr;
        D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_10_1;
        HRESULT hr11 = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                         fls, 2, D3D11_SDK_VERSION, &d11, &fl, &d11ctx);
        bool ok9to11 = false, ok11to9 = false;
        uint8_t px9to11[4] = {}, px11to9[4] = {};

        if (SUCCEEDED(hr11) && d11 && d11ctx) {
            // Direction 1: D3D9Ex shared RT -> D3D11 OpenSharedResource
            HANDLE sh9 = nullptr;
            IDirect3DTexture9 *tex9 = nullptr;
            if (SUCCEEDED(dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                             D3DPOOL_DEFAULT, &tex9, &sh9)) && tex9 && sh9) {
                IDirect3DSurface9 *s9 = nullptr;
                tex9->GetSurfaceLevel(0, &s9);
                dev->SetRenderTarget(0, s9);
                dev->BeginScene();
                dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 255, 128, 32), 1.0f, 0);
                dev->EndScene();
                // Wait via D3DQUERYTYPE_EVENT (tests real GPU fence!)
                IDirect3DQuery9 *evq = nullptr;
                if (SUCCEEDED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &evq)) && evq) {
                    evq->Issue(D3DISSUE_END);
                    BOOL done = FALSE;
                    for (int k = 0; k < 2000 && evq->GetData(&done, sizeof(done), D3DGETDATA_FLUSH) == S_FALSE; ++k)
                        Sleep(1);
                    evq->Release();
                }
                ID3D11Texture2D *opened11 = nullptr;
                if (SUCCEEDED(d11->OpenSharedResource(sh9, IID_PPV_ARGS(&opened11))) && opened11) {
                    D3D11_TEXTURE2D_DESC sd = {};
                    opened11->GetDesc(&sd);
                    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.MiscFlags = 0;
                    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    ID3D11Texture2D *stg = nullptr;
                    if (SUCCEEDED(d11->CreateTexture2D(&sd, nullptr, &stg)) && stg) {
                        d11ctx->CopyResource(stg, opened11);
                        D3D11_MAPPED_SUBRESOURCE ms = {};
                        if (SUCCEEDED(d11ctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
                            memcpy(px9to11, (uint8_t *)ms.pData + 32 * ms.RowPitch + 32 * 4, 4);
                            d11ctx->Unmap(stg, 0);
                            // BGRA: (32, 128, 255, 255)
                            ok9to11 = (px9to11[2] == 255 && px9to11[1] == 128 && px9to11[0] == 32);
                        }
                        stg->Release();
                    }
                    opened11->Release();
                }
                dev->SetRenderTarget(0, rtSurf);
                if (s9) s9->Release();
                tex9->Release();
            }

            // Direction 2: D3D11 shared texture -> D3D9Ex CreateTexture(..., &sh11) (WPF D3DImage)
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            ID3D11Texture2D *tex11 = nullptr;
            if (SUCCEEDED(d11->CreateTexture2D(&td, nullptr, &tex11)) && tex11) {
                ID3D11RenderTargetView *rtv = nullptr;
                d11->CreateRenderTargetView(tex11, nullptr, &rtv);
                float clr[4] = { 32.0f/255.0f, 220.0f/255.0f, 240.0f/255.0f, 1.0f };
                d11ctx->ClearRenderTargetView(rtv, clr);
                d11ctx->Flush();
                if (rtv) rtv->Release();

                IDXGIResource *dxgiRes = nullptr;
                HANDLE sh11 = nullptr;
                if (SUCCEEDED(tex11->QueryInterface(IID_PPV_ARGS(&dxgiRes))) && dxgiRes) {
                    dxgiRes->GetSharedHandle(&sh11);
                    dxgiRes->Release();
                }
                if (sh11) {
                    IDirect3DTexture9 *opened9 = nullptr;
                    if (SUCCEEDED(dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                                     D3DPOOL_DEFAULT, &opened9, &sh11)) && opened9) {
                        IDirect3DSurface9 *s9 = nullptr;
                        opened9->GetSurfaceLevel(0, &s9);
                        if (s9 && ReadD3D9RtPixel(dev, s9, 32, 32, px11to9)) {
                            ok11to9 = (abs((int)px11to9[2] - 32) <= 2 && abs((int)px11to9[1] - 220) <= 2 && abs((int)px11to9[0] - 240) <= 2);
                        }
                        if (s9) s9->Release();
                        opened9->Release();
                    }
                }
                tex11->Release();
            }
            d11ctx->Release(); d11->Release();
        }
        char det[160];
        snprintf(det, sizeof(det), "9->11=(%u,%u,%u) ok=%d | 11->9=(%u,%u,%u) ok=%d",
                 px9to11[2],px9to11[1],px9to11[0], ok9to11?1:0,
                 px11to9[2],px11to9[1],px11to9[0], ok11to9?1:0);
        Check(ok9to11 && ok11to9, "A5_D3D9Ex_D3D11_SharedHandle_WPF", det);
    }

    if (qvs) qvs->Release();
    if (rtSurf) rtSurf->Release();
    if (rtTex) rtTex->Release();
    dev->Release();
    d3d->Release();
    DestroyWindow(hwnd);
}

// ============================================================================
// SECTION B: Vulkan 1.3/1.4 Modern Extensions & Win32 WSI Mailbox
// ============================================================================

static void RunSectionB_Vulkan() {
    printf("\n--- Section B: Vulkan 1.3/1.4 Extensions & WSI Mailbox ---\n");
    HMODULE vkMod = LoadLibraryW(L"vulkan-1.dll");
    if (!vkMod) {
        // Fallback: load DriverStore ICD directly if Vulkan loader isn't installed in System32
        vkMod = LoadLibraryW(L"vulkan_powervr_mesa.dll");
    }
    if (!vkMod) {
        Check(false, "B0_VulkanLoad", "Neither vulkan-1.dll nor vulkan_powervr_mesa.dll loaded");
        return;
    }
    auto pGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(vkMod, "vkGetInstanceProcAddr");
    if (!pGetInstanceProcAddr) pGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(vkMod, "vk_icdGetInstanceProcAddr");
    auto pCreateInstance = (PFN_vkCreateInstance)pGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!pCreateInstance) {
        Check(false, "B0_VulkanLoad", "vkCreateInstance missing");
        FreeLibrary(vkMod);
        return;
    }

    const char *instExts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    VkApplicationInfo appInfo = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    appInfo.pApplicationName = "g1-eco-ext-test";
    appInfo.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;

    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = pCreateInstance(&ici, nullptr, &inst);
    if (vr != VK_SUCCESS) {
        char det[64]; snprintf(det, sizeof(det), "vkCreateInstance vr=%d", vr);
        Check(false, "B0_VulkanLoad", det);
        FreeLibrary(vkMod);
        return;
    }

    #define VK_IFN(fn) auto p_##fn = (PFN_##fn)pGetInstanceProcAddr(inst, #fn)
    VK_IFN(vkDestroyInstance);
    VK_IFN(vkEnumeratePhysicalDevices);
    VK_IFN(vkGetPhysicalDeviceProperties);
    VK_IFN(vkGetPhysicalDeviceFeatures2);
    VK_IFN(vkEnumerateDeviceExtensionProperties);
    VK_IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    VK_IFN(vkGetPhysicalDeviceMemoryProperties);
    VK_IFN(vkCreateDevice);
    VK_IFN(vkGetDeviceProcAddr);
    VK_IFN(vkCreateWin32SurfaceKHR);
    VK_IFN(vkDestroySurfaceKHR);
    VK_IFN(vkGetPhysicalDeviceSurfaceSupportKHR);
    VK_IFN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    VK_IFN(vkGetPhysicalDeviceSurfaceFormatsKHR);
    VK_IFN(vkGetPhysicalDeviceSurfacePresentModesKHR);

    uint32_t pdCount = 0;
    p_vkEnumeratePhysicalDevices(inst, &pdCount, nullptr);
    std::vector<VkPhysicalDevice> pds(pdCount);
    if (pdCount) p_vkEnumeratePhysicalDevices(inst, &pdCount, pds.data());
    if (pds.empty()) {
        Check(false, "B1_VkExtensions", "no physical devices");
        p_vkDestroyInstance(inst, nullptr);
        FreeLibrary(vkMod);
        return;
    }
    VkPhysicalDevice pd = pds[0];
    VkPhysicalDeviceProperties props = {};
    p_vkGetPhysicalDeviceProperties(pd, &props);

    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    f12.pNext = &f13;
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    f2.pNext = &f12;
    p_vkGetPhysicalDeviceFeatures2(pd, &f2);

    uint32_t extCount = 0;
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    if (extCount) p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data());
    auto hasExt = [&](const char *name) {
        for (const auto &e : exts) if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    bool hasDyn = hasExt("VK_KHR_dynamic_rendering");
    bool hasTl  = hasExt("VK_KHR_timeline_semaphore");
    bool hasS2  = hasExt("VK_KHR_synchronization2");
    bool hasSw  = hasExt("VK_KHR_swapchain");
    {
        char det[256];
        snprintf(det, sizeof(det), "%s api=%u.%u.%u dynRend=%d(feat=%d) timeline=%d(feat=%d) sync2=%d(feat=%d) swapchain=%d",
                 props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
                 hasDyn?1:0, f13.dynamicRendering?1:0, hasTl?1:0, f12.timelineSemaphore?1:0, hasS2?1:0, f13.synchronization2?1:0, hasSw?1:0);
        Check(VK_VERSION_MAJOR(props.apiVersion) >= 1 && VK_VERSION_MINOR(props.apiVersion) >= 3 &&
              f13.dynamicRendering && f12.timelineSemaphore && f13.synchronization2 && hasSw,
              "B1_Vk13_ModernExtensions", det);
    }

    uint32_t qfCount = 0;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());
    uint32_t gfxQ = 0;
    for (uint32_t i = 0; i < qfCount; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { gfxQ = i; break; }
    }

    float qPrio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = gfxQ;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qPrio;

    VkPhysicalDeviceVulkan13Features en13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    en13.dynamicRendering = VK_TRUE;
    en13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features en12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    en12.timelineSemaphore = VK_TRUE;
    en12.pNext = &en13;

    const char *devExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &en12;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = devExts;

    VkDevice dev = VK_NULL_HANDLE;
    if (p_vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS || !dev) {
        Check(false, "B2_VkTimelineSemaphore", "vkCreateDevice failed");
        p_vkDestroyInstance(inst, nullptr);
        FreeLibrary(vkMod);
        return;
    }

    #define VK_DFN(fn) auto p_##fn = (PFN_##fn)p_vkGetDeviceProcAddr(dev, #fn)
    VK_DFN(vkDestroyDevice);
    VK_DFN(vkGetDeviceQueue);
    VK_DFN(vkDeviceWaitIdle);
    VK_DFN(vkCreateSemaphore);
    VK_DFN(vkDestroySemaphore);
    VK_DFN(vkSignalSemaphore);
    VK_DFN(vkWaitSemaphores);
    VK_DFN(vkGetSemaphoreCounterValue);
    VK_DFN(vkCreateCommandPool);
    VK_DFN(vkDestroyCommandPool);
    VK_DFN(vkAllocateCommandBuffers);
    VK_DFN(vkBeginCommandBuffer);
    VK_DFN(vkEndCommandBuffer);
    VK_DFN(vkQueueSubmit2);
    VK_DFN(vkCmdPipelineBarrier2);
    VK_DFN(vkCmdBeginRendering);
    VK_DFN(vkCmdEndRendering);
    VK_DFN(vkCreateImage);
    VK_DFN(vkDestroyImage);
    VK_DFN(vkGetImageMemoryRequirements);
    VK_DFN(vkCreateImageView);
    VK_DFN(vkDestroyImageView);
    VK_DFN(vkCreateBuffer);
    VK_DFN(vkDestroyBuffer);
    VK_DFN(vkGetBufferMemoryRequirements);
    VK_DFN(vkAllocateMemory);
    VK_DFN(vkFreeMemory);
    VK_DFN(vkBindImageMemory);
    VK_DFN(vkBindBufferMemory);
    VK_DFN(vkMapMemory);
    VK_DFN(vkUnmapMemory);
    VK_DFN(vkCmdCopyImageToBuffer);
    VK_DFN(vkCreateSwapchainKHR);
    VK_DFN(vkDestroySwapchainKHR);
    VK_DFN(vkGetSwapchainImagesKHR);
    VK_DFN(vkAcquireNextImageKHR);
    VK_DFN(vkQueuePresentKHR);
    VK_DFN(vkCreateFence);
    VK_DFN(vkDestroyFence);
    VK_DFN(vkWaitForFences);
    VK_DFN(vkResetFences);

    VkQueue queue = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(dev, gfxQ, 0, &queue);

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = gfxQ;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    p_vkCreateCommandPool(dev, &cpci, nullptr, &pool);

    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    p_vkAllocateCommandBuffers(dev, &cbai, &cb);

    // B2: Timeline Semaphore + vkQueueSubmit2
    {
        VkSemaphoreTypeCreateInfo stci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
        stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        stci.initialValue = 0;
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        sci.pNext = &stci;
        VkSemaphore tlSem = VK_NULL_HANDLE;
        bool ok = false;
        uint64_t val = 0;
        if (p_vkCreateSemaphore(dev, &sci, nullptr, &tlSem) == VK_SUCCESS && tlSem) {
            VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            p_vkBeginCommandBuffer(cb, &cbi);
            p_vkEndCommandBuffer(cb);

            VkSemaphoreSubmitInfo waitInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
            waitInfo.semaphore = tlSem;
            waitInfo.value = 1;
            waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkSemaphoreSubmitInfo sigInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
            sigInfo.semaphore = tlSem;
            sigInfo.value = 2;
            sigInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkCommandBufferSubmitInfo cbInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
            cbInfo.commandBuffer = cb;

            VkSubmitInfo2 si2 = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
            si2.waitSemaphoreInfoCount = 1; si2.pWaitSemaphoreInfos = &waitInfo;
            si2.commandBufferInfoCount = 1; si2.pCommandBufferInfos = &cbInfo;
            si2.signalSemaphoreInfoCount = 1; si2.pSignalSemaphoreInfos = &sigInfo;

            VkResult rSub = p_vkQueueSubmit2(queue, 1, &si2, VK_NULL_HANDLE);
            VkSemaphoreSignalInfo hSig = { VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO };
            hSig.semaphore = tlSem; hSig.value = 1;
            VkResult rHost = p_vkSignalSemaphore(dev, &hSig);

            uint64_t waitVal = 2;
            VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
            wi.semaphoreCount = 1; wi.pSemaphores = &tlSem; wi.pValues = &waitVal;
            VkResult rWait = p_vkWaitSemaphores(dev, &wi, 5000000000ULL);
            p_vkGetSemaphoreCounterValue(dev, tlSem, &val);
            ok = (rSub == VK_SUCCESS && rHost == VK_SUCCESS && rWait == VK_SUCCESS && val == 2);
            p_vkDestroySemaphore(dev, tlSem, nullptr);
        }
        char det[96]; snprintf(det, sizeof(det), "timeline_val=%llu (exp 2)", (unsigned long long)val);
        Check(ok, "B2_VkTimelineSemaphore_QueueSubmit2", det);
    }

    // B3: Dynamic Rendering (vkCmdBeginRendering/EndRendering) + Synchronization2 (vkCmdPipelineBarrier2)
    {
        VkPhysicalDeviceMemoryProperties mp = {};
        p_vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        auto findMem = [&](uint32_t bits, VkMemoryPropertyFlags flags) -> uint32_t {
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
                if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) return i;
            return 0;
        };

        VkImageCreateInfo iciImg = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        iciImg.imageType = VK_IMAGE_TYPE_2D;
        iciImg.format = VK_FORMAT_R8G8B8A8_UNORM;
        iciImg.extent = { 64, 64, 1 };
        iciImg.mipLevels = 1; iciImg.arrayLayers = 1;
        iciImg.samples = VK_SAMPLE_COUNT_1_BIT;
        iciImg.tiling = VK_IMAGE_TILING_OPTIMAL;
        iciImg.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage img = VK_NULL_HANDLE;
        p_vkCreateImage(dev, &iciImg, nullptr, &img);
        VkMemoryRequirements mr = {};
        p_vkGetImageMemoryRequirements(dev, img, &mr);
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = findMem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory imgMem = VK_NULL_HANDLE;
        p_vkAllocateMemory(dev, &mai, nullptr, &imgMem);
        p_vkBindImageMemory(dev, img, imgMem, 0);

        VkImageViewCreateInfo ivci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        ivci.image = img; ivci.viewType = VK_IMAGE_VIEW_TYPE_2D; ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView iv = VK_NULL_HANDLE;
        p_vkCreateImageView(dev, &ivci, nullptr, &iv);

        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bci.size = 64 * 64 * 4; bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer buf = VK_NULL_HANDLE;
        p_vkCreateBuffer(dev, &bci, nullptr, &buf);
        VkMemoryRequirements bmr = {};
        p_vkGetBufferMemoryRequirements(dev, buf, &bmr);
        mai.allocationSize = bmr.size;
        mai.memoryTypeIndex = findMem(bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkDeviceMemory bufMem = VK_NULL_HANDLE;
        p_vkAllocateMemory(dev, &mai, nullptr, &bufMem);
        p_vkBindBufferMemory(dev, buf, bufMem, 0);

        VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        p_vkBeginCommandBuffer(cb, &cbi);

        VkImageMemoryBarrier2 bToColor = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        bToColor.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        bToColor.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        bToColor.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        bToColor.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bToColor.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        bToColor.image = img;
        bToColor.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkDependencyInfo dep1 = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep1.imageMemoryBarrierCount = 1; dep1.pImageMemoryBarriers = &bToColor;
        p_vkCmdPipelineBarrier2(cb, &dep1);

        VkRenderingAttachmentInfo att = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        att.imageView = iv;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.clearValue.color.float32[0] = 0.25f;
        att.clearValue.color.float32[1] = 0.75f;
        att.clearValue.color.float32[2] = 0.50f;
        att.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea = { {0, 0}, {64, 64} };
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;
        p_vkCmdBeginRendering(cb, &ri);
        p_vkCmdEndRendering(cb);

        VkImageMemoryBarrier2 bToSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        bToSrc.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        bToSrc.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        bToSrc.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        bToSrc.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        bToSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        bToSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bToSrc.image = img;
        bToSrc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkDependencyInfo dep2 = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep2.imageMemoryBarrierCount = 1; dep2.pImageMemoryBarriers = &bToSrc;
        p_vkCmdPipelineBarrier2(cb, &dep2);

        VkBufferImageCopy bic = {};
        bic.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        bic.imageExtent = { 64, 64, 1 };
        p_vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &bic);
        p_vkEndCommandBuffer(cb);

        VkCommandBufferSubmitInfo cbInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
        cbInfo.commandBuffer = cb;
        VkSubmitInfo2 si2 = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
        si2.commandBufferInfoCount = 1; si2.pCommandBufferInfos = &cbInfo;
        p_vkQueueSubmit2(queue, 1, &si2, VK_NULL_HANDLE);
        p_vkDeviceWaitIdle(dev);

        uint8_t px[4] = {};
        void *mapped = nullptr;
        if (p_vkMapMemory(dev, bufMem, 0, 64 * 64 * 4, 0, &mapped) == VK_SUCCESS && mapped) {
            memcpy(px, (uint8_t *)mapped + (32 * 64 + 32) * 4, 4);
            p_vkUnmapMemory(dev, bufMem);
        }
        bool ok = (abs((int)px[0] - 64) <= 2 && abs((int)px[1] - 191) <= 2 && abs((int)px[2] - 128) <= 2 && px[3] == 255);
        char det[96]; snprintf(det, sizeof(det), "px=(%u,%u,%u,%u) exp~(64,191,128,255)", px[0], px[1], px[2], px[3]);
        Check(ok, "B3_VkDynamicRendering_Sync2", det);

        p_vkDestroyBuffer(dev, buf, nullptr); p_vkFreeMemory(dev, bufMem, nullptr);
        p_vkDestroyImageView(dev, iv, nullptr); p_vkDestroyImage(dev, img, nullptr); p_vkFreeMemory(dev, imgMem, nullptr);
    }

    // B4: Win32 WSI VK_PRESENT_MODE_MAILBOX_KHR
    {
        HWND hwnd = MakeTestWindow(L"SunxiEcoVkWsi", 160, 120);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        VkWin32SurfaceCreateInfoKHR wci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        wci.hinstance = GetModuleHandleW(nullptr);
        wci.hwnd = hwnd;
        VkSurfaceKHR surf = VK_NULL_HANDLE;
        bool hasMailbox = false, okPresent = false;
        int presented = 0;
        if (p_vkCreateWin32SurfaceKHR && p_vkCreateWin32SurfaceKHR(inst, &wci, nullptr, &surf) == VK_SUCCESS && surf) {
            uint32_t pmCount = 0;
            p_vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &pmCount, nullptr);
            std::vector<VkPresentModeKHR> pms(pmCount);
            if (pmCount) p_vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &pmCount, pms.data());
            for (auto m : pms) if (m == VK_PRESENT_MODE_MAILBOX_KHR) hasMailbox = true;

            VkSurfaceCapabilitiesKHR caps = {};
            p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
            uint32_t fmtCount = 0;
            p_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &fmtCount, nullptr);
            std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
            if (fmtCount) p_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &fmtCount, fmts.data());

            if (hasMailbox && !fmts.empty()) {
                VkSwapchainCreateInfoKHR swci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
                swci.surface = surf;
                swci.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
                if (caps.maxImageCount && swci.minImageCount > caps.maxImageCount) swci.minImageCount = caps.maxImageCount;
                swci.imageFormat = fmts[0].format;
                swci.imageColorSpace = fmts[0].colorSpace;
                swci.imageExtent = (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0)
                                   ? caps.currentExtent : VkExtent2D{ 128, 128 };
                swci.imageArrayLayers = 1;
                swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
                swci.preTransform = caps.currentTransform;
                swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
                swci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
                swci.clipped = VK_TRUE;

                VkSwapchainKHR sc = VK_NULL_HANDLE;
                if (p_vkCreateSwapchainKHR(dev, &swci, nullptr, &sc) == VK_SUCCESS && sc) {
                    uint32_t imgCnt = 0;
                    p_vkGetSwapchainImagesKHR(dev, sc, &imgCnt, nullptr);
                    std::vector<VkImage> scImgs(imgCnt);
                    p_vkGetSwapchainImagesKHR(dev, sc, &imgCnt, scImgs.data());
                    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
                    VkFence fence = VK_NULL_HANDLE;
                    p_vkCreateFence(dev, &fci, nullptr, &fence);
                    for (int f = 0; f < 5; ++f) {
                        uint32_t idx = 0;
                        p_vkResetFences(dev, 1, &fence);
                        if (p_vkAcquireNextImageKHR(dev, sc, 2000000000ULL, VK_NULL_HANDLE, fence, &idx) != VK_SUCCESS)
                            break;
                        p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);
                        VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
                        p_vkBeginCommandBuffer(cb, &cbi);
                        VkImageMemoryBarrier2 bar = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
                        bar.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
                        bar.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
                        bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                        bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                        bar.image = scImgs[idx];
                        bar.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
                        dep.imageMemoryBarrierCount = 1; dep.pImageMemoryBarriers = &bar;
                        p_vkCmdPipelineBarrier2(cb, &dep);
                        p_vkEndCommandBuffer(cb);
                        VkCommandBufferSubmitInfo cbs = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
                        cbs.commandBuffer = cb;
                        VkSubmitInfo2 si2 = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
                        si2.commandBufferInfoCount = 1; si2.pCommandBufferInfos = &cbs;
                        p_vkQueueSubmit2(queue, 1, &si2, VK_NULL_HANDLE);
                        p_vkDeviceWaitIdle(dev);
                        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
                        pi.swapchainCount = 1; pi.pSwapchains = &sc; pi.pImageIndices = &idx;
                        if (p_vkQueuePresentKHR(queue, &pi) == VK_SUCCESS) presented++;
                    }
                    p_vkDestroyFence(dev, fence, nullptr);
                    p_vkDestroySwapchainKHR(dev, sc, nullptr);
                    okPresent = (presented == 5);
                }
            }
            p_vkDestroySurfaceKHR(inst, surf, nullptr);
        }
        DestroyWindow(hwnd);
        char det[96]; snprintf(det, sizeof(det), "mailbox=%d presented=%d/5", hasMailbox?1:0, presented);
        Check(hasMailbox && okPresent, "B4_VkWsi_MailboxPresent", det);
    }

    p_vkDestroyCommandPool(dev, pool, nullptr);
    p_vkDestroyDevice(dev, nullptr);
    p_vkDestroyInstance(inst, nullptr);
    FreeLibrary(vkMod);
}

// ============================================================================
// SECTION C: OpenCL 3.0 2D/3D Images + cl_khr_d3d11_sharing + cl_khr_gl_sharing
// ============================================================================

static HMODULE LoadSunxiOpenClDll() {
    HMODULE m = LoadLibraryW(L"OpenCL.dll");
    if (m) return m;
    // Locate DriverStore sunxi_gpu_opencl.dll via registry HKLM\SOFTWARE\Khronos\OpenCL\Vendors
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenCL\\Vendors", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        wchar_t valName[MAX_PATH];
        DWORD idx = 0, nameLen = MAX_PATH;
        while (RegEnumValueW(hk, idx++, valName, &nameLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            if (wcsstr(valName, L"sunxi_gpu_opencl.dll")) {
                m = LoadLibraryW(valName);
                if (m) break;
            }
            nameLen = MAX_PATH;
        }
        RegCloseKey(hk);
    }
    return m;
}

static void RunSectionC_OpenCL() {
    printf("\n--- Section C: OpenCL 2D/3D Images & D3D11/GL Sharing ---\n");
    HMODULE clMod = LoadSunxiOpenClDll();
    if (!clMod) {
        Check(false, "C0_OpenClLoad", "Could not load OpenCL.dll / sunxi_gpu_opencl.dll");
        return;
    }
    #define CL_FN(name) auto p_##name = (decltype(&name))GetProcAddress(clMod, #name)
    CL_FN(clGetPlatformIDs);
    CL_FN(clGetDeviceIDs);
    CL_FN(clGetDeviceInfo);
    CL_FN(clCreateContext);
    CL_FN(clReleaseContext);
    CL_FN(clCreateCommandQueue);
    CL_FN(clReleaseCommandQueue);
    CL_FN(clCreateImage);
    CL_FN(clGetSupportedImageFormats);
    CL_FN(clGetImageInfo);
    CL_FN(clReleaseMemObject);
    CL_FN(clEnqueueReadImage);
    CL_FN(clEnqueueWriteImage);
    CL_FN(clCreateProgramWithSource);
    CL_FN(clBuildProgram);
    CL_FN(clGetProgramBuildInfo);
    CL_FN(clReleaseProgram);
    CL_FN(clCreateKernel);
    CL_FN(clSetKernelArg);
    CL_FN(clReleaseKernel);
    CL_FN(clEnqueueNDRangeKernel);
    CL_FN(clFinish);
    CL_FN(clGetExtensionFunctionAddressForPlatform);

    cl_platform_id plat = nullptr;
    cl_uint nPlat = 0;
    p_clGetPlatformIDs(1, &plat, &nPlat);
    cl_device_id dev = nullptr;
    cl_uint nDev = 0;
    if (plat) p_clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 1, &dev, &nDev);
    if (!dev) {
        Check(false, "C1_ClImageCaps", "No GPU OpenCL device");
        FreeLibrary(clMod);
        return;
    }

    // C1: Image caps & extension string
    cl_bool imgSup = CL_FALSE;
    size_t maxW = 0, max3dD = 0;
    char exts[512] = {};
    p_clGetDeviceInfo(dev, CL_DEVICE_IMAGE_SUPPORT, sizeof(imgSup), &imgSup, nullptr);
    p_clGetDeviceInfo(dev, CL_DEVICE_IMAGE2D_MAX_WIDTH, sizeof(maxW), &maxW, nullptr);
    p_clGetDeviceInfo(dev, CL_DEVICE_IMAGE3D_MAX_DEPTH, sizeof(max3dD), &max3dD, nullptr);
    p_clGetDeviceInfo(dev, CL_DEVICE_EXTENSIONS, sizeof(exts), exts, nullptr);
    bool has3dW = strstr(exts, "cl_khr_3d_image_writes") != nullptr;
    bool hasD11 = strstr(exts, "cl_khr_d3d11_sharing") != nullptr;
    bool hasGl  = strstr(exts, "cl_khr_gl_sharing") != nullptr;
    {
        char det[256];
        snprintf(det, sizeof(det), "imgSup=%d max2D=%zu max3D=%zu 3dW=%d d3d11=%d gl=%d",
                 imgSup, maxW, max3dD, has3dW?1:0, hasD11?1:0, hasGl?1:0);
        Check(imgSup == CL_TRUE && maxW >= 2048 && max3dD >= 512 && has3dW && hasD11 && hasGl, "C1_ClImageAndSharingCaps", det);
    }

    cl_int err = CL_SUCCESS;
    cl_context ctx = p_clCreateContext(nullptr, 1, &dev, nullptr, nullptr, &err);
    cl_command_queue q = p_clCreateCommandQueue(ctx, dev, 0, &err);

    // C2: OpenCL 2D Image GPU Kernel (RGBA8_UNORM channel swap + get_image_width)
    {
        const char *src =
            "__kernel void swap_rb(__read_only image2d_t src, __write_only image2d_t dst) {\n"
            "  int x = (int)get_global_id(0);\n"
            "  int y = (int)get_global_id(1);\n"
            "  if (x < get_image_width(src) && y < get_image_height(src)) {\n"
            "    float4 c = read_imagef(src, (int2)(x, y));\n"
            "    write_imagef(dst, (int2)(x, y), (float4)(c.z, c.y, c.x, c.w));\n"
            "  }\n"
            "}\n";
        cl_program prog = p_clCreateProgramWithSource(ctx, 1, &src, nullptr, &err);
        cl_int bErr = p_clBuildProgram(prog, 1, &dev, nullptr, nullptr, nullptr);
        if (bErr != CL_SUCCESS) {
            char log[512] = {};
            p_clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, nullptr);
            fprintf(stderr, "CL 2D build log: %s\n", log);
        }
        cl_kernel kern = (bErr == CL_SUCCESS) ? p_clCreateKernel(prog, "swap_rb", &err) : nullptr;

        cl_image_format fmt = { CL_RGBA, CL_UNORM_INT8 };
        cl_image_desc desc = {};
        desc.image_type = CL_MEM_OBJECT_IMAGE2D;
        desc.image_width = 16; desc.image_height = 16;
        std::vector<uint8_t> inPx(16 * 16 * 4);
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                inPx[i + 0] = (uint8_t)(x * 16);
                inPx[i + 1] = (uint8_t)(y * 16);
                inPx[i + 2] = 200;
                inPx[i + 3] = 255;
            }
        cl_mem imgIn = p_clCreateImage(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &fmt, &desc, inPx.data(), &err);
        cl_mem imgOut = p_clCreateImage(ctx, CL_MEM_WRITE_ONLY, &fmt, &desc, nullptr, &err);

        std::vector<uint8_t> outPx(16 * 16 * 4, 0);
        int mismatches = 256;
        if (kern && imgIn && imgOut) {
            p_clSetKernelArg(kern, 0, sizeof(cl_mem), &imgIn);
            p_clSetKernelArg(kern, 1, sizeof(cl_mem), &imgOut);
            size_t gs[2] = { 16, 16 }, ls[2] = { 8, 8 };
            p_clEnqueueNDRangeKernel(q, kern, 2, nullptr, gs, ls, 0, nullptr, nullptr);
            p_clFinish(q);
            size_t orig[3] = { 0, 0, 0 }, reg[3] = { 16, 16, 1 };
            p_clEnqueueReadImage(q, imgOut, CL_TRUE, orig, reg, 0, 0, outPx.data(), 0, nullptr, nullptr);
            mismatches = 0;
            for (int i = 0; i < 16 * 16; ++i) {
                if (abs((int)outPx[i*4+0] - (int)inPx[i*4+2]) > 1 ||
                    abs((int)outPx[i*4+1] - (int)inPx[i*4+1]) > 1 ||
                    abs((int)outPx[i*4+2] - (int)inPx[i*4+0]) > 1 ||
                    abs((int)outPx[i*4+3] - (int)inPx[i*4+3]) > 1) mismatches++;
            }
        }
        char det[128];
        snprintf(det, sizeof(det), "build=%d mismatches=%d/256 px[3,5]=(%u,%u,%u,%u)",
                 bErr, mismatches, outPx[(5*16+3)*4+0], outPx[(5*16+3)*4+1], outPx[(5*16+3)*4+2], outPx[(5*16+3)*4+3]);
        Check(bErr == CL_SUCCESS && mismatches == 0, "C2_ClImage2D_GpuKernel", det);
        if (imgIn) p_clReleaseMemObject(imgIn);
        if (imgOut) p_clReleaseMemObject(imgOut);
        if (kern) p_clReleaseKernel(kern);
        if (prog) p_clReleaseProgram(prog);
    }

    // C3: OpenCL 3D Image GPU Kernel (8x8x4 RGBA32F scale + get_image_depth)
    {
        const char *src =
            "__kernel void scale3d(__read_only image3d_t src, __write_only image3d_t dst, float k) {\n"
            "  int x = (int)get_global_id(0);\n"
            "  int y = (int)get_global_id(1);\n"
            "  int z = (int)get_global_id(2);\n"
            "  if (z < get_image_depth(src)) {\n"
            "    float4 v = read_imagef(src, (int4)(x, y, z, 0));\n"
            "    write_imagef(dst, (int4)(x, y, z, 0), (float4)(v.x * k, v.y * k, v.z + 1.0f, v.w));\n"
            "  }\n"
            "}\n";
        cl_program prog = p_clCreateProgramWithSource(ctx, 1, &src, nullptr, &err);
        cl_int bErr = p_clBuildProgram(prog, 1, &dev, nullptr, nullptr, nullptr);
        if (bErr != CL_SUCCESS) {
            char log[512] = {};
            p_clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, nullptr);
            fprintf(stderr, "CL 3D build log: %s\n", log);
        }
        cl_kernel kern = (bErr == CL_SUCCESS) ? p_clCreateKernel(prog, "scale3d", &err) : nullptr;

        cl_image_format fmt = { CL_RGBA, CL_FLOAT };
        cl_image_desc desc = {};
        desc.image_type = CL_MEM_OBJECT_IMAGE3D;
        desc.image_width = 8; desc.image_height = 8; desc.image_depth = 4;
        std::vector<float> inVol(8 * 8 * 4 * 4);
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int i = ((z * 8 + y) * 8 + x) * 4;
                    inVol[i+0] = (float)(x + 1);
                    inVol[i+1] = (float)(y + 1);
                    inVol[i+2] = (float)(z * 10);
                    inVol[i+3] = 1.0f;
                }
        cl_mem imgIn = p_clCreateImage(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &fmt, &desc, inVol.data(), &err);
        cl_mem imgOut = p_clCreateImage(ctx, CL_MEM_WRITE_ONLY, &fmt, &desc, nullptr, &err);

        std::vector<float> outVol(8 * 8 * 4 * 4, 0.0f);
        int mismatches = 256;
        if (kern && imgIn && imgOut) {
            float k = 2.5f;
            p_clSetKernelArg(kern, 0, sizeof(cl_mem), &imgIn);
            p_clSetKernelArg(kern, 1, sizeof(cl_mem), &imgOut);
            p_clSetKernelArg(kern, 2, sizeof(float), &k);
            size_t gs[3] = { 8, 8, 4 }, ls[3] = { 4, 4, 2 };
            p_clEnqueueNDRangeKernel(q, kern, 3, nullptr, gs, ls, 0, nullptr, nullptr);
            p_clFinish(q);
            size_t orig[3] = { 0, 0, 0 }, reg[3] = { 8, 8, 4 };
            p_clEnqueueReadImage(q, imgOut, CL_TRUE, orig, reg, 0, 0, outVol.data(), 0, nullptr, nullptr);
            mismatches = 0;
            for (int i = 0; i < 8 * 8 * 4; ++i) {
                if (fabsf(outVol[i*4+0] - inVol[i*4+0] * 2.5f) > 0.01f ||
                    fabsf(outVol[i*4+1] - inVol[i*4+1] * 2.5f) > 0.01f ||
                    fabsf(outVol[i*4+2] - (inVol[i*4+2] + 1.0f)) > 0.01f ||
                    fabsf(outVol[i*4+3] - 1.0f) > 0.01f) mismatches++;
            }
        }
        char det[128];
        snprintf(det, sizeof(det), "build=%d mismatches=%d/256 v[2,3,3]=(%.1f,%.1f,%.1f,%.1f)",
                 bErr, mismatches, outVol[((3*8+3)*8+2)*4+0], outVol[((3*8+3)*8+2)*4+1], outVol[((3*8+3)*8+2)*4+2], outVol[((3*8+3)*8+2)*4+3]);
        Check(bErr == CL_SUCCESS && mismatches == 0, "C3_ClImage3D_GpuKernel", det);
        if (imgIn) p_clReleaseMemObject(imgIn);
        if (imgOut) p_clReleaseMemObject(imgOut);
        if (kern) p_clReleaseKernel(kern);
        if (prog) p_clReleaseProgram(prog);
    }

    // Shared invert kernel for D3D11 and GL interop tests
    const char *invSrc =
        "__kernel void invert_rgb(__read_only image2d_t src, __write_only image2d_t dst) {\n"
        "  int x = (int)get_global_id(0);\n"
        "  int y = (int)get_global_id(1);\n"
        "  float4 c = read_imagef(src, (int2)(x, y));\n"
        "  write_imagef(dst, (int2)(x, y), (float4)(1.0f - c.x, 1.0f - c.y, 1.0f - c.z, c.w));\n"
        "}\n";
    cl_program invProg = p_clCreateProgramWithSource(ctx, 1, &invSrc, nullptr, &err);
    p_clBuildProgram(invProg, 1, &dev, nullptr, nullptr, nullptr);
    cl_kernel invKern = p_clCreateKernel(invProg, "invert_rgb", &err);

    // C4: cl_khr_d3d11_sharing (ID3D11Texture2D <-> OpenCL 2D Image)
    {
        auto pGetDevD11 = (clGetDeviceIDsFromD3D11KHR_fn)p_clGetExtensionFunctionAddressForPlatform(plat, "clGetDeviceIDsFromD3D11KHR");
        auto pFromTex2D = (clCreateFromD3D11Texture2DKHR_fn)p_clGetExtensionFunctionAddressForPlatform(plat, "clCreateFromD3D11Texture2DKHR");
        auto pAcqD11 = (clEnqueueAcquireD3D11ObjectsKHR_fn)p_clGetExtensionFunctionAddressForPlatform(plat, "clEnqueueAcquireD3D11ObjectsKHR");
        auto pRelD11 = (clEnqueueReleaseD3D11ObjectsKHR_fn)p_clGetExtensionFunctionAddressForPlatform(plat, "clEnqueueReleaseD3D11ObjectsKHR");

        bool ok = false;
        uint8_t gotPx[4] = {};
        if (pGetDevD11 && pFromTex2D && pAcqD11 && pRelD11 && invKern) {
            ID3D11Device *d11 = nullptr;
            ID3D11DeviceContext *d11ctx = nullptr;
            D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_10_1;
            if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                    fls, 2, D3D11_SDK_VERSION, &d11, &fl, &d11ctx)) && d11) {
                cl_device_id interopDev = nullptr; cl_uint nd = 0;
                pGetDevD11(plat, CL_D3D11_DEVICE_KHR, d11, CL_PREFERRED_DEVICES_FOR_D3D11_KHR, 1, &interopDev, &nd);

                std::vector<uint8_t> initPx(16 * 16 * 4);
                for (int i = 0; i < 16 * 16; ++i) {
                    initPx[i*4+0] = 100; initPx[i*4+1] = 150; initPx[i*4+2] = 200; initPx[i*4+3] = 255;
                }
                D3D11_TEXTURE2D_DESC td = {};
                td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                D3D11_SUBRESOURCE_DATA srd = { initPx.data(), 16 * 4, 0 };
                ID3D11Texture2D *texSrc = nullptr, *texDst = nullptr, *texStg = nullptr;
                d11->CreateTexture2D(&td, &srd, &texSrc);
                d11->CreateTexture2D(&td, nullptr, &texDst);
                td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                d11->CreateTexture2D(&td, nullptr, &texStg);

                cl_mem clSrc = pFromTex2D(ctx, CL_MEM_READ_ONLY, texSrc, 0, &err);
                cl_mem clDst = pFromTex2D(ctx, CL_MEM_WRITE_ONLY, texDst, 0, &err);
                if (clSrc && clDst && nd == 1) {
                    cl_mem objs[2] = { clSrc, clDst };
                    pAcqD11(q, 2, objs, 0, nullptr, nullptr);
                    p_clSetKernelArg(invKern, 0, sizeof(cl_mem), &clSrc);
                    p_clSetKernelArg(invKern, 1, sizeof(cl_mem), &clDst);
                    size_t gs[2] = { 16, 16 }, ls[2] = { 8, 8 };
                    p_clEnqueueNDRangeKernel(q, invKern, 2, nullptr, gs, ls, 0, nullptr, nullptr);
                    pRelD11(q, 2, objs, 0, nullptr, nullptr);
                    p_clFinish(q);

                    d11ctx->CopyResource(texStg, texDst);
                    D3D11_MAPPED_SUBRESOURCE ms = {};
                    if (SUCCEEDED(d11ctx->Map(texStg, 0, D3D11_MAP_READ, 0, &ms))) {
                        memcpy(gotPx, (uint8_t *)ms.pData + 8 * ms.RowPitch + 8 * 4, 4);
                        d11ctx->Unmap(texStg, 0);
                        ok = (abs((int)gotPx[0] - 155) <= 1 && abs((int)gotPx[1] - 105) <= 1 &&
                              abs((int)gotPx[2] - 55) <= 1 && gotPx[3] == 255);
                    }
                }
                if (clSrc) p_clReleaseMemObject(clSrc);
                if (clDst) p_clReleaseMemObject(clDst);
                if (texSrc) texSrc->Release(); if (texDst) texDst->Release(); if (texStg) texStg->Release();
                d11ctx->Release(); d11->Release();
            }
        }
        char det[128];
        snprintf(det, sizeof(det), "px=(%u,%u,%u,%u) exp=(155,105,55,255)", gotPx[0], gotPx[1], gotPx[2], gotPx[3]);
        Check(ok, "C4_ClD3D11Sharing_Tex2D", det);
    }

    // C5: cl_khr_gl_sharing (OpenGL 4.0 GL_TEXTURE_2D <-> OpenCL 2D Image)
    {
        auto pGetGlInfo = (clGetGLContextInfoKHR_fn)p_clGetExtensionFunctionAddressForPlatform(plat, "clGetGLContextInfoKHR");
        auto pFromGlTex = (decltype(&clCreateFromGLTexture))p_clGetExtensionFunctionAddressForPlatform(plat, "clCreateFromGLTexture");
        auto pAcqGl = (decltype(&clEnqueueAcquireGLObjects))p_clGetExtensionFunctionAddressForPlatform(plat, "clEnqueueAcquireGLObjects");
        auto pRelGl = (decltype(&clEnqueueReleaseGLObjects))p_clGetExtensionFunctionAddressForPlatform(plat, "clEnqueueReleaseGLObjects");

        bool ok = false;
        uint8_t gotPx[4] = {};
        HWND hwnd = MakeTestWindow(L"SunxiEcoClGl", 64, 64);
        HDC hdc = GetDC(hwnd);
        PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
        int pf = ChoosePixelFormat(hdc, &pfd);
        if (pf && SetPixelFormat(hdc, pf, &pfd)) {
            HGLRC hrc = wglCreateContext(hdc);
            if (hrc && wglMakeCurrent(hdc, hrc) && pGetGlInfo && pFromGlTex && pAcqGl && pRelGl && invKern) {
                cl_device_id glDev = nullptr;
                pGetGlInfo(nullptr, CL_CURRENT_DEVICE_FOR_GL_CONTEXT_KHR, sizeof(glDev), &glDev, nullptr);

                std::vector<uint8_t> initPx(16 * 16 * 4);
                for (int i = 0; i < 16 * 16; ++i) {
                    initPx[i*4+0] = 40; initPx[i*4+1] = 80; initPx[i*4+2] = 120; initPx[i*4+3] = 255;
                }
                GLuint glSrc = 0, glDst = 0;
                glGenTextures(1, &glSrc);
                glBindTexture(GL_TEXTURE_2D, glSrc);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, initPx.data());
                glGenTextures(1, &glDst);
                glBindTexture(GL_TEXTURE_2D, glDst);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glBindTexture(GL_TEXTURE_2D, 0);

                cl_mem clSrc = pFromGlTex(ctx, CL_MEM_READ_ONLY, GL_TEXTURE_2D, 0, glSrc, &err);
                cl_mem clDst = pFromGlTex(ctx, CL_MEM_WRITE_ONLY, GL_TEXTURE_2D, 0, glDst, &err);
                if (clSrc && clDst && glDev) {
                    cl_mem objs[2] = { clSrc, clDst };
                    pAcqGl(q, 2, objs, 0, nullptr, nullptr);
                    p_clSetKernelArg(invKern, 0, sizeof(cl_mem), &clSrc);
                    p_clSetKernelArg(invKern, 1, sizeof(cl_mem), &clDst);
                    size_t gs[2] = { 16, 16 }, ls[2] = { 8, 8 };
                    p_clEnqueueNDRangeKernel(q, invKern, 2, nullptr, gs, ls, 0, nullptr, nullptr);
                    pRelGl(q, 2, objs, 0, nullptr, nullptr);
                    p_clFinish(q);

                    std::vector<uint8_t> outPx(16 * 16 * 4, 0);
                    glBindTexture(GL_TEXTURE_2D, glDst);
                    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, outPx.data());
                    glBindTexture(GL_TEXTURE_2D, 0);
                    memcpy(gotPx, outPx.data() + (8 * 16 + 8) * 4, 4);
                    ok = (abs((int)gotPx[0] - 215) <= 1 && abs((int)gotPx[1] - 175) <= 1 &&
                          abs((int)gotPx[2] - 135) <= 1 && gotPx[3] == 255);
                }
                if (clSrc) p_clReleaseMemObject(clSrc);
                if (clDst) p_clReleaseMemObject(clDst);
                glDeleteTextures(1, &glSrc);
                glDeleteTextures(1, &glDst);
                wglMakeCurrent(nullptr, nullptr);
            }
            if (hrc) wglDeleteContext(hrc);
        }
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        char det[128];
        snprintf(det, sizeof(det), "px=(%u,%u,%u,%u) exp=(215,175,135,255)", gotPx[0], gotPx[1], gotPx[2], gotPx[3]);
        Check(ok, "C5_ClGlSharing_Tex2D", det);
    }

    if (invKern) p_clReleaseKernel(invKern);
    if (invProg) p_clReleaseProgram(invProg);
    p_clReleaseCommandQueue(q);
    p_clReleaseContext(ctx);
    FreeLibrary(clMod);
}

int wmain() {
    printf("=== g1-eco-ext-test (#60 D3D9 / Vulkan / OpenCL Ecosystem Extensions) ===\n");
    RunSectionA_D3D9();
    RunSectionB_Vulkan();
    RunSectionC_OpenCL();
    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

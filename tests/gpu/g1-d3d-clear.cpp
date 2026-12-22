/* SPDX-License-Identifier: GPL-2.0-or-later */
// Headless D3D11 clear, optional triangle, and staging readback at feature level 10.0.
#include <windows.h>
#include <d3d11.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <d3dcompiler.h>
#ifdef G1_DIRECT_DRIVER_LAB
#include "mesa-lavapipe/direct-icd-lab.h"
#endif
static HRESULT drawTriangle(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11RenderTargetView *view)
{
    const char source[] =
        "float4 vs(float2 p: POSITION): SV_POSITION {return float4(p,0,1);}"
        "float4 ps(): SV_TARGET {return float4(0,1,0,1);}";
    ID3DBlob *vsCode = nullptr, *psCode = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    HRESULT hr = D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"vs","vs_4_0",0,0,&vsCode,nullptr);
    if (SUCCEEDED(hr)) hr = D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"ps","ps_4_0",0,0,&psCode,nullptr);
    if (SUCCEEDED(hr)) hr = dev->CreateVertexShader(vsCode->GetBufferPointer(),vsCode->GetBufferSize(),nullptr,&vs);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(psCode->GetBufferPointer(),psCode->GetBufferSize(),nullptr,&ps);
    ID3D11InputLayout *layout = nullptr;
    ID3D11Buffer *vertices = nullptr;
    const D3D11_INPUT_ELEMENT_DESC attribute = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,
        0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    if (SUCCEEDED(hr)) hr = dev->CreateInputLayout(&attribute, 1, vsCode->GetBufferPointer(),
                                                   vsCode->GetBufferSize(), &layout);
    const float positions[][2] = {{-1,1},{3,1},{-1,-3}};
    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = sizeof(positions);
    bufferDesc.Usage = D3D11_USAGE_IMMUTABLE;
    bufferDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = positions;
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&bufferDesc,&initial,&vertices);
    if (SUCCEEDED(hr)) {
        D3D11_VIEWPORT vp{0,0,16,16,0,1};
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ID3D11RasterizerState *rs = nullptr;
        hr = dev->CreateRasterizerState(&rd,&rs);
        if (SUCCEEDED(hr)) {
            ctx->RSSetState(rs);
            ctx->RSSetViewports(1,&vp);
            ctx->OMSetRenderTargets(1,&view,nullptr);
            ctx->VSSetShader(vs,nullptr,0);
            ctx->PSSetShader(ps,nullptr,0);
            const UINT stride = sizeof(positions[0]), offset = 0;
            ctx->IASetInputLayout(layout);
            ctx->IASetVertexBuffers(0,1,&vertices,&stride,&offset);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->Draw(3,0);
            rs->Release();
        }
    }
    if (vertices) vertices->Release();
    if (layout) layout->Release();
    if (ps) ps->Release();
    if (vs) vs->Release();
    if (psCode) psCode->Release();
    if (vsCode) vsCode->Release();
    return hr;
}

int wmain(int argc, wchar_t **argv)
{
#ifdef G1_DIRECT_DRIVER_LAB
    if (!preloadLabIcd()) return 3;
#endif
    if (argc < 2 || argc > 3) return 2;
    const bool triangle = argc == 3 && std::wcscmp(argv[2], L"--triangle") == 0;
    if (argc == 3 && !triangle) return 2;
    const bool warp = std::wcscmp(argv[1], L"--warp") == 0;
    HMODULE module = warp ? nullptr : LoadLibraryW(argv[1]);
    if (!warp && !module) {
        std::printf("LoadLibrary error %lu\n", GetLastError());
        return 1;
    }
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    ID3D11Texture2D *target = nullptr, *staging = nullptr;
    ID3D11RenderTargetView *view = nullptr;
    D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_10_0, actual{};
    HRESULT hr = D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_SOFTWARE,
                                  module, 0, &requested, 1, D3D11_SDK_VERSION, &device, &actual, &ctx);
    std::printf("D3D11CreateDevice hr=%08lx level=%04x\n", (unsigned long)hr, (unsigned)actual);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 16;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (SUCCEEDED(hr)) hr = device->CreateTexture2D(&desc, nullptr, &target);
    if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(target, nullptr, &view);
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(hr)) hr = device->CreateTexture2D(&desc, nullptr, &staging);
    unsigned matches = 0;
    if (SUCCEEDED(hr)) {
        const FLOAT color[] = {1.f, 0.f, 1.f, 1.f};
        const unsigned char clearPixel[] = {255,0,255,255}, greenPixel[] = {0,255,0,255};
        const auto expected = triangle ? greenPixel : clearPixel;
        ctx->ClearRenderTargetView(view, color);
        if (triangle) hr = drawTriangle(device,ctx,view);
        ctx->CopyResource(staging, target);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(hr)) hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(hr)) {
            for (unsigned y = 0; y < desc.Height; ++y) {
                auto row = static_cast<const unsigned char *>(mapped.pData) + y * mapped.RowPitch;
                for (unsigned x = 0; x < desc.Width; ++x)
                    matches += std::memcmp(row + x * 4, expected, 4) == 0;
            }
            ctx->Unmap(staging, 0);
        }
    }
    std::printf("hr=%08lx matching=%u/256\n", (unsigned long)hr, matches);
    if (view) view->Release();
    if (staging) staging->Release();
    if (target) target->Release();
    if (ctx) ctx->Release();
    if (device) device->Release();
    if (module) FreeLibrary(module);
    return SUCCEEDED(hr) && matches == 256 ? 0 : 1;
}

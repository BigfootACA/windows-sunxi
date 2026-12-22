// SPDX-License-Identifier: MIT
// Independent regression for stacked D3D11 video arrays on the PowerVR UMD.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <vector>
#include <cstring>
using Microsoft::WRL::ComPtr;

#define HR(expr) do { HRESULT hr_=(expr); if (FAILED(hr_)) { \
    std::printf("line %d: %s hr=%08lx\n",__LINE__,#expr,(unsigned long)hr_); return false; } } while (0)

static bool Test(ID3D11Device *dev, ID3D11DeviceContext *ctx, DXGI_FORMAT format)
{
    constexpr UINT w=320, h=240, rows=h+h/2;
    const UINT bpp = format==DXGI_FORMAT_NV12 ? 1 : 2;
    const UINT pitch=w*bpp+64;
    std::vector<BYTE> expected[2];
    D3D11_SUBRESOURCE_DATA init[2]{};
    for (unsigned i=0;i<2;i++) {
        expected[i].resize(pitch*rows);
        for (UINT y=0;y<rows;y++)
            for (UINT x=0;x<pitch;x++)
                expected[i][y*pitch+x]=BYTE(i*105+y*23+x*13+(y>=h?93:0));
        init[i]={expected[i].data(),pitch,pitch*rows};
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=w; desc.Height=h; desc.MipLevels=1; desc.ArraySize=2;
    desc.SampleDesc.Count=1; desc.Format=format;
    ComPtr<ID3D11Texture2D> image, read;
    HR(dev->CreateTexture2D(&desc,init,&image));
    desc.Usage=D3D11_USAGE_STAGING;
    desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ|D3D11_CPU_ACCESS_WRITE;
    HR(dev->CreateTexture2D(&desc,nullptr,&read));
    auto verify=[&](const char *phase,bool copy) {
        for (unsigned i=0;i<2;i++) {
            if (copy) ctx->CopySubresourceRegion(read.Get(),i,0,0,0,image.Get(),i,nullptr);
            D3D11_MAPPED_SUBRESOURCE m{};
            HR(ctx->Map(read.Get(),i,D3D11_MAP_READ,0,&m));
            bool ok=m.RowPitch>=w*bpp;
            for (UINT y=0;ok && y<rows;y++) {
                const BYTE *a=static_cast<BYTE*>(m.pData)+m.RowPitch*y;
                const BYTE *b=expected[i].data()+pitch*y;
                if (std::memcmp(a,b,w*bpp)) {
                    std::printf("FAIL %s slice %u %s row %u first=%u expected=%u pitch=%u\n",
                                phase,i,y>=h?"UV":"Y",y,a[0],b[0],m.RowPitch);
                    ok=false;
                }
            }
            ctx->Unmap(read.Get(),i);
            if (!ok) return false;
        }
        std::printf("PASS format=%u %s\n",unsigned(format),phase);
        return true;
    };
    if (!verify("initial",true)) return false;
    for (auto &value:expected[1]) value^=0xa5;
    ctx->UpdateSubresource(image.Get(),1,nullptr,expected[1].data(),pitch,pitch*rows);
    if (!verify("full update slice 1",true)) return false;
    D3D11_BOX box={32,16,0,160,80,1};
    const UINT width=(box.right-box.left)*bpp, height=box.bottom-box.top;
    std::vector<BYTE> part(pitch*(height+height/2));
    for (UINT y=0;y<height+height/2;y++) {
        const UINT dy=y<height ? box.top+y : h+box.top/2+y-height;
        std::memset(part.data()+y*pitch,19+y,width);
        std::memcpy(expected[0].data()+dy*pitch+box.left*bpp,part.data()+y*pitch,width);
    }
    ctx->UpdateSubresource(image.Get(),0,&box,part.data(),pitch,UINT(part.size()));
    if (!verify("partial update slice 0",true)) return false;
    D3D11_MAPPED_SUBRESOURCE m{};
    HR(ctx->Map(read.Get(),1,D3D11_MAP_WRITE,0,&m));
    for (UINT y=0;y<rows;y++) {
        std::memset(expected[1].data()+pitch*y,67+y,w*bpp);
        std::memcpy(static_cast<BYTE*>(m.pData)+m.RowPitch*y,expected[1].data()+pitch*y,w*bpp);
    }
    ctx->Unmap(read.Get(),1);
    if (!verify("map write slice 1",false)) return false;
    HR(dev->GetDeviceRemovedReason());
    return true;
}

int main(int argc,char **argv)
{
    const bool warp=argc>1 && !std::strcmp(argv[1],"warp");
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr=D3D11CreateDevice(nullptr,warp?D3D_DRIVER_TYPE_WARP:D3D_DRIVER_TYPE_HARDWARE,
        nullptr,0,nullptr,0,D3D11_SDK_VERSION,&dev,&fl,&ctx);
    if (FAILED(hr)) return 2;
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(dev.As(&dx)) || FAILED(dx->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc))) return 2;
    std::printf("adapter=%ls level=%x\n",desc.Description,fl);
    if (!warp && !GetModuleHandleW(L"sunxi_gpu_umd.dll")) return 3;
    bool nv=Test(dev.Get(),ctx.Get(),DXGI_FORMAT_NV12);
    bool p010=Test(dev.Get(),ctx.Get(),DXGI_FORMAT_P010);
    return nv && p010 ? 0:1;
}

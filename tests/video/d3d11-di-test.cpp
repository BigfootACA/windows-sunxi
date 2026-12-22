/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
using Microsoft::WRL::ComPtr;
#define HR(expr) do { HRESULT result=(expr); if (FAILED(result)) { printf("%d: %s failed %08lx\n",__LINE__,#expr,result); return 1; } } while (0)
#define REQUIRE(expr) do { if (!(expr)) { printf("%d: %s failed\n",__LINE__,#expr); return 1; } } while (0)

int main(int argc,char **argv)
{
    setvbuf(stdout,nullptr,_IONBF,0);
    const UINT w=argc>1?atoi(argv[1]):320, h=argc>2?atoi(argv[2]):240;
    const bool bottom=argc>3 && atoi(argv[3]);
    const UINT index=argc>4?atoi(argv[4]):1;
    const UINT pairs=argc>5?atoi(argv[5]):3;
    const bool history=argc<=6 || atoi(argv[6])!=0;
    REQUIRE(pairs && pairs<=120 && index<=1);
    REQUIRE(w>=32 && h>=32 && w<=2048 && h<=1280 && !(w%16) && !(h%4));
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HR(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT|D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx));
    REQUIRE(GetModuleHandleW(L"sunxi_gpu_umd.dll"));
    ComPtr<ID3D11VideoDevice> vd;
    ComPtr<ID3D11VideoContext> vc;
    HR(dev.As(&vd)); HR(ctx.As(&vc));
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat=bottom?D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST:
                               D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST;
    cd.InputFrameRate={30,1}; cd.OutputFrameRate={60,1};
    cd.InputWidth=cd.OutputWidth=w; cd.InputHeight=cd.OutputHeight=h;
    ComPtr<ID3D11VideoProcessorEnumerator> en;
    HR(vd->CreateVideoProcessorEnumerator(&cd,&en));
    D3D11_VIDEO_PROCESSOR_CAPS caps{};
    HR(en->GetVideoProcessorCaps(&caps));
    printf("%ux%u bottom=%u rate count=%u\n",w,h,bottom,caps.RateConversionCapsCount);
    for(UINT i=0;i<caps.RateConversionCapsCount;++i) {
        D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rc{};
        HR(en->GetVideoProcessorRateConversionCaps(i,&rc));
        printf("rate %u caps=%x past=%u future=%u\n",i,rc.ProcessorCaps,rc.PastFrames,rc.FutureFrames);
        if(i==1) REQUIRE((rc.ProcessorCaps&D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE) && rc.PastFrames==1 && rc.FutureFrames==1);
    }
    REQUIRE(index<caps.RateConversionCapsCount);
    ComPtr<ID3D11VideoProcessor> vp;
    HR(vd->CreateVideoProcessor(en.Get(),index,&vp));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=w; desc.Height=h; desc.MipLevels=1; desc.ArraySize=3;
    desc.Format=DXGI_FORMAT_NV12; desc.SampleDesc.Count=1; desc.BindFlags=D3D11_BIND_DECODER;
    ComPtr<ID3D11Texture2D> image,out,readback;
    HR(dev->CreateTexture2D(&desc,nullptr,&image));
    ComPtr<ID3D11VideoProcessorInputView> views[3];
    for(UINT i=0;i<3;++i) {
        std::vector<BYTE> data(w*h*3/2,128);
        for(UINT y=0;y<h;++y) {
            const BYTE level=i==0?((y&1)?56:32):i==2?((y&1)?232:200):(y&1)?160:88;
            memset(data.data()+y*w,level,w);
        }
        ctx->UpdateSubresource(image.Get(),i,nullptr,data.data(),w,UINT(data.size()));
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
        view.ViewDimension=D3D11_VPIV_DIMENSION_TEXTURE2D;
        view.Texture2D.ArraySlice=i;
        HR(vd->CreateVideoProcessorInputView(image.Get(),en.Get(),&view,&views[i]));
    }
    desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.ArraySize=1; desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    HR(dev->CreateTexture2D(&desc,nullptr,&out));
    desc.Usage=D3D11_USAGE_STAGING; desc.BindFlags=0; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    HR(dev->CreateTexture2D(&desc,nullptr,&readback));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
    od.ViewDimension=D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> ov;
    HR(vd->CreateVideoProcessorOutputView(out.Get(),en.Get(),&od,&ov));
    vc->VideoProcessorSetStreamFrameFormat(vp.Get(),0,cd.InputFrameFormat);
    vc->VideoProcessorSetStreamOutputRate(vp.Get(),0,D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL,FALSE,nullptr);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable=TRUE; stream.pInputSurface=views[1].Get();
    if(index && history) {
        stream.PastFrames=stream.FutureFrames=1;
        stream.ppPastSurfaces=views[0].GetAddressOf();
        stream.ppFutureSurfaces=views[2].GetAddressOf();
    }
    for(UINT i=0;i<2*pairs;++i) {
        const BYTE shift=BYTE(((i/2)%3)*12);
        if(i && !(i&1)) {
            std::vector<BYTE> data(w*h*3/2,128);
            for(UINT y=0;y<h;++y) memset(data.data()+y*w,shift+((y&1)?160:88),w);
            ctx->UpdateSubresource(image.Get(),1,nullptr,data.data(),w,UINT(data.size()));
        }
        stream.OutputIndex=i&1; stream.InputFrameOrField=i;
        HR(vc->VideoProcessorBlt(vp.Get(),ov.Get(),i,1,&stream));
        ctx->CopyResource(readback.Get(),out.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        HR(ctx->Map(readback.Get(),0,D3D11_MAP_READ,0,&m));
        const UINT parity=(i&1)^UINT(bottom);
        const int expected=(parity?160:88)+shift;
        unsigned bad=0;
        for(UINT y=parity;y<h;y+=2) {
            const BYTE *row=static_cast<const BYTE *>(m.pData)+m.RowPitch*y;
            for(UINT x=0;x<w;++x) {
                const BYTE *p=row+x*4;
                if(abs(p[0]-expected)>1 || abs(p[1]-expected)>1 || abs(p[2]-expected)>1) {
                    if(!bad) printf("field=%u xy=%u,%u expected=%d BGR=%u,%u,%u\n",i,x,y,expected,p[0],p[1],p[2]);
                    ++bad;
                }
            }
        }
        ctx->Unmap(readback.Get(),0);
        REQUIRE(!bad);
    }
    printf("PASS %ux%u index=%u bottom=%u history=%u pairs=%u preserved pixels=%llu\n",
           w,h,index,bottom,history,pairs,static_cast<unsigned long long>(w)*h*pairs);
    return 0;
}

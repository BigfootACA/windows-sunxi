// SPDX-License-Identifier: MIT
// Build with cl /std:c++17 /EHsc /I umd/sunxi_video_mft
// tools/test-ve-nv12-input.cpp mfplat.lib mfuuid.lib ole32.lib
#include <windows.h>
#include "ve_nv12_input.h"
#include <cstdio>
#include <vector>
using Microsoft::WRL::ComPtr;

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"line %d: %s\n",__LINE__,#expr); return false; } } while (0)
#define OK(expr) CHECK(SUCCEEDED(expr))
static unsigned checks;

static bool CheckFrame(UINT w, UINT h, UINT pitch, UINT stride, UINT rows, const std::vector<DWORD> &sizes)
{
    const UINT uv = rows*stride, total = pitch*(h+h/2);
    std::vector<BYTE> pixels(total+16);
    for (UINT i=0;i<pixels.size();++i) pixels[i]=BYTE(i*31u+i/37u);
    std::vector<BYTE> output(uv+stride*h/2+64,0xa7), expected=output;
    for (UINT y=0;y<h+h/2;++y)
        memcpy(expected.data()+32+(y<h ? y*stride : uv+(y-h)*stride),pixels.data()+pitch*y,w);
    ComPtr<IMFSample> sample;
    OK(MFCreateSample(&sample));
    DWORD pos=0;
    for (DWORD size:sizes) {
        CHECK(pos+size<=pixels.size());
        ComPtr<IMFMediaBuffer> buf;
        OK(MFCreateMemoryBuffer(size ? size : 1,&buf));
        BYTE *p;
        OK(buf->Lock(&p,nullptr,nullptr));
        memcpy(p,pixels.data()+pos,size);
        OK(buf->Unlock());
        OK(buf->SetCurrentLength(size));
        OK(sample->AddBuffer(buf.Get()));
        pos+=size;
    }
    VeNv12Input dest{output.data()+32,stride,uv,w,h};
    const HRESULT hr=dest.Load(sample.Get(),pitch);
    CHECK(hr==(pos<total ? MF_E_BUFFERTOOSMALL : S_OK));
    if (pos>=total) CHECK(output==expected);
    DWORD count=0;
    OK(sample->GetBufferCount(&count));
    CHECK(count==sizes.size());
    pos=0;
    for (DWORD i=0;i<count;++i) {
        ComPtr<IMFMediaBuffer> buf;
        OK(sample->GetBufferByIndex(i,&buf));
        BYTE *p;
        DWORD n;
        OK(buf->Lock(&p,nullptr,&n));
        CHECK(n==sizes[i] && !memcmp(p,pixels.data()+pos,n));
        OK(buf->Unlock());
        pos+=n;
    }
    ++checks;
    return true;
}

static bool Test()
{
    for (UINT pitch:{18u,24u}) for (UINT stride:{18u,32u}) {
        const UINT size=pitch*27;
        for (UINT split=0;split<=size;++split)
            CHECK(CheckFrame(18,18,pitch,stride,32,{split,size-split}));
        CHECK(CheckFrame(18,18,pitch,stride,18,{size}));
        CHECK(CheckFrame(18,18,pitch,stride,18,{size-1}));
        CHECK(CheckFrame(18,18,pitch,stride,18,{0,7,12,size-20}));
        CHECK(CheckFrame(18,18,pitch,stride,18,{0,7,12,size-19,4}));
        CHECK(CheckFrame(18,18,pitch,stride,18,{}));
    }
    CHECK(CheckFrame(1920,1080,1920,1920,1088,{1920*1080,1920*540}));
    CHECK(CheckFrame(3840,2160,3840,3840,2160,{4095,3840*2160-4094,3840*1080-1}));
    CHECK(CheckFrame(3840,2160,4096,3840,2160,{4096*2160-1,2,4096*1080-1}));
    return true;
}

int main()
{
    if (FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) return 2;
    const bool ok=Test();
    MFShutdown();
    CoUninitialize();
    if (ok) printf("PASS %u NV12 Media Foundation samples, input preserved\n",checks);
    return ok ? 0 : 1;
}

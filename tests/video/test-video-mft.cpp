// SPDX-License-Identifier: MIT
// Check registration and actually decode one 320x240 baseline JPEG to NV12.
// --dll PATH uses the private class factory for pre-install checks only.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wrl/client.h>
#include <cstdio>
#include <memory>
#include "sunxi_video_mft.h"
using Microsoft::WRL::ComPtr;
#define CHECK(call) do { const HRESULT rc=(call); if(FAILED(rc)){std::fprintf(stderr,"%d: %s -> %08lx\n",__LINE__,#call,(unsigned long)rc);return rc;} } while(0)

static HRESULT Wait(IMFMediaEventGenerator *events, MediaEventType wanted)
{
    ULONGLONG start=GetTickCount64();
    while(GetTickCount64()-start<10000){
        ComPtr<IMFMediaEvent> ev;
        HRESULT hr=events->GetEvent(MF_EVENT_FLAG_NO_WAIT,&ev);
        if(hr==MF_E_NO_EVENTS_AVAILABLE){ Sleep(5); continue; }
        CHECK(hr);
        CHECK(ev->GetStatus(&hr));
        CHECK(hr);
        MediaEventType type;
        CHECK(ev->GetType(&type));
        if(type==wanted)return S_OK;
        std::fprintf(stderr,"event %lu wanted %lu\n",(unsigned long)type,(unsigned long)wanted);
        return E_UNEXPECTED;
    }
    return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
}

static HRESULT Decode(IMFTransform *m, const wchar_t *input, const wchar_t *output)
{
    std::unique_ptr<FILE,decltype(&fclose)> src(_wfopen(input,L"rb"),fclose);
    if(!src || fseek(src.get(),0,SEEK_END))return E_FAIL;
    const long size=ftell(src.get());
    if(size<=0 || size>4*1024*1024 || fseek(src.get(),0,SEEK_SET))return E_INVALIDARG;
    ComPtr<IMFMediaBuffer> b;
    CHECK(MFCreateMemoryBuffer((DWORD)size,&b));
    BYTE *p=nullptr;
    CHECK(b->Lock(&p,nullptr,nullptr));
    size_t n=fread(p,1,size,src.get());
    CHECK(b->Unlock());
    if(n!=(size_t)size)return E_FAIL;
    CHECK(b->SetCurrentLength((DWORD)n));
    ComPtr<IMFSample> sample;
    CHECK(MFCreateSample(&sample));
    CHECK(sample->AddBuffer(b.Get()));
    CHECK(sample->SetSampleTime(0));
    CHECK(sample->SetSampleDuration(333333));
    ComPtr<IMFMediaEventGenerator> ev;
    CHECK(m->QueryInterface(IID_PPV_ARGS(&ev)));
    CHECK(m->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0));
    CHECK(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    CHECK(Wait(ev.Get(),METransformNeedInput));
    CHECK(m->ProcessInput(0,sample.Get(),0));
    CHECK(Wait(ev.Get(),METransformHaveOutput));
    MFT_OUTPUT_DATA_BUFFER out{};
    DWORD status=0;
    HRESULT hr=m->ProcessOutput(0,1,&out,&status);
    ComPtr<IMFSample> decoded;
    decoded.Attach(out.pSample);
    if(out.pEvents)out.pEvents->Release();
    CHECK(hr);
    if(!decoded || out.dwStatus || status)return E_UNEXPECTED;
    ComPtr<IMFMediaBuffer> pixels;
    CHECK(decoded->ConvertToContiguousBuffer(&pixels));
    DWORD bytes=0;
    CHECK(pixels->GetCurrentLength(&bytes));
    if(bytes!=320*240*3/2)return E_UNEXPECTED;
    std::unique_ptr<FILE,decltype(&fclose)> dst(_wfopen(output,L"wb"),fclose);
    if(!dst)return E_FAIL;
    CHECK(pixels->Lock(&p,nullptr,nullptr));
    // The decoder can deliver a correctly sized zero-filled sample on
    // a hardware error. Preserve it for diagnosis and fail the smoke test.
    DWORD first=0;
    while(first<bytes && !p[first])++first;
    n=fwrite(p,1,bytes,dst.get());
    CHECK(pixels->Unlock());
    if(n!=bytes || fflush(dst.get()))return E_FAIL;
    CHECK(m->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,0));
    CHECK(m->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING,0));
    if(first==bytes){
        std::fprintf(stderr,"MJPG output is entirely zero (%lu bytes)\n",(unsigned long)bytes);
        return E_FAIL;
    }
    std::printf("decoded NV12 320x240 bytes=%lu\n",(unsigned long)bytes);
    return S_OK;
}

static HRESULT Test(const char *fcc, IClassFactory *factory, const wchar_t *src, const wchar_t *dst)
{
    GUID sub=MFMediaType_Video;
    memcpy(&sub.Data1,fcc,4);
    ComPtr<IMFTransform> m;
    ComPtr<IMFActivate> activate;
    if(factory){
        CHECK(factory->CreateInstance(nullptr,IID_PPV_ARGS(&m)));
    }else{
        MFT_REGISTER_TYPE_INFO in={MFMediaType_Video,sub},out={MFMediaType_Video,MFVideoFormat_NV12};
        IMFActivate **entries=nullptr;
        UINT32 count=0;
        CHECK(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,MFT_ENUM_FLAG_HARDWARE,&in,&out,&entries,&count));
        for(UINT32 i=0;i<count;i++){
            GUID cls{};
            if(SUCCEEDED(entries[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&cls)) &&
               IsEqualGUID(cls,CLSID_SunxiVideoDecoderHwMFT)) activate=entries[i];
            entries[i]->Release();
        }
        CoTaskMemFree(entries);
        if(!activate){ std::fprintf(stderr,"%s: no Sunxi hardware MFT in %u candidates\n",fcc,count);return MF_E_NOT_FOUND; }
        CHECK(activate->ActivateObject(IID_PPV_ARGS(&m)));
    }
    ComPtr<IMFAttributes> a;
    CHECK(m->GetAttributes(&a));
    if(!MFGetAttributeUINT32(a.Get(),MF_TRANSFORM_ASYNC,FALSE) ||
       !MFGetAttributeUINT32(a.Get(),MF_SA_D3D11_AWARE,FALSE))return E_UNEXPECTED;
    CHECK(a->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE));
    ComPtr<IMFMediaType> input,output;
    CHECK(MFCreateMediaType(&input));
    CHECK(input->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video));
    CHECK(input->SetGUID(MF_MT_SUBTYPE,sub));
    CHECK(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,320,240));
    CHECK(MFSetAttributeRatio(input.Get(),MF_MT_FRAME_RATE,30,1));
    CHECK(m->SetInputType(0,input.Get(),0));
    CHECK(m->GetOutputAvailableType(0,0,&output));
    GUID fmt{};
    CHECK(output->GetGUID(MF_MT_SUBTYPE,&fmt));
    if(!IsEqualGUID(fmt,MFVideoFormat_NV12))return E_UNEXPECTED;
    CHECK(m->SetOutputType(0,output.Get(),0));
    if(!strcmp(fcc,"MJPG")) CHECK(Decode(m.Get(),src,dst));
    if(activate) CHECK(activate->ShutdownObject());
    else {
        ComPtr<IMFShutdown> stop;
        CHECK(m->QueryInterface(IID_PPV_ARGS(&stop)));
        CHECK(stop->Shutdown());
    }
    std::printf("PASS %s %s -> NV12\n",factory?"local":"MFTEnumEx",fcc);
    return S_OK;
}
int wmain(int argc,wchar_t **argv)
{
    if(argc!=3 && (argc!=5 || wcscmp(argv[3],L"--dll"))){
        std::fprintf(stderr,"usage: test-video-mft input-320x240.jpg output.nv12 [--dll ABSOLUTE_PATH]\n");
        return 2;
    }
    std::printf("%u-bit process\n",unsigned(sizeof(void*)*8));
    if(FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)))return 2;
    if(FAILED(MFStartup(MF_VERSION))){CoUninitialize();return 2;}
    ComPtr<IClassFactory> factory;
    if(argc==5){
        auto dll=LoadLibraryExW(argv[4],nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        using Entry=HRESULT(WINAPI*)(REFCLSID,REFIID,void**);
        auto fn=dll?reinterpret_cast<Entry>(GetProcAddress(dll,"DllGetClassObject")):nullptr;
        if(!fn || FAILED(fn(CLSID_SunxiVideoDecoderHwMFT,IID_PPV_ARGS(&factory)))){
            std::fprintf(stderr,"class factory unavailable: %lu\n",(unsigned long)GetLastError());
            MFShutdown();CoUninitialize();return 2;
        }
    }
    unsigned ok=0;
    const char *types[]={"MJPG","MP4V","M4S2","XVID","DX50","DIVX","FMP4","H263","FLV1"};
    for(auto f:types) if(SUCCEEDED(Test(f,factory.Get(),argv[1],argv[2])))++ok;
    factory.Reset();
    MFShutdown();
    CoUninitialize();
    std::printf("%u/9 passed\n",ok);
    return ok==9?0:1;
}

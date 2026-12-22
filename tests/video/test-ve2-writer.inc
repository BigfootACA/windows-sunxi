// SPDX-License-Identifier: MIT
#include <cstdio>
#include <vector>
#include <utility>
#define CHECK(x) do { if(!(x)){printf("FAIL line %d %s\n",__LINE__,#x);return 1;} } while (0)
static int CheckStandardBinding(bool types)
{
    const wchar_t *dll=sizeof(void*)==4 ? L"sunxi_video_mft_x86.dll" : L"sunxi_video_mft.dll";
    HMODULE module=LoadLibraryExW(dll,nullptr,LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(module);
    using Factory=HRESULT (WINAPI *)(REFCLSID,REFIID,void **);
    auto get=(Factory)(void *)GetProcAddress(module,"DllGetClassObject");
    ComPtr<IClassFactory> factory;
    CHECK(get && SUCCEEDED(get(CLSID_SunxiVideoDecoderHwMFT,IID_PPV_ARGS(&factory))));
    ComPtr<IMFDXGIDeviceManager> manager;
    UINT token=0;
    CHECK(SUCCEEDED(MFCreateDXGIDeviceManager(&token,&manager)));
    for (const auto &source : {MFVideoFormat_MP4V,MFVideoFormat_MJPG}) {
        for (UINT codec=0;codec<3;codec++) {
            ComPtr<IMFTransform> decoder;
            ComPtr<IMFAttributes> attrs,store;
            CHECK(SUCCEEDED(factory->CreateInstance(nullptr,IID_PPV_ARGS(&decoder))));
            CHECK(SUCCEEDED(decoder->GetAttributes(&attrs)));
            CHECK(SUCCEEDED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE)));
            CHECK(decoder->GetOutputStreamAttributes(1,&store)==MF_E_INVALIDSTREAMNUMBER && !store);
            CHECK(decoder->GetOutputStreamAttributes(0,nullptr)==E_POINTER);
            CHECK(SUCCEEDED(decoder->GetOutputStreamAttributes(0,&store)));
            UINT32 flags=0;
            CHECK(store->GetUINT32(MF_SA_D3D11_BINDFLAGS,&flags)==MF_E_ATTRIBUTENOTFOUND);
            ComPtr<IMFMediaType> in,out;
            if (types) {
                CHECK(SUCCEEDED(MFCreateMediaType(&in)));
                CHECK(SUCCEEDED(in->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video)));
                CHECK(SUCCEEDED(in->SetGUID(MF_MT_SUBTYPE,source)));
                CHECK(SUCCEEDED(MFSetAttributeSize(in.Get(),MF_MT_FRAME_SIZE,1920,1080)));
                CHECK(SUCCEEDED(MFSetAttributeRatio(in.Get(),MF_MT_FRAME_RATE,25,1)));
                CHECK(SUCCEEDED(decoder->SetInputType(0,in.Get(),0)));
                CHECK(SUCCEEDED(decoder->GetOutputAvailableType(0,0,&out)));
                CHECK(SUCCEEDED(decoder->SetOutputType(0,out.Get(),0)));
            } else {
                CHECK(SUCCEEDED(decoder->GetInputAvailableType(0,source==MFVideoFormat_MP4V ? 1 : 0,&in)));
                GUID advertised{};
                CHECK(SUCCEEDED(in->GetGUID(MF_MT_SUBTYPE,&advertised)) && advertised==source);
            }
            char file[MAX_PATH]{};
            snprintf(file,sizeof(file),"test-bind-%lu-%llu.out",GetCurrentProcessId(),GetTickCount64());
            VeTranscode encoder;
            encoder.path=file;
            encoder.bindHint=true;
            encoder.hevc=codec==1;
            encoder.jpegQuality=codec==2 ? 80 : 0;
            CHECK(SUCCEEDED(encoder.Open(manager.Get(),1920,1080,types ? decoder.Get() : nullptr)));
            ComPtr<IMFAttributes> input;
            CHECK(encoder.mft->GetInputStreamAttributes(1,&input)==MF_E_INVALIDSTREAMNUMBER && !input);
            CHECK(encoder.mft->GetInputStreamAttributes(0,nullptr)==E_POINTER);
            if (!types) CHECK(SUCCEEDED(encoder.ConnectAllocator(decoder.Get())));
            CHECK(SUCCEEDED(store->GetUINT32(MF_SA_D3D11_BINDFLAGS,&flags)));
            CHECK(flags==D3D11_BIND_VIDEO_ENCODER);
            ComPtr<IMFMediaType> accepted;
            CHECK(SUCCEEDED(encoder.mft->GetInputCurrentType(0,&accepted)));
            CHECK(accepted->GetUINT32(SUNXI_VE_DIRECT_TEXTURE,&flags)==MF_E_ATTRIBUTENOTFOUND);
            if (types) {
                CHECK(out->GetUINT32(SUNXI_VIDEO_DIRECT_OUTPUT,&flags)==MF_E_ATTRIBUTENOTFOUND);
                // A hint must allow a decoder without a device manager. A
                // mandatory direct binding must still reject that same case.
                CHECK(SUCCEEDED(decoder->SetOutputType(0,out.Get(),MFT_SET_TYPE_TEST_ONLY)));
                CHECK(SUCCEEDED(out->SetUINT32(SUNXI_VIDEO_DIRECT_OUTPUT,2)));
                CHECK(decoder->SetOutputType(0,out.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
            }
            ComPtr<IMFTransform> keep=encoder.mft;
            encoder.Close();
            CHECK(DeleteFileA(file));
            CHECK(keep->GetInputStreamAttributes(0,&input)==MF_E_SHUTDOWN && !input);
            ComPtr<IMFShutdown> stop;
            CHECK(SUCCEEDED(decoder.As(&stop)) && SUCCEEDED(stop->Shutdown()));
            CHECK(decoder->GetOutputStreamAttributes(0,&input)==MF_E_SHUTDOWN && !input);
        }
    }
    printf("PASS standard allocator hint, 6 pairs, decoder=%s, shutdown\n",
           types ? "type negotiation" : "advertised types only");
    return 0;
}

int main(int argc, char **argv) {
    CHECK(SUCCEEDED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)));
    CHECK(SUCCEEDED(MFStartup(MF_VERSION)));
    if (argc == 2 && (!strcmp(argv[1],"--check-bind") || !strcmp(argv[1],"--check-bind-api"))) {
        int rc=CheckStandardBinding(!strcmp(argv[1],"--check-bind"));
        MFShutdown();
        CoUninitialize();
        return rc;
    }
    if (argc == 2 && !strcmp(argv[1],"--check-jpeg")) {
        // Load the packaged DLL and negotiate the production transcode
        // path. No video device is needed until a picture is submitted.
        ComPtr<IMFDXGIDeviceManager> manager;
        UINT token=0;
        CHECK(SUCCEEDED(MFCreateDXGIDeviceManager(&token,&manager)));
        char file[MAX_PATH]{};
        snprintf(file,sizeof(file),"test-jpeg-%lu-%llu.mjpeg",GetCurrentProcessId(),GetTickCount64());
        VeTranscode encoder;
        encoder.path=file;
        encoder.signalRate=encoder.asyncWrite=encoder.pipeline=true;
        encoder.jpegQuality=80;
        encoder.qualityAt=5;
        encoder.nextQuality=52;
        encoder.queueOutput=true;
        CHECK(encoder.Open(manager.Get(),1920,1080)==E_INVALIDARG);
        encoder.queueOutput=false;
        CHECK(SUCCEEDED(encoder.Open(manager.Get(),1920,1080)));
        ComPtr<IMFMediaType> type;
        CHECK(SUCCEEDED(encoder.mft->GetOutputCurrentType(0,&type)));
        GUID subtype{};
        CHECK(SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE,&subtype)) && subtype==MFVideoFormat_MJPG);
        CHECK(!MFGetAttributeUINT32(type.Get(),SUNXI_VE_VUI_TIMING,FALSE));
        CHECK(SUCCEEDED(encoder.JpegQuality(52)));
        CHECK(encoder.JpegQuality(101)==E_INVALIDARG);
        CHECK(SUCCEEDED(encoder.JpegQuality(80)));
        encoder.Close();
        CHECK(DeleteFileA(file));
        puts("PASS MJPEG direct negotiation, live quality, queue exclusion and close");
    } else CHECK(argc==1);
    {
        ComPtr<IMFMediaType> input;
        CHECK(SUCCEEDED(MFCreateMediaType(&input)));
        CHECK(SUCCEEDED(input->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video)));
        CHECK(SUCCEEDED(input->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_NV12)));
        CHECK(SUCCEEDED(input->SetUINT32(SUNXI_VE_OUTPUT_QUEUE,TRUE)));
        CHECK(SUCCEEDED(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,1920,1080)));
        Format type{};
        CHECK(Parse(input.Get(),false,&type)==MF_E_INVALIDMEDIATYPE);
        CHECK(SUCCEEDED(input->SetUINT32(SUNXI_VE_DIRECT_TEXTURE,TRUE)));
        CHECK(SUCCEEDED(Parse(input.Get(),false,&type)) && type.outputQueue);
        CHECK(SUCCEEDED(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,3840,2160)));
        CHECK(Parse(input.Get(),false,&type)==MF_E_INVALIDMEDIATYPE);
    }
    Slot slot;
    slot.owner.Attach(new Mapping);
    auto &m=*slot.owner.Get();
    m.count=2;
    const DWORD size=SUNXI_VE_ENC_MAX_BITSTREAM;
    BYTE *banks=(BYTE*)VirtualAlloc(nullptr,size*2,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(banks);
    for (unsigned i=0;i<2;i++) {
        m.maps[i].MappingId=4000+i*(SUNXI_VE_ENC_QUEUE_PAGES+1);
        m.maps[i].BitstreamVa=(ULONG_PTR)(banks+i*size);
        m.maps[i].BitstreamCapacity=size;
    }
    for (unsigned i=0;i<size*2;++i) banks[i]=BYTE(113*i+7*(i>>12)+(i>>21));
    DWORD old;
    CHECK(VirtualProtect(banks,size*2,PAGE_READONLY,&old));
    Format f{};
    f.outputQueue=f.texture=true;
    wchar_t dir[MAX_PATH],name[MAX_PATH];
    CHECK(GetTempPathW(MAX_PATH,dir) && GetTempFileNameW(dir,L"v2q",0,name));
    VeTranscode v;
    v.file=CreateFileW(name,GENERIC_WRITE|GENERIC_READ,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
    CHECK(v.file!=INVALID_HANDLE_VALUE);
    v.queueOutput=v.asyncWrite=v.pipeline=v.writeDetails=true;
    v.writer=CreateThreadpoolWork(VeTranscode::WriteQueued,&v,nullptr);
    LARGE_INTEGER freq;
    CHECK(v.writer && QueryPerformanceFrequency(&freq));
    v.msPerTick=1000.0/freq.QuadPart;
    std::vector<std::pair<const BYTE *,DWORD>> expect;
    for (unsigned run=0;run<2;run++) {
        v.holdQueue=true;
        v.released=false;
        for (unsigned i=0;i<384;i++) {
            if (i==10) slot.ResetRate();
            CHECK(v.Retire(false)==S_OK);
            if (!slot.CanQueue() || v.sent-v.retired==v.depth) {
                if (!v.released) {
                    CHECK(i>16 && i<=96);
                    if (!run) {
                        CHECK(!slot.CanQueue() && slot.Select(f,true)==MF_E_NOTACCEPTING);
                        CHECK(m.readers[0] && m.readers[1]);
                    } else CHECK(v.sent-v.retired==v.depth);
                    printf("PASS held %u packets, readers %ld/%ld\n",i,m.readers[0],m.readers[1]);
                }
                while(!slot.CanQueue() || v.sent-v.retired==v.depth) CHECK(v.Retire(true)==S_OK);
            }
            CHECK(SUCCEEDED(slot.Select(f,true)));
            const unsigned index=slot.index;
            const DWORD page=SUNXI_VE_ENC_QUEUE_PAGE;
            const DWORD offset=slot.streamOffset;
            CHECK(offset%page==0 && slot.map.MappingId==m.maps[index].MappingId+offset/page);
            CHECK(size-offset==slot.map.BitstreamCapacity && size-offset>=SUNXI_VE_ENC_QUEUE_TAIL);
            if (m.readers[index]) CHECK(offset>0);
            else CHECK(!offset);
            const DWORD bytes=(run ? 907 : 101123)+i;
            slot.cursor[index]=((offset+bytes+page-1u)&~(page-1u))+page;
            v.deferred.Attach(new DmaBuffer(&m,index,bytes,offset));
            expect.emplace_back(banks+size*index+offset,bytes);
            CHECK(SUCCEEDED(v.WriteOutput()));
        }
        CHECK(SUCCEEDED(v.FinishQueue()));
        CHECK(!m.readers[0] && !m.readers[1]);
    }
    CHECK(v.completed==768 && v.peak==v.depth && v.sent==v.retired);
    CHECK(SUCCEEDED(v.VerifyOutput()));
    CHECK(SetFilePointer(v.file,0,nullptr,FILE_BEGIN)==0);
    BYTE chunk[131072];
    for(auto e:expect) {
        DWORD got=0;
        CHECK(ReadFile(v.file,chunk,e.second,&got,nullptr) && got==e.second);
        CHECK(!memcmp(chunk,e.first,got));
    }
    puts("PASS 768 ordered writes and readbacks across bank reuse and queue wrap");
    v.Close();
    for(unsigned denied=0;denied<2;++denied){
        VeTranscode other;
        CHECK(GetTempFileNameW(dir,L"v2q",0,name));
        other.file=CreateFileW(name,denied ? GENERIC_READ : GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
        other.queueOutput=true;
        other.writer=CreateThreadpoolWork(VeTranscode::WriteQueued,&other,nullptr);
        CHECK(other.file!=INVALID_HANDLE_VALUE && other.writer);
        other.holdQueue=true;
        for(unsigned i=0;i<20;i++){
            other.deferred.Attach(new DmaBuffer(&m,0,8192,16384*i));
            CHECK(SUCCEEDED(other.WriteOutput()));
        }
        CHECK(other.retired==0 && other.sent==20 && !other.released);
        if (!denied) {
            other.deferred.Attach(new DmaBuffer(&m,0,8192,4096));
            CHECK(other.WriteOutput()==E_UNEXPECTED);
            other.deferred.Reset();
        }
        other.Close();
        CHECK(!m.readers[0] && !m.readers[1] && other.sent==other.retired);
        CHECK(other.completed==(denied?0u:20u));
        CHECK(other.queueStatus==(denied ? HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) : S_OK));
    }
    puts("PASS overlapping packet rejected, immediate close and write failure release every queued buffer");
    for (unsigned mode=0;mode<3;mode++) {
        VeTranscode paced;
        CHECK(GetTempFileNameW(dir,L"v2q",0,name));
        paced.file=CreateFileW(name,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
                               FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
        CHECK(paced.file!=INVALID_HANDLE_VALUE);
        paced.clock.paced=paced.writeDetails=true;
        CHECK(paced.clock.Parse(mode==2 ? "30000/1001" : "30"));
        CHECK(!paced.clock.Parse("30/0") && !paced.clock.Parse("299/1"));
        paced.msPerTick=1000.0/freq.QuadPart;
        paced.asyncWrite=mode!=0;
        paced.queueOutput=mode==2;
        if (mode) {
            paced.writer=CreateThreadpoolWork(mode==2?VeTranscode::WriteQueued:VeTranscode::WriteOne,&paced,nullptr);
            CHECK(paced.writer);
        }
        CHECK(paced.PaceInput(1)==E_UNEXPECTED);
        for (unsigned i=0;i<24;i++) {
            CHECK(SUCCEEDED(paced.PaceInput(i)));
            CHECK(paced.PaceInput(i)==E_UNEXPECTED);
            paced.AcceptedInput();
            CHECK(paced.acceptedTimes.back()>=paced.clock.Time(i));
            CHECK(SUCCEEDED(paced.FinishWrite()));
            if (mode==2) CHECK(SUCCEEDED(paced.Retire(false)));
            paced.deferred.Attach(new DmaBuffer(&m,0,4096,i*8192));
            CHECK(SUCCEEDED(paced.WriteOutput()));
        }
        CHECK(SUCCEEDED(paced.FinishWrite()));
        if (mode==2) CHECK(SUCCEEDED(paced.FinishQueue()));
        CHECK(paced.completed==24 && paced.writeEnds.size()==24 && paced.acceptedTimes.size()==24);
        CHECK(SUCCEEDED(paced.VerifyOutput()));
        for(unsigned i=0;i<24;i++) CHECK(paced.writeEnds[i]>=paced.acceptedTimes[i]);
        printf("BEGIN pacing test %u\n",mode);
        paced.ReportOutput();
        printf("PASS pacing test %u\n",mode);
        paced.Close();
    }
    slot.Close();
    CHECK(!objects && VirtualFree(banks,0,MEM_RELEASE));
    MFShutdown();CoUninitialize();
    return 0;
}

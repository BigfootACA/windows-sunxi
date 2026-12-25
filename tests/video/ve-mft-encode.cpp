/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <control.h>
#include <evcode.h>
#include <uuids.h>
#include <thread>
#include "sunxi_ve_encoder.h"
#include "ve-frame-clock.h"
#include <mfreadwrite.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <share.h>
#include <io.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include "sunxi_cedar_ve_enc_ioctl.h"
using Microsoft::WRL::ComPtr;
static_assert(SunxiVeMappingFits(0xfffff000ull,4096), "last page fits");
static_assert(SunxiVeMappingFits(0xfffff000ull,4097)==(sizeof(void *)>4), "WOW64 range");
static_assert(SunxiVeMappingFits(0x100000000ull,1)==(sizeof(void *)>4), "WOW64 address");
static_assert(!SunxiVeMappingFits(0,1) && !SunxiVeMappingFits(1,0) &&
              !SunxiVeMappingFits(~0ull,2), "invalid mapping");
#define TRY(expr) do { HRESULT check = (expr); if (FAILED(check)) { \
    fprintf(stderr,"line %d: %s -> 0x%08lx\n",__LINE__,#expr,(DWORD)check); return check; } } while (0)
#define EXPECT(cond) do { if (!(cond)) { fprintf(stderr,"failed line %d: %s\n",__LINE__,#cond); return E_FAIL; } } while (0)

// CBR inserts a picture timing SEI before each P slice. Validate its
// position and the following slice, including deferred DMA buffers.
static bool PicturePrefix(const BYTE *p, DWORD n, bool hevc, bool cbr, bool key)
{
    if (n<8 || p[0] || p[1] || p[2] || p[3]!=1) return false;
    if (key) return p[4]==(hevc ? 0x40 : 0x67);
    const BYTE slice=hevc ? 0x02 : 0x41;
    if (!cbr || p[4]==slice) return p[4]==slice;
    if (p[4]!=(hevc ? 0x4e : 0x06) || (hevc && p[5]!=1)) return false;
    for (DWORD i=hevc ? 6u : 5u; i<=n-8; ++i)
        if (!p[i] && !p[i+1] && !p[i+2] && p[i+3]==1)
            return p[i+4]==slice;
    return false;
}

class EventWaiter final : public IMFAsyncCallback {
    LONG refs=1;
    ComPtr<IMFMediaEventGenerator> generator;
    ComPtr<IMFMediaEvent> received;
    HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    HRESULT status=E_PENDING;
public:
    explicit EventWaiter(IMFMediaEventGenerator *events):generator(events) {}
    ~EventWaiter() { if (done) CloseHandle(done); }
    STDMETHODIMP QueryInterface(REFIID iid,void **out) override {
        if (!out) return E_POINTER;
        *out=nullptr;
        if (iid!=IID_IUnknown && iid!=__uuidof(IMFAsyncCallback)) return E_NOINTERFACE;
        *out=static_cast<IMFAsyncCallback *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG n=InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
    STDMETHODIMP GetParameters(DWORD *,DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult *result) override {
        status=generator->EndGetEvent(result,&received);
        SetEvent(done);
        return S_OK;
    }
    HRESULT Wait(IMFMediaEvent **event) {
        if (!done) return E_OUTOFMEMORY;
        TRY(generator->BeginGetEvent(this,nullptr));
        DWORD result=WaitForSingleObject(done,8000);
        if (result!=WAIT_OBJECT_0)
            return HRESULT_FROM_WIN32(result==WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
        TRY(status);
        *event=received.Detach();
        return S_OK;
    }
};

static HRESULT WaitFor(IMFMediaEventGenerator *events, MediaEventType type, HRESULT expected=S_OK)
{
    ComPtr<IMFMediaEvent> e;
    HRESULT hr=events->GetEvent(MF_EVENT_FLAG_NO_WAIT,&e);
    if (hr==MF_E_NO_EVENTS_AVAILABLE) {
        ComPtr<EventWaiter> waiter;
        waiter.Attach(new(std::nothrow) EventWaiter(events));
        if (!waiter) return E_OUTOFMEMORY;
        TRY(waiter->Wait(&e));
    } else TRY(hr);
    MediaEventType actual;
    TRY(e->GetType(&actual));
    HRESULT status;
    TRY(e->GetStatus(&status));
    if (status!=expected) {
        fprintf(stderr,"event status expected 0x%08lx got 0x%08lx\n",(DWORD)expected,(DWORD)status);
        return FAILED(status) ? status : E_FAIL;
    }
    if (actual != type) fprintf(stderr, "event expected %lu got %lu\n",type,actual);
    EXPECT(actual == type);
    if (type == METransformMarker) {
        UINT64 value;
        TRY(e->GetUINT64(MF_EVENT_MFT_CONTEXT,&value));
        EXPECT(value == 0x3137);
    }
    return S_OK;
}

// Passing a null factory tests only installed hardware transforms.
// In this mode the executable never loads an application-local DLL.
static HRESULT Activate(IClassFactory *factory, IMFTransform **transform, bool hevc=false, bool jpeg=false)
{
    MFT_REGISTER_TYPE_INFO input{MFMediaType_Video,MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO output{MFMediaType_Video,jpeg ? MFVideoFormat_MJPG : hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264};
    constexpr wchar_t name[]=L"Allwinner VE2 H.264 Encoder";
    if (factory) TRY(MFTRegisterLocal(factory,MFT_CATEGORY_VIDEO_ENCODER,name,
                         MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE,1,&input,1,&output));
    IMFActivate **list=nullptr;
    UINT32 count=0;
    HRESULT hr=MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                         factory ? MFT_ENUM_FLAG_ALL | MFT_ENUM_FLAG_SORTANDFILTER : MFT_ENUM_FLAG_HARDWARE,
                         &input,&output,&list,&count);
    if (SUCCEEDED(hr)) {
        hr=MF_E_NOT_FOUND;
        for (UINT32 i=0;i<count;i++) {
            if (!factory) {
                GUID id{};
                if (FAILED(list[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&id)) ||
                    id!=CLSID_SunxiVeH264Encoder) {
                    list[i]->Release();
                    continue;
                }
            }
            // Local class factories may lack activation metadata. Check
            // the transform's own CLSID before giving it any frames.
            if (hr==MF_E_NOT_FOUND) {
                ComPtr<IMFTransform> candidate;
                ComPtr<IMFAttributes> attrs;
                GUID clsid{};
                if (SUCCEEDED(list[i]->ActivateObject(IID_PPV_ARGS(&candidate)))) {
                    if (SUCCEEDED(candidate->GetAttributes(&attrs)) &&
                        SUCCEEDED(attrs->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&clsid)) &&
                        clsid==CLSID_SunxiVeH264Encoder) {
                        // MF's local activator does not implement DetachObject.
                        // Transfer our own reference, then shut it down in Run.
                        *transform=candidate.Detach();
                        hr=S_OK;
                        printf("MFTEnumEx: VE2 NV12 -> %s activated from %u candidates\n",jpeg ? "MJPG" : hevc ? "HEVC" : "H264",count);
                    } else list[i]->ShutdownObject();
                }
            }
            list[i]->Release();
        }
        CoTaskMemFree(list);
    }
    HRESULT unregister=factory ? MFTUnregisterLocal(factory) : S_OK;
    return FAILED(hr) ? hr : unregister;
}

static HRESULT SetCodec(ICodecAPI *api,REFGUID key,UINT32 value)
{
    VARIANT v{};
    V_VT(&v)=VT_UI4;
    V_UI4(&v)=value;
    return api->SetValue(&key,&v);
}

static HRESULT CheckCodec(ICodecAPI *api,UINT32 bps,UINT32 gop)
{
    VARIANT v{};
    TRY(api->GetValue(&CODECAPI_AVEncCommonRateControlMode,&v));
    EXPECT(V_VT(&v)==VT_UI4 && V_UI4(&v)==eAVEncCommonRateControlMode_CBR);
    TRY(api->GetValue(&CODECAPI_AVEncCommonMeanBitRate,&v));
    EXPECT(V_VT(&v)==VT_UI4 && V_UI4(&v)==bps);
    TRY(api->GetValue(&CODECAPI_AVEncMPVGOPSize,&v));
    EXPECT(V_VT(&v)==VT_UI4 && V_UI4(&v)==gop);
    printf("ICodecAPI CBR %u bps GOP %u\n",bps,gop);
    return S_OK;
}

// Reader inputs use the same VE2-only Sink Writer negotiation as raw files.
// A camera must be selected explicitly and supply native progressive NV12.
struct ReaderOptions {
    bool file=false, camera=false, probe=false, explicitFps=false;
    UINT limit=0;
    bool Enabled() const { return file || camera; }
};

struct VideoReader {
    static constexpr DWORD video=DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    ComPtr<IMFMediaSource> device;
    ComPtr<IMFSourceReader> reader;
    UINT width=0, height=0, stride=0;
    FrameClock clock{};
    ~VideoReader() {
        reader.Reset();
        if (device) device->Shutdown();
    }
    HRESULT Camera(const char *name, IMFAttributes *attrs) {
        EXPECT(*name>='0' && *name<='9');
        char *end=nullptr;
        const auto index=strtoull(name,&end,10);
        EXPECT(!*end && index<UINT_MAX);
        ComPtr<IMFAttributes> query;
        TRY(MFCreateAttributes(&query,1));
        TRY(query->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
        struct Devices {
            IMFActivate **list=nullptr;
            UINT count=0;
            ~Devices() {
                for (UINT i=0;i<count;++i) list[i]->Release();
                CoTaskMemFree(list);
            }
        } found;
        TRY(MFEnumDeviceSources(query.Get(),&found.list,&found.count));
        EXPECT(index<found.count);
        TRY(found.list[index]->ActivateObject(IID_PPV_ARGS(&device)));
        TRY(attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS,TRUE));
        return MFCreateSourceReaderFromMediaSource(device.Get(),attrs,&reader);
    }
    HRESULT Validate(IMFMediaType *type, bool exact, UINT *pitch) {
        GUID sub{};
        UINT w=0,h=0,n=0,d=0;
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE,&sub)) || sub!=MFVideoFormat_NV12)
            return MF_E_INVALIDMEDIATYPE;
        TRY(MFGetAttributeSize(type,MF_MT_FRAME_SIZE,&w,&h));
        TRY(MFGetAttributeRatio(type,MF_MT_FRAME_RATE,&n,&d));
        const UINT mode=MFGetAttributeUINT32(type,MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive);
        UINT p=MFGetAttributeUINT32(type,MF_MT_DEFAULT_STRIDE,w);
        printf("Reader format %ux%u pitch=%u fps=%u/%u interlace=%u\n",w,h,p,n,d,mode);
        if (w!=width || h!=height || !d || n<d || n>240ull*d ||
            (exact && UINT64(n)*clock.den!=UINT64(d)*clock.num) ||
            (mode!=MFVideoInterlace_Progressive && mode!=MFVideoInterlace_MixedInterlaceOrProgressive))
            return MF_E_INVALIDMEDIATYPE;
        if (p<w || p>INT_MAX || UINT64(p)*h*3/2>UINT_MAX) return MF_E_INVALIDMEDIATYPE;
        *pitch=p;
        clock.num=n; clock.den=d;
        return S_OK;
    }
    HRESULT Open(const ReaderOptions &opt, const char *name, UINT w, UINT h, FrameClock &fps) {
        width=w; height=h; clock=fps;
        ComPtr<IMFAttributes> attrs;
        TRY(MFCreateAttributes(&attrs,2));
        if (opt.camera) {
            TRY(Camera(name,attrs.Get()));
        } else {
            WCHAR path[MAX_PATH];
            EXPECT(MultiByteToWideChar(CP_ACP,0,name,-1,path,MAX_PATH));
            EXPECT(GetFileAttributesW(path)!=INVALID_FILE_ATTRIBUTES);
            TRY(attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,TRUE));
            TRY(MFCreateSourceReaderFromURL(path,attrs.Get(),&reader));
        }
        TRY(reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS),FALSE));
        TRY(reader->SetStreamSelection(video,TRUE));
        ComPtr<IMFMediaType> type;
        if (opt.camera) {
            for (DWORD i=0;;++i) {
                HRESULT hr=reader->GetNativeMediaType(video,i,type.ReleaseAndGetAddressOf());
                if (hr==MF_E_NO_MORE_TYPES) return MF_E_INVALIDMEDIATYPE;
                TRY(hr);
                if (SUCCEEDED(Validate(type.Get(),true,&stride))) break;
            }
        } else {
            TRY(MFCreateMediaType(&type));
            TRY(type->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video));
            TRY(type->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_NV12));
        }
        TRY(reader->SetCurrentMediaType(video,nullptr,type.Get()));
        TRY(reader->GetCurrentMediaType(video,type.ReleaseAndGetAddressOf()));
        TRY(Validate(type.Get(),opt.camera || opt.explicitFps,&stride));
        fps=clock;
        printf("Source Reader NV12 %ux%u stride=%u fps=%u/%u\n",w,h,stride,clock.num,clock.den);
        return S_OK;
    }
    HRESULT Pump(UINT limit, IMFSinkWriter *writer, DWORD stream) {
        UINT count=0, ticks=0, empty=0;
        LONGLONG base=0, last=-1;
        bool discontinuity=true;
        while (!limit || count<limit) {
            ComPtr<IMFSample> sample;
            DWORD flags=0;
            LONGLONG t=0;
            TRY(reader->ReadSample(video,0,nullptr,&flags,&t,&sample));
            if (flags&MF_SOURCE_READERF_ERROR) return E_FAIL;
            if (flags&(MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED|MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED)) {
                ComPtr<IMFMediaType> type;
                UINT pitch=0;
                TRY(reader->GetCurrentMediaType(video,&type));
                TRY(Validate(type.Get(),true,&pitch));
                EXPECT(pitch==stride);
                discontinuity=true;
            }
            if (flags&MF_SOURCE_READERF_STREAMTICK) { ++ticks; discontinuity=true; }
            if (sample) {
                EXPECT(!MFGetAttributeUINT32(sample.Get(),MFSampleExtension_Interlaced,FALSE));
                if (!count) base=t;
                EXPECT(t>=base && UINT64(t)-UINT64(base)<=INT64_MAX && count<UINT_MAX);
                const LONGLONG pts=t-base;
                EXPECT(pts>last);
                DWORD length=0;
                TRY(sample->GetTotalLength(&length));
                EXPECT(length>=UINT64(stride)*height*3/2);
                TRY(sample->SetSampleTime(pts));
                LONGLONG duration=0;
                if (FAILED(sample->GetSampleDuration(&duration)) || duration<=0)
                    TRY(sample->SetSampleDuration(clock.Time(UINT64(count)+1)-clock.Time(count)));
                if (discontinuity) TRY(sample->SetUINT32(MFSampleExtension_Discontinuity,TRUE));
                if (writer) TRY(writer->WriteSample(stream,sample.Get()));
                ++count;
                last=pts;
                discontinuity=false;
                empty=0;
            } else EXPECT(++empty<=120);
            if (flags&MF_SOURCE_READERF_ENDOFSTREAM) break;
        }
        printf("Source Reader frames=%u last_pts=%lld ticks=%u\n",count,last,ticks);
        EXPECT(count && (!limit || count==limit));
        return S_OK;
    }
};

// Exercise the standard Windows NV12 -> H.264/HEVC -> MP4 path. The writer
// chooses the encoder. Refuse a software fallback before sending any frames.
static HRESULT WriteMp4(int argc, char **args, bool hevc, bool cbr, FrameClock clock, const ReaderOptions &source)
{
    const GUID &codec=hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    const UINT w=UINT(atoi(args[1])), h=UINT(atoi(args[2]));
    EXPECT(w>=16 && w<=SUNXI_VE_ENC_MAX_WIDTH && h>=16 && h<=SUNXI_VE_ENC_MAX_HEIGHT && !((w|h)&1));
    const UINT gop=argc>=6 ? UINT(atoi(args[5])) : 1;
    const UINT bps=argc==7 ? UINT(atoi(args[6])) : 4000000;
    EXPECT(bps);
    EXPECT(gop>=1 && gop<=SUNXI_VE_ENC_GOP_MAX);
    EXPECT(gop==1 || (w<=SUNXI_VE_ENC_GOP_MAX_WIDTH && h<=SUNXI_VE_ENC_GOP_MAX_HEIGHT));
    const DWORD length=w*h*3/2;
    std::unique_ptr<FILE,decltype(&fclose)> src(nullptr,fclose);
    VideoReader video;
    LONGLONG size=0;
    if (source.Enabled()) {
        TRY(video.Open(source,args[3],w,h,clock));
        if (source.probe) return video.Pump(source.limit,nullptr,0);
    } else {
        src.reset(_fsopen(args[3],"rb",_SH_DENYWR));
        EXPECT(src && !_fseeki64(src.get(),0,SEEK_END));
        size=_ftelli64(src.get());
        EXPECT(size>0 && size%length==0 && !_fseeki64(src.get(),0,SEEK_SET));
    }
    WCHAR path[MAX_PATH];
    EXPECT(MultiByteToWideChar(CP_ACP,0,args[4],-1,path,MAX_PATH));
    if (source.Enabled()) EXPECT(GetFileAttributesW(path)==INVALID_FILE_ATTRIBUTES);
    ComPtr<IMFAttributes> attrs;
    // Hardware enumeration alone still selected mfh264enc.dll on A7Z.
    // Set the preference for the requested subtype in this test process only.
    ComPtr<IMFPluginControl> control;
    TRY(MFGetPluginControl(&control));
    WCHAR selector[40];
    EXPECT(StringFromGUID2(codec,selector,40));
    TRY(control->SetPreferredClsid(MF_Plugin_Type_MFT_MatchOutputType,selector,&CLSID_SunxiVeH264Encoder));
    // On A7Z the preference alone still picks another transform for HEVC.
    // Advertise only the requested pair locally using the installed COM class.
    if (hevc) {
        MFT_REGISTER_TYPE_INFO in{MFMediaType_Video,MFVideoFormat_NV12};
        MFT_REGISTER_TYPE_INFO out{MFMediaType_Video,codec};
        TRY(MFTRegisterLocalByCLSID(CLSID_SunxiVeH264Encoder,MFT_CATEGORY_VIDEO_ENCODER,
            L"Allwinner VE2 HEVC Encoder",MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE,1,&in,1,&out));
    }
    struct Registration {
        bool active;
        ~Registration() { if (active) MFTUnregisterLocalByCLSID(CLSID_SunxiVeH264Encoder); }
    } local{hevc};
    TRY(MFCreateAttributes(&attrs,2));
    TRY(attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,TRUE));
    if (!source.Enabled()) TRY(attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING,TRUE));
    ComPtr<IMFSinkWriter> writer;
    TRY(MFCreateSinkWriterFromURL(path,nullptr,attrs.Get(),&writer));
    ComPtr<IMFMediaType> input,output;
    TRY(MFCreateMediaType(&input));
    TRY(input->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video));
    TRY(input->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_NV12));
    TRY(input->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive));
    TRY(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,w,h));
    TRY(MFSetAttributeRatio(input.Get(),MF_MT_FRAME_RATE,clock.num,clock.den));
    TRY(MFSetAttributeRatio(input.Get(),MF_MT_PIXEL_ASPECT_RATIO,1,1));
    TRY(MFCreateMediaType(&output));
    TRY(input->CopyAllItems(output.Get()));
    TRY(output->SetGUID(MF_MT_SUBTYPE,codec));
    TRY(output->SetUINT32(MF_MT_MPEG2_PROFILE,hevc ? 1 : 77));
    TRY(output->SetUINT32(MF_MT_AVG_BITRATE,bps));
    TRY(output->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,gop));
    DWORD stream;
    TRY(writer->AddStream(output.Get(),&stream));
    ComPtr<IMFAttributes> parameters;
    if (cbr) {
        TRY(MFCreateAttributes(&parameters,2));
        TRY(parameters->SetUINT32(CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR));
        TRY(parameters->SetUINT32(CODECAPI_AVEncCommonMeanBitRate,bps));
    }
    if (source.Enabled()) TRY(input->SetUINT32(MF_MT_DEFAULT_STRIDE,video.stride));
    TRY(writer->SetInputMediaType(stream,input.Get(),parameters.Get()));
    TRY(writer->BeginWriting());
    ComPtr<IMFSinkWriterEx> extended;
    TRY(writer.As(&extended));
    bool found=false;
    for (DWORD i=0; ; ++i) {
        ComPtr<IMFTransform> transform;
        GUID category{},clsid{};
        HRESULT hr=extended->GetTransformForStream(stream,i,&category,&transform);
        if (hr==MF_E_INVALIDINDEX) break;
        TRY(hr);
        ComPtr<IMFAttributes> info;
        hr=transform->GetAttributes(&info);
        if (SUCCEEDED(hr)) hr=info->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&clsid);
        if (FAILED(hr)) {
            printf("Transform %lu category %08lx no CLSID 0x%08lx\n",i,category.Data1,DWORD(hr));
            continue;
        }
        printf("Sink Writer transform %lu CLSID %08lx\n",i,clsid.Data1);
        if (clsid==CLSID_SunxiVeH264Encoder) {
            ComPtr<IMFMediaType> negotiated;
            GUID subtype{};
            TRY(transform->GetOutputCurrentType(0,&negotiated));
            TRY(negotiated->GetGUID(MF_MT_SUBTYPE,&subtype));
            EXPECT(subtype==codec);
            if (cbr) {
                ComPtr<ICodecAPI> api;
                TRY(transform.As(&api));
                TRY(CheckCodec(api.Get(),bps,gop));
            }
            found=true;
            break;
        }
    }
    EXPECT(found);
    if (source.Enabled()) {
        HRESULT sent=video.Pump(source.limit,writer.Get(),stream);
        HRESULT finalized=writer->Finalize();
        TRY(sent);
        TRY(finalized);
        puts("PASS Source Reader to VE2 MP4");
        return S_OK;
    }
    const LONGLONG frames=size/length;
    EXPECT(frames<=UINT_MAX);
    FramePacer pacer;
    TRY(pacer.Start(clock));
    for (LONGLONG i=0;i<frames;++i) {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buf;
        TRY(MFCreateSample(&sample));
        TRY(MFCreateMemoryBuffer(length,&buf));
        BYTE *data;
        TRY(buf->Lock(&data,nullptr,nullptr));
        size_t got=fread(data,1,length,src.get());
        TRY(buf->Unlock());
        EXPECT(got==length);
        TRY(buf->SetCurrentLength(length));
        TRY(sample->AddBuffer(buf.Get()));
        LONGLONG t=clock.Time(i);
        TRY(sample->SetSampleTime(t));
        TRY(sample->SetSampleDuration(clock.Time(i+1)-t));
        TRY(pacer.Wait(clock));
        TRY(writer->WriteSample(stream,sample.Get()));
    }
    pacer.Report(clock);
    TRY(writer->Finalize());
    printf("PASS Sink Writer VE2 MP4 %ux%u frames=%lld codec=%s\n",w,h,frames,hevc ? "HEVC" : "H264");
    return S_OK;
}

static bool JpegFrame(const BYTE *p, DWORD n)
{
    return n>625 && p[0]==0xff && p[1]==0xd8 && p[n-2]==0xff && p[n-1]==0xd9;
}

struct LiveChanges {
    UINT index=UINT_MAX, bps=0;
    UINT gopIndex=UINT_MAX, spacing=0;
    UINT qualityIndex=UINT_MAX, quality=0;
    UINT modeIndex=UINT_MAX;
    bool nextCbr=false, vui=false;
};

static HRESULT Run(IClassFactory *factory, int argc, char **args, bool hevc, bool cbr, bool viaApi, const FrameClock &clock, bool jpeg, bool timing, UINT forceAt, LiveChanges change)
{
    const UINT w = UINT(atoi(args[1])), h = UINT(atoi(args[2]));
    const bool hold = argc > 5 && !strcmp(args[5],"hold");
    const bool scan = argc>5 && !strcmp(args[5],"dma-scan");
    const bool dma = scan || hold || (argc > 5 && !strcmp(args[5],"dma"));
    const bool mapTexture=argc>5 && !strcmp(args[5],"texture-map");
    const bool texture=mapTexture || (argc>5 && !strcmp(args[5],"texture"));
    const UINT texW=texture ? (w+15u)&~15u : w, texH=texture ? (h+15u)&~15u : h;
    const bool mappedUpload = argc>5 && !strcmp(args[5],"upload");
    const bool inplace = argc>5 && !strcmp(args[5],"inplace");
    const bool split = argc>5 && !strcmp(args[5],"split");
    const bool dx = !split && !dma && !mappedUpload && !inplace && argc > 5 && strcmp(args[5],"cpu");
    EXPECT(!dx || texture || !strcmp(args[5],"warp") || !strcmp(args[5],"gpu"));
    const bool warp = dx && !strcmp(args[5],"warp");
    UINT profile = argc > 6 ? UINT(atoi(args[6])) : (jpeg ? 80 : hevc ? 1 : 66);
    const UINT gop=argc>8 ? UINT(atoi(args[8])) : 1;
    EXPECT(gop>0 && (!scan || gop>1));
    if (change.spacing) {
        EXPECT(!scan || change.spacing>1);
        EXPECT(change.spacing==1 || (w<=SUNXI_VE_ENC_GOP_MAX_WIDTH && h<=SUNXI_VE_ENC_GOP_MAX_HEIGHT &&
                                     profile!=66));
    }
    UINT bps = argc > 7 ? UINT(atoi(args[7])) : 0;
    if (change.modeIndex!=UINT_MAX) EXPECT(bps);
    if (jpeg) EXPECT(profile>=1 && profile<=100 && !bps && gop==1 && !scan);
    UINT repeat=1;
    if (argc>9) {
        EXPECT(argc==10 && args[9][0]>='1' && args[9][0]<='9');
        char *end=nullptr;
        const auto value=strtoull(args[9],&end,10);
        EXPECT(!*end && value<=UINT_MAX);
        repeat=UINT(value);
    }
    ComPtr<IMFTransform> m;
    TRY(Activate(factory,&m,hevc,jpeg));
    if (!factory) {
        WCHAR path[MAX_PATH]{};
        HMODULE module=GetModuleHandleW(SunxiVeEncoderDll);
        EXPECT(module && GetModuleFileNameW(module,path,MAX_PATH));
        printf("installed encoder: %ls\n",path);
    }
    ComPtr<ISunxiVeMappedInput> mapped;
    if (dma) TRY(m->QueryInterface(IID_ISunxiVeMappedInput,reinterpret_cast<void **>(mapped.GetAddressOf())));
    // On early exit stop the MFT worker before unmapping on the same context.
    struct Upload {
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<ID3D11Texture2D> images[2];
        D3D11_MAPPED_SUBRESOURCE view{};
        ID3D11Texture2D *pending=nullptr;
        HRESULT Map(UINT index) {
            EXPECT(!pending);
            TRY(ctx->Map(images[index].Get(),0,D3D11_MAP_WRITE_DISCARD,0,&view));
            pending=images[index].Get();
            return S_OK;
        }
        void Unmap() {
            if (pending) ctx->Unmap(pending,0);
            pending=nullptr;
        }
        ~Upload() { Unmap(); }
    } upload;
    ComPtr<IMFShutdown> stop;
    TRY(m.As(&stop));
    struct Shutdown { IMFShutdown *s; ~Shutdown() { s->Shutdown(); } } shutdown{stop.Get()};
    ComPtr<IMFMediaEventGenerator> events;
    TRY(m.As(&events));
    ComPtr<IMFAttributes> attrs;
    TRY(m->GetAttributes(&attrs));
    EXPECT(MFGetAttributeUINT32(attrs.Get(), MF_TRANSFORM_ASYNC, FALSE));
    EXPECT(MFGetAttributeUINT32(attrs.Get(), MF_SA_D3D11_AWARE, FALSE));
    ComPtr<IMFMediaType> input, output;
    // These calls work before the unlock, the others do not.
    TRY(m->GetInputAvailableType(0,0,&input));
    EXPECT(m->GetOutputCurrentType(0,&output) == MF_E_TRANSFORM_TYPE_NOT_SET);
    EXPECT(m->GetOutputAvailableType(0,0,&output) == MF_E_TRANSFORM_ASYNC_LOCKED);
    input.Reset();
    TRY(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE));
    TRY(m->GetInputAvailableType(0,0,&input));
    TRY(MFSetAttributeRatio(input.Get(),MF_MT_FRAME_RATE,clock.num,clock.den));
    TRY(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,w|1u,h));
    EXPECT(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY) == MF_E_INVALIDMEDIATYPE);
    TRY(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,w,h));
    if (texture) TRY(input->SetUINT32(SUNXI_VE_DIRECT_TEXTURE,TRUE));
    if (mappedUpload) TRY(input->SetUINT32(SUNXI_VE_MAPPED_UPLOAD,TRUE));
    if (inplace) TRY(input->SetUINT32(SUNXI_VE_INPLACE,TRUE));
    if (timing) TRY(input->SetUINT32(SUNXI_VE_TIMING,TRUE));
    if (scan) TRY(input->SetUINT32(SUNXI_VE_SCAN_RESERVE,TRUE));
    TRY(m->SetInputType(0,input.Get(),0));
    TRY(m->GetOutputAvailableType(0,jpeg ? 2 : hevc ? 1 : 0,&output));
    GUID sub{};
    TRY(output->GetGUID(MF_MT_SUBTYPE,&sub));
    EXPECT(sub==(jpeg ? MFVideoFormat_MJPG : hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264));
    if (!jpeg) TRY(output->SetUINT32(MF_MT_MPEG2_PROFILE,profile));
    if (change.vui) TRY(output->SetUINT32(SUNXI_VE_VUI_TIMING,TRUE));
    ComPtr<ICodecAPI> api;
    if (viaApi) {
        if (scan) TRY(output->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,gop));
        TRY(m.As(&api));
        EXPECT(api->IsSupported(&CODECAPI_AVEncCommonMeanBitRate)==S_OK);
        EXPECT(api->IsModifiable(&CODECAPI_AVEncCommonRateControlMode)==S_OK);
        VARIANT *modes=nullptr;
        ULONG count=0;
        TRY(api->GetParameterValues(&CODECAPI_AVEncCommonRateControlMode,&modes,&count));
        const bool valid=count==2 && V_UI4(&modes[0])==0 && V_UI4(&modes[1])==2;
        CoTaskMemFree(modes);
        EXPECT(valid);
        TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR));
        TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,bps));
        TRY(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,gop));
    } else {
        if (!jpeg) TRY(output->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,gop));
        if (bps) TRY(output->SetUINT32(MF_MT_AVG_BITRATE,bps));
        if (cbr) TRY(output->SetUINT32(SUNXI_VE_RATE_CONTROL_MODE,0));
    }
    TRY(m->SetOutputType(0,output.Get(),MFT_SET_TYPE_TEST_ONLY));
    TRY(m->SetOutputType(0,output.Get(),0));
    if (jpeg) {
        ComPtr<ICodecAPI> quality;
        TRY(m.As(&quality));
        VARIANT lo{},hi{},step{},value{};
        TRY(quality->GetParameterRange(&CODECAPI_AVEncCommonQuality,&lo,&hi,&step));
        EXPECT(V_UI4(&lo)==1 && V_UI4(&hi)==100 && V_UI4(&step)==1);
        TRY(SetCodec(quality.Get(),CODECAPI_AVEncCommonQuality,profile));
        EXPECT(FAILED(SetCodec(quality.Get(),CODECAPI_AVEncCommonQuality,0)));
        EXPECT(FAILED(SetCodec(quality.Get(),CODECAPI_AVEncCommonQuality,101)));
        EXPECT(FAILED(SetCodec(quality.Get(),CODECAPI_AVEncMPVGOPSize,2)));
        TRY(quality->GetValue(&CODECAPI_AVEncCommonQuality,&value));
        EXPECT(V_UI4(&value)==profile);
    }
    if (api) {
        TRY(CheckCodec(api.Get(),bps,gop));
        VARIANT lo{},hi{},step{};
        TRY(api->GetParameterRange(&CODECAPI_AVEncCommonMeanBitRate,&lo,&hi,&step));
        const UINT64 upper=33554432ull*clock.num/clock.den;
        EXPECT(V_UI4(&lo)==(1024ull*clock.num+clock.den-1)/clock.den &&
               V_UI4(&hi)==(upper>UINT_MAX ? UINT_MAX : UINT32(upper)) && V_UI4(&step)==1);
        TRY(api->GetParameterRange(&CODECAPI_AVEncMPVGOPSize,&lo,&hi,&step));
        const bool allowP=w<=SUNXI_VE_ENC_GOP_MAX_WIDTH && h<=SUNXI_VE_ENC_GOP_MAX_HEIGHT && profile!=66;
        EXPECT(V_UI4(&lo)==(scan ? 2u : 1u) && V_UI4(&hi)==(allowP ? SUNXI_VE_ENC_GOP_MAX : 1u));
        // The value is a maximum. A longer request gets the longest GOP there is.
        VARIANT got{};
        TRY(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,3000));
        TRY(api->GetValue(&CODECAPI_AVEncMPVGOPSize,&got));
        EXPECT(V_UI4(&got)==(allowP ? SUNXI_VE_ENC_GOP_MAX : 1u));
        TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_UnconstrainedVBR));
        VARIANT mode{};
        TRY(api->GetValue(&CODECAPI_AVEncCommonRateControlMode,&mode));
        EXPECT(V_UI4(&mode)==eAVEncCommonRateControlMode_UnconstrainedVBR);
        TRY(api->SetAllDefaults());
        ComPtr<IMFMediaType> restored;
        TRY(m->GetOutputCurrentType(0,&restored));
        EXPECT(!MFGetAttributeUINT32(restored.Get(),MF_MT_AVG_BITRATE,0));
        TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,bps));
        TRY(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,gop));
        TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR));
        EXPECT(FAILED(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,1)));
        EXPECT(FAILED(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,99)));
        TRY(CheckCodec(api.Get(),bps,gop));
    }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IMFDXGIDeviceManager> mgr;
    ComPtr<ID3D11Texture2D> image;
    if (dx) {
        UINT token = 0;
        D3D_FEATURE_LEVEL feature;
        TRY(D3D11CreateDevice(nullptr,warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | (texture ? D3D11_CREATE_DEVICE_VIDEO_SUPPORT : 0),nullptr,0,D3D11_SDK_VERSION,&device,&feature,&ctx));
        printf("D3D11 driver=%s level=%x\n",warp?"warp":"hardware",feature);
        if (!warp) EXPECT(GetModuleHandleW(SunxiVeGpuUmd) != nullptr);
        TRY(MFCreateDXGIDeviceManager(&token,&mgr));
        TRY(mgr->ResetDevice(device.Get(),token));
        TRY(m->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,(ULONG_PTR)mgr.Get()));
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = texW; desc.Height = texH; desc.MipLevels = 1; desc.ArraySize = 2;
        desc.SampleDesc.Count = 1; desc.Format = DXGI_FORMAT_NV12; desc.Usage = D3D11_USAGE_DEFAULT;
        if (texture) desc.BindFlags=D3D11_BIND_VIDEO_ENCODER;
        if (mapTexture) {
            desc.ArraySize=1;
            desc.Usage=D3D11_USAGE_DYNAMIC;
            desc.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
            upload.ctx=ctx;
            for (auto &slot:upload.images) TRY(device->CreateTexture2D(&desc,nullptr,&slot));
        } else TRY(device->CreateTexture2D(&desc,nullptr,&image));
    }
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    if (api) {
        EXPECT(api->IsModifiable(&CODECAPI_AVEncCommonMeanBitRate)==S_OK);
        EXPECT(FAILED(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,1)));
        EXPECT(api->IsModifiable(&CODECAPI_AVEncMPVGOPSize)==S_OK);
    }
    TRY(WaitFor(events.Get(),METransformNeedInput));
    if (hold) {
        ComPtr<IMFMediaBuffer> a,b,c;
        UINT stride,uv;
        TRY(mapped->AcquireInput(&a,&stride,&uv));
        TRY(mapped->AcquireInput(&b,&stride,&uv));
        EXPECT(mapped->AcquireInput(&c,&stride,&uv)==MF_E_NOTACCEPTING);
        ComPtr<IMFSample> wrong;
        TRY(MFCreateSample(&wrong));
        TRY(wrong->AddBuffer(b.Get()));
        EXPECT(m->ProcessInput(0,wrong.Get(),0)==E_INVALIDARG);
    }
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    const DWORD length = w*h*3/2;
    const DWORD texBytes = texW*texH*3/2;
    const bool cpuInput = !dx && !dma;
    std::unique_ptr<BYTE[]> data(dx && !mapTexture ? new BYTE[texBytes] : nullptr);
    ComPtr<IMFMediaBuffer> cpuBuffer, chroma;
    // Only the hold test snapshots bytes. Keep the first slot pinned
    // while the encoder repeatedly reuses the second one.
    struct Retained {
        ComPtr<IMFMediaBuffer> buffer;
        std::unique_ptr<BYTE[]> snapshot;
        DWORD length=0;
        HRESULT Keep(IMFMediaBuffer *b,const BYTE *src,DWORD n) {
            EXPECT(!buffer && n);
            snapshot.reset(new(std::nothrow) BYTE[n]);
            if (!snapshot) return E_OUTOFMEMORY;
            memcpy(snapshot.get(),src,n);
            length=n;
            buffer=b;
            return S_OK;
        }
        HRESULT Verify() const {
            BYTE *ptr;
            DWORD n;
            TRY(buffer->Lock(&ptr,nullptr,&n));
            const bool same=n==length && !memcmp(ptr,snapshot.get(),length);
            TRY(buffer->Unlock());
            EXPECT(same);
            return S_OK;
        }
    } held, second;
    std::unique_ptr<FILE,int(*)(FILE*)> src(_fsopen(args[3],"rb",_SH_DENYWR),fclose);
    EXPECT(src);
    std::unique_ptr<FILE,int(*)(FILE*)> dst(_fsopen(args[4],"wb",_SH_DENYWR),fclose);
    EXPECT(dst);
    const auto fileSize = _filelengthi64(_fileno(src.get()));
    EXPECT(fileSize>0 && fileSize%length==0);
    const auto clipFrames=UINT64(fileSize/length);
    EXPECT(clipFrames<=UINT_MAX/repeat);
    if (change.quality) {
        EXPECT(jpeg && change.qualityIndex<clipFrames*repeat);
        TRY(m.As(&api));
        EXPECT(api->IsModifiable(&CODECAPI_AVEncCommonQuality)==S_OK);
    }
    if (forceAt!=UINT_MAX || change.bps || change.spacing || change.modeIndex!=UINT_MAX) {
        if (change.modeIndex!=UINT_MAX) EXPECT(change.modeIndex<clipFrames*repeat);
        if (change.spacing) EXPECT(change.gopIndex<clipFrames*repeat);
        if (forceAt!=UINT_MAX) EXPECT(forceAt<clipFrames*repeat);
        if (change.bps) EXPECT(change.index<clipFrames*repeat);
        if (!api) TRY(m.As(&api));
    }
    ComPtr<IMediaEventEx> keyEvents;
    if (forceAt!=UINT_MAX) {
        HRESULT hr=api->QueryInterface(IID_IMediaEventEx,reinterpret_cast<void **>(keyEvents.GetAddressOf()));
        if (hr!=E_NOINTERFACE) {
            TRY(hr);
            TRY(api->RegisterForEvent(&CODECAPI_AVEncVideoForceKeyFrame,42));
        }
    }
    auto checkKeyEvent=[&](bool expected)->HRESULT {
        if (!keyEvents) return S_OK; // older system MFTs have no event API
        LONG code;
        LONG_PTR user,data;
        HRESULT hr=keyEvents->GetEvent(&code,&user,&data,0);
        if (!expected) { EXPECT(hr==E_ABORT); return S_OK; }
        TRY(hr);
        EXPECT(code==EC_CODECAPI_EVENT && user==42 && data);
        auto *packet=reinterpret_cast<const CodecAPIEventData *>(data);
        EXPECT(packet->guid==CODECAPI_AVEncVideoForceKeyFrame && !packet->dataLength);
        return keyEvents->FreeEventParams(code,user,data);
    };
    const auto totalFrames=clipFrames*repeat;
    const HANDLE inputFile=reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(src.get())));
    const HANDLE outputFile=reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(dst.get())));
    UINT64 reads=0;
    auto startFrame=[&]() -> HRESULT {
        if (reads && reads%clipFrames==0) {
            if (dma || mapTexture || cpuInput) {
                LARGE_INTEGER zero{};
                EXPECT(SetFilePointerEx(inputFile,zero,nullptr,FILE_BEGIN));
            } else EXPECT(!_fseeki64(src.get(),0,SEEK_SET));
        }
        ++reads;
        return S_OK;
    };
    // WRITE_DISCARD mappings may be write-combined. Build padded rows in
    // ordinary memory to avoid reading from the destination texture.
    BYTE edge[(SUNXI_VE_ENC_MAX_WIDTH+15u)&~15u];
    auto readTexture=[&]() -> HRESULT {
        TRY(startFrame());
        const UINT pitch=upload.view.RowPitch;
        EXPECT(upload.pending && pitch>=texW);
        BYTE *base=static_cast<BYTE *>(upload.view.pData);
        for (UINT plane=0;plane<2;++plane) {
            BYTE *dst=base+(plane ? pitch*texH : 0);
            const UINT rows=h>>plane,unit=1u<<plane;
            const UINT paddedRows=texH>>plane;
            const UINT directRows=w==texW ? rows-UINT(paddedRows!=rows) : 0;
            DWORD got=0;
            if (directRows && pitch==w) {
                EXPECT(ReadFile(inputFile,dst,directRows*w,&got,nullptr) && got==directRows*w);
            } else {
                for (UINT y=0;y<directRows;++y)
                    EXPECT(ReadFile(inputFile,dst+y*pitch,w,&got,nullptr) && got==w);
            }
            for (UINT y=directRows;y<paddedRows;++y) {
                if (y<rows) {
                    EXPECT(ReadFile(inputFile,edge,w,&got,nullptr) && got==w);
                    for (UINT x=w;x<texW;++x) edge[x]=edge[x-unit];
                }
                memcpy(dst+y*pitch,edge,texW);
            }
        }
        return S_OK;
    };
    auto fill=[&](IMFMediaBuffer *pixels,UINT stride,UINT uv) -> HRESULT {
        TRY(startFrame());
        BYTE *p;
        DWORD cap;
        TRY(pixels->Lock(&p,&cap,nullptr));
        EXPECT(stride>=w && uv>=stride*h && cap>=uv+stride*(h/2));
        MEMORY_BASIC_INFORMATION info{};
        EXPECT(VirtualQuery(p,&info,sizeof(info)) && (info.Protect&255)==PAGE_READWRITE);
        size_t got=0;
        for (UINT plane=0;plane<2;++plane) {
            BYTE *base=p+(plane?uv:0);
            const UINT rows=h>>plane;
            const DWORD chunk = stride==w ? rows*w : w;
            for (UINT y=0;y<rows;y+=(stride==w ? rows : 1)) {
                DWORD bytesRead;
                if (!ReadFile(inputFile,base+stride*y,chunk,&bytesRead,nullptr) || bytesRead!=chunk) break;
                got+=bytesRead;
            }
        }
        TRY(pixels->Unlock());
        EXPECT(got==length);
        TRY(pixels->SetCurrentLength(cap));
        return S_OK;
    };
    ComPtr<IMFMediaBuffer> next, deferred, blocked;
    FramePacer pacer;
    auto cbrAt=[&](UINT index) { return index>=change.modeIndex ? change.nextCbr : cbr; };
    UINT writes=0;
    auto writeStream=[&](IMFMediaBuffer *buffer) -> HRESULT {
        TRY(pacer.Wait(clock));
        DWORD n,written=0;
        BYTE *p;
        TRY(buffer->Lock(&p,nullptr,&n));
        const bool fixed=cbrAt(writes++);
        bool ok=(jpeg ? JpegFrame(p,n) : PicturePrefix(p,n,hevc,fixed,true) || PicturePrefix(p,n,hevc,fixed,false)) &&
                WriteFile(outputFile,p,n,&written,nullptr) && written==n;
        TRY(buffer->Unlock());
        EXPECT(ok);
        return S_OK;
    };
    UINT nextStride=0,nextUv=0;
    UINT frames = 0;
    ULONGLONG bytes = 0, sent = 0;
    LARGE_INTEGER start,finish,freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    LARGE_INTEGER intervalStart=start;
    SunxiVeTiming sum{},first{};
    LONGLONG prepareTicks=0;
    TRY(pacer.Start(clock));
    while (true) {
        TRY(WaitFor(events.Get(),METransformNeedInput));
        if (frames==totalFrames) break;
        LARGE_INTEGER prepare{}, prepared{};
        if (timing) QueryPerformanceCounter(&prepare);
        if (dx && !mapTexture) {
            TRY(startFrame());
            size_t got = fread(data.get(),1,length,src.get());
            EXPECT(got == length);
        }
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> pixels;
        TRY(MFCreateSample(&sample));
        if (dma) {
            UINT stride,uv;
            if (held.buffer && second.buffer && frames==2) {
                EXPECT(mapped->AcquireInput(&pixels,&stride,&uv)==MF_E_NOTACCEPTING);
                TRY(held.Verify());
                TRY(second.Verify());
                second.buffer.Reset();
            }
            if (next) {
                pixels.Attach(next.Detach());
            } else {
                TRY(mapped->AcquireInput(&pixels,&stride,&uv));
                TRY(fill(pixels.Get(),stride,uv));
            }
            if (!hold && frames+1<totalFrames) {
                TRY(mapped->AcquireInput(&next,&nextStride,&nextUv));
            }
        } else if (mapTexture) {
            if (!frames) {
                TRY(upload.Map(0));
                TRY(readTexture());
            }
            EXPECT(upload.pending==upload.images[frames&1].Get());
            upload.Unmap();
            TRY(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),upload.images[frames&1].Get(),0,FALSE,&pixels));
            if (frames+1<totalFrames) TRY(upload.Map((frames+1)&1));
        } else if (dx) {
            if (texture && (texW!=w || texH!=h)) {
                // Expand the raw file in place, from the last chroma row
                // backwards, before the producer uploads the texture.
                for (UINT plane=2;plane-->0;) {
                    const UINT rows=h>>plane, unit=1u<<plane;
                    BYTE *srcPlane=data.get()+(plane ? w*h : 0);
                    BYTE *dstPlane=data.get()+(plane ? texW*texH : 0);
                    for (UINT y=rows;y-->0;) {
                        BYTE *row=dstPlane+texW*y;
                        memmove(row,srcPlane+w*y,w);
                        for (UINT x=w;x<texW;++x) row[x]=row[x-unit];
                    }
                    for (UINT y=rows;y<(texH>>plane);++y)
                        memcpy(dstPlane+texW*y,dstPlane+texW*(rows-1),texW);
                }
            }
            ctx->UpdateSubresource(image.Get(),1,nullptr,data.get(),texW,texBytes);
            TRY(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),image.Get(),1,FALSE,&pixels));
        } else {
            // The VE2 transform drops the current input before signalling
            // HaveOutput. The next iteration can refill the same buffer.
            TRY(startFrame());
            auto readPlane = [&](ComPtr<IMFMediaBuffer> &buffer,DWORD size) -> HRESULT {
                if (!buffer) TRY(MFCreateMemoryBuffer(size,&buffer));
                BYTE *p;
                TRY(buffer->Lock(&p,nullptr,nullptr));
                DWORD got=0;
                const BOOL read=ReadFile(inputFile,p,size,&got,nullptr);
                TRY(buffer->Unlock());
                EXPECT(read && got==size);
                return buffer->SetCurrentLength(size);
            };
            TRY(readPlane(cpuBuffer,split ? w*h : length));
            if (split) TRY(readPlane(chroma,w*h/2));
            pixels=cpuBuffer;
        }
        TRY(sample->AddBuffer(pixels.Get()));
        if (split) TRY(sample->AddBuffer(chroma.Get()));
        const LONGLONG pts=clock.Time(frames);
        const LONGLONG sampleDuration=clock.Time(UINT64(frames)+1)-pts;
        TRY(sample->SetSampleTime(pts));
        TRY(sample->SetSampleDuration(sampleDuration));
        if (!frames) TRY(sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE));
        if (timing) {
            QueryPerformanceCounter(&prepared);
            prepareTicks+=prepared.QuadPart-prepare.QuadPart;
        }
        if (frames==forceAt) {
            TRY(SetCodec(api.Get(),CODECAPI_AVEncVideoForceKeyFrame,1));
            TRY(checkKeyEvent(true));
        }
        if (blocked) {
            EXPECT(m->ProcessInput(0,sample.Get(),0)==MF_E_NOTACCEPTING);
            TRY(checkKeyEvent(false));
            blocked.Reset();
        }
        TRY(m->ProcessInput(0,sample.Get(),0));
        // Immediately race the async worker. This accepted sample must
        // always use the previous setting, even on the DMA lookahead path.
        if (change.quality && frames+1==change.qualityIndex) {
            TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonQuality,change.quality));
            VARIANT actual{};
            TRY(api->GetValue(&CODECAPI_AVEncCommonQuality,&actual));
            EXPECT(V_VT(&actual)==VT_UI4 && V_UI4(&actual)==change.quality);
            printf("MJPEG quality=%u from frame %u\n",change.quality,change.qualityIndex);
        }
        if (change.modeIndex!=UINT_MAX && frames+1==change.modeIndex) {
            const UINT mode=change.nextCbr ? eAVEncCommonRateControlMode_CBR : eAVEncCommonRateControlMode_UnconstrainedVBR;
            TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,mode));
            VARIANT actual{};
            TRY(api->GetValue(&CODECAPI_AVEncCommonRateControlMode,&actual));
            EXPECT(V_VT(&actual)==VT_UI4 && V_UI4(&actual)==mode);
        }
        if (change.bps && frames+1==change.index) {
            TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,change.bps));
            ComPtr<IMFMediaType> updated;
            TRY(m->GetOutputCurrentType(0,&updated));
            EXPECT(MFGetAttributeUINT32(updated.Get(),MF_MT_AVG_BITRATE,0)==change.bps);
        }
        if (change.spacing && frames+1==change.gopIndex) {
            TRY(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,change.spacing));
            ComPtr<IMFMediaType> updated;
            TRY(m->GetOutputCurrentType(0,&updated));
            EXPECT(MFGetAttributeUINT32(updated.Get(),MF_MT_MAX_KEYFRAME_SPACING,0)==change.spacing);
        }
        if (frames==forceAt) {
            TRY(checkKeyEvent(true));
            TRY(checkKeyEvent(false));
            if (keyEvents) {
                TRY(api->UnregisterForEvent(&CODECAPI_AVEncVideoForceKeyFrame));
                puts("PASS force-IDR request and input acceptance events");
            }
            VARIANT v{};
            TRY(api->GetValue(&CODECAPI_AVEncVideoForceKeyFrame,&v));
            EXPECT(V_VT(&v)==VT_UI4 && V_UI4(&v)==0);
        }
        // Only touch the mapped memory while the worker owns the context.
        if (upload.pending) TRY(readTexture());
        // The worker can submit the current slot while this thread fills the other one.
        if (deferred) {
            TRY(writeStream(deferred.Get()));
            if (frames==1 && next) blocked=deferred;
            deferred.Reset();
        }
        if (next) TRY(fill(next.Get(),nextStride,nextUv));
        if (!frames) EXPECT(m->ProcessInput(0,sample.Get(),0) == MF_E_NOTACCEPTING);
        if (!frames) TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_MARKER,0x3137));
        TRY(WaitFor(events.Get(),METransformHaveOutput));
        DWORD status;
        MFT_OUTPUT_DATA_BUFFER o{};
        TRY(m->ProcessOutput(0,1,&o,&status));
        ComPtr<IMFSample> coded;
        coded.Attach(o.pSample);
        EXPECT(coded && !o.pEvents && !status);
        if (split) {
            DWORD parts=0;
            TRY(sample->GetBufferCount(&parts));
            EXPECT(parts==2);
        }
        if (timing) {
            UINT32 written=0;
            SunxiVeTiming t{};
            TRY(coded->GetBlob(SUNXI_VE_TIMING,reinterpret_cast<BYTE *>(&t),sizeof(t),&written));
            EXPECT(written==sizeof(t));
            if (!frames) first=t;
            else {
                sum.select+=t.select; sum.upload+=t.upload;
                sum.submit+=t.submit; sum.output+=t.output;
            }
        }
        LONGLONG timestamp, duration;
        TRY(coded->GetSampleTime(&timestamp));
        TRY(coded->GetSampleDuration(&duration));
        EXPECT(timestamp==pts && duration==sampleDuration);
        const bool fixed=cbrAt(frames);
        const bool modeChanged=fixed!=cbr;
        const bool newBudget=frames>=change.index && change.bps!=bps && cbrAt(change.index);
        UINT origin=frames>=forceAt ? forceAt : 0;
        if (modeChanged && change.modeIndex>origin) origin=change.modeIndex;
        if (newBudget && change.index>origin) origin=change.index;
        const bool newGop=frames>=change.gopIndex && change.spacing!=gop;
        if (newGop && change.gopIndex>origin) origin=change.gopIndex;
        const bool key=(frames-origin)%(newGop ? change.spacing : gop)==0;
        EXPECT(MFGetAttributeUINT32(coded.Get(), MFSampleExtension_CleanPoint, 2)==UINT32(key));
        if (!frames) {
            EXPECT(MFGetAttributeUINT32(coded.Get(), MFSampleExtension_Discontinuity, FALSE));
            TRY(WaitFor(events.Get(),METransformMarker));
        } else EXPECT(!MFGetAttributeUINT32(coded.Get(),MFSampleExtension_Discontinuity,FALSE));
        ComPtr<IMFMediaBuffer> payload;
        TRY(coded->GetBufferByIndex(0,&payload));
        DWORD n;
        BYTE *p;
        TRY(payload->Lock(&p,nullptr,&n));
        EXPECT(jpeg ? JpegFrame(p,n) : PicturePrefix(p,n,hevc,fixed,key));
        if (dma || texture || mappedUpload) {
            MEMORY_BASIC_INFORMATION info{};
            EXPECT(VirtualQuery(p,&info,sizeof(info)) && (info.Protect&255)==PAGE_READONLY);
            if (hold && (!frames || frames==1 || frames+1==totalFrames)) {
                const HRESULT keep=(frames ? second : held).Keep(payload.Get(),p,n);
                if (FAILED(keep)) { payload->Unlock(); return keep; }
            }
        }
        TRY(payload->Unlock());
        if (fixed) {
            UINT startIndex=modeChanged ? change.modeIndex : 0;
            if (newBudget && change.index>startIndex) startIndex=change.index;
            const UINT rate=frames>=change.index ? change.bps : bps;
            const UINT64 offset=frames-startIndex;
            // The size of a picture is free. The stream may be at most
            // 0.4 s of data ahead of or behind the constant rate.
            if (!offset) sent=0;
            sent+=n;
            const LONGLONG debt=LONGLONG(sent)-LONGLONG(clock.Bytes(offset+1,rate));
            const LONGLONG reserve=LONGLONG(rate)/20+2;
            EXPECT(debt<=reserve && debt>=-reserve);
        }
        // The texture path also has two output slots. Hold at most one
        // read-only result so file I/O overlaps the next encode. Keep
        // the final write and paced texture output synchronous.
        if (next || (mapTexture && !clock.paced && frames+1<totalFrames)) deferred=payload;
        else TRY(writeStream(payload.Get()));
        bytes += n;
        ++frames;
        if (repeat>1 && !(frames%300)) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            printf("frames=%u last 300 %.2f fps\n",frames,300.0*freq.QuadPart/(now.QuadPart-intervalStart.QuadPart));
            intervalStart=now;
        }
    }
    EXPECT(!deferred && reads==totalFrames && frames==totalFrames && writes==frames && !fflush(dst.get()));
    EXPECT(!clock.paced || pacer.count==frames);
    pacer.Report(clock);
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,0));
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0));
    TRY(WaitFor(events.Get(),METransformDrainComplete));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING,0));
    TRY(stop->Shutdown());
    MFSHUTDOWN_STATUS done;
    TRY(stop->GetShutdownStatus(&done));
    EXPECT(done == MFSHUTDOWN_COMPLETED);
    if (hold) {
        EXPECT(held.buffer && (totalFrames==1 || second.buffer));
        TRY(held.Verify());
        if (second.buffer) TRY(second.Verify());
        puts("PASS retained DMA output bytes across slot reuse and shutdown");
    }
    QueryPerformanceCounter(&finish);
    double seconds=double(finish.QuadPart-start.QuadPart)/freq.QuadPart;
    if (timing) {
        auto printTime=[&](const char *part,SunxiVeTiming t,UINT count) {
            const double scale=1e6/freq.QuadPart/count;
            printf("MFT %s n=%u select=%.1f upload=%.1f submit=%.1f output=%.1f us/frame\n",
                   part,count,t.select*scale,t.upload*scale,t.submit*scale,t.output*scale);
        };
        printf("caller prepare=%.1f us/frame (excludes overlapped prefetch)\n",1e6*prepareTicks/freq.QuadPart/frames);
        printTime("first",first,1);
        if (frames>1) printTime("steady",sum,frames-1);
    }
    printf("PASS %ux%u profile=%u frames=%u bytes=%llu elapsed=%.1f ms %.2f fps\n",w,h,profile,frames,bytes,seconds*1000,frames/seconds);
    return S_OK;
}
static HRESULT CheckEvents(IClassFactory *factory,bool hevc,bool jpeg)
{
    ComPtr<IMFTransform> m;
    TRY(Activate(factory,&m,hevc,jpeg));
    ComPtr<IMFAttributes> attrs;
    TRY(m->GetAttributes(&attrs));
    TRY(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE));
    ComPtr<ICodecAPI> api;
    ComPtr<IMediaEventEx> events;
    ComPtr<IMediaEvent> basic;
    ComPtr<IMFMediaEventGenerator> mf;
    ComPtr<IMFShutdown> stop;
    ComPtr<IUnknown> a,b;
    TRY(m.As(&api));
    TRY(api->QueryInterface(IID_IMediaEventEx,reinterpret_cast<void **>(events.GetAddressOf())));
    TRY(events->QueryInterface(IID_IMediaEvent,reinterpret_cast<void **>(basic.GetAddressOf())));
    TRY(m.As(&mf));
    TRY(m.As(&stop));
    TRY(m.As(&a));
    TRY(basic.As(&b));
    EXPECT(a.Get()==b.Get());
    OAEVENT wait=0;
    TRY(basic->GetEventHandle(&wait));
    HANDLE signal=reinterpret_cast<HANDLE>(wait);
    const GUID &list=CODECAPI_CHANGELISTS, &quality=CODECAPI_AVEncCommonQuality;
    const GUID &mode=CODECAPI_AVEncCommonRateControlMode, &rate=CODECAPI_AVEncCommonMeanBitRate;
    const GUID &force=CODECAPI_AVEncVideoForceKeyFrame, &gop=CODECAPI_AVEncMPVGOPSize;
    const LONG_PTR cookie=reinterpret_cast<LONG_PTR>(m.Get());
    LONG code=0;
    LONG_PTR user=0,payload=0;
    auto empty=[&]() {
        return WaitForSingleObject(signal,0)==WAIT_TIMEOUT &&
               events->GetEvent(&code,&user,&payload,0)==E_ABORT;
    };
    auto read=[&](REFGUID key,LONG_PTR tag,std::initializer_list<GUID> keys)->HRESULT {
        EXPECT(WaitForSingleObject(signal,0)==WAIT_OBJECT_0);
        TRY(events->GetEvent(&code,&user,&payload,100));
        EXPECT(code==EC_CODECAPI_EVENT && user==tag && payload);
        auto *data=reinterpret_cast<const CodecAPIEventData *>(payload);
        EXPECT(data->guid==key && data->dataLength==keys.size()*sizeof(GUID));
        EXPECT(!data->reserved[0] && !data->reserved[1] && !data->reserved[2]);
        auto *next=reinterpret_cast<const GUID *>(data+1);
        for (const auto &k:keys) EXPECT(*next++==k);
        EXPECT(events->FreeEventParams(code,user,1)==E_INVALIDARG);
        TRY(events->FreeEventParams(code,user,payload));
        EXPECT(events->FreeEventParams(code,user,payload)==E_INVALIDARG);
        return S_OK;
    };
    EXPECT(empty() && events->GetEvent(&code,&user,&payload,5)==E_ABORT);
    EXPECT(api->RegisterForEvent(nullptr,0)==E_POINTER);
    EXPECT(api->RegisterForEvent(&GUID_NULL,0)==E_NOTIMPL);
    TRY(api->RegisterForEvent(&list,cookie));
    TRY(api->RegisterForEvent(&quality,-1));
    TRY(SetCodec(api.Get(),quality,82));
    TRY(api->RegisterForEvent(&quality,7)); // retire pending old cookie only
    TRY(read(list,cookie,{quality}));
    TRY(SetCodec(api.Get(),quality,83));
    TRY(read(quality,7,{}));
    TRY(read(list,cookie,{quality}));
    TRY(SetCodec(api.Get(),quality,83));
    EXPECT(SetCodec(api.Get(),quality,101)==E_INVALIDARG && empty());
    TRY(api->UnregisterForEvent(&quality));
    TRY(SetCodec(api.Get(),force,1));
    TRY(read(list,cookie,{force}));
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    TRY(read(list,cookie,{force}));
    TRY(SetCodec(api.Get(),rate,1200000));
    TRY(SetCodec(api.Get(),gop,3));
    TRY(read(list,cookie,{rate}));
    TRY(read(list,cookie,{gop}));
    ComPtr<IStream> saved;
    TRY(CreateStreamOnHGlobal(nullptr,TRUE,&saved));
    TRY(api->GetAllSettings(saved.Get()));
    TRY(api->SetAllDefaults());
    TRY(read(list,cookie,{rate,gop,quality}));
    EXPECT(api->SetAllSettings(saved.Get())==STG_E_READFAULT && empty());
    TRY(saved->Seek({},STREAM_SEEK_SET,nullptr));
    TRY(api->SetAllSettings(saved.Get()));
    TRY(read(list,cookie,{rate,gop,quality}));
    TRY(api->SetAllDefaults());
    TRY(read(list,cookie,{rate,gop,quality}));

    ComPtr<IMFMediaType> output;
    TRY(m->GetOutputAvailableType(0,jpeg ? 2 : hevc ? 1 : 0,&output));
    TRY(MFSetAttributeSize(output.Get(),MF_MT_FRAME_SIZE,320,240));
    if (!jpeg) {
        TRY(output->SetUINT32(MF_MT_MPEG2_PROFILE,hevc ? 1 : 77));
        TRY(output->SetUINT32(MF_MT_AVG_BITRATE,1000000));
    }
    TRY(m->SetOutputType(0,output.Get(),MFT_SET_TYPE_TEST_ONLY));
    EXPECT(empty());
    TRY(m->SetOutputType(0,output.Get(),0));
    if (jpeg) TRY(read(list,cookie,{mode,gop}));
    else {
        TRY(read(list,cookie,{rate,quality}));
        TRY(api->RegisterForEvent(&rate,13));
        TRY(SetCodec(api.Get(),mode,eAVEncCommonRateControlMode_CBR));
        TRY(read(rate,13,{}));
        TRY(read(list,cookie,{mode,rate}));
        EXPECT(FAILED(SetCodec(api.Get(),rate,1)) && empty());
        TRY(api->UnregisterForEvent(&rate));
        TRY(api->SetAllDefaults());
        TRY(read(list,cookie,{mode,rate}));

        // Exercise the actual asynchronous input/worker boundary. A missing
        // timestamp fails in the worker before opening the hardware device.
        ComPtr<IMFMediaType> input;
        TRY(m->GetInputAvailableType(0,0,&input));
        TRY(m->SetInputType(0,input.Get(),0));
        TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
        TRY(WaitFor(mf.Get(),METransformNeedInput));
        ComPtr<IMFSample> sample;
        TRY(MFCreateSample(&sample));
        TRY(SetCodec(api.Get(),force,1));
        TRY(read(list,cookie,{force}));
        EXPECT(m->ProcessInput(0,sample.Get(),1)==E_INVALIDARG && empty());
        VARIANT value{};
        TRY(api->GetValue(&force,&value));
        EXPECT(V_UI4(&value)==1);
        TRY(m->ProcessInput(0,sample.Get(),0));
        TRY(read(list,cookie,{force}));
        TRY(api->GetValue(&force,&value));
        EXPECT(!V_UI4(&value));
        TRY(WaitFor(mf.Get(),MEError,MF_E_NO_SAMPLE_TIMESTAMP));
        EXPECT(empty());
        TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
        TRY(WaitFor(mf.Get(),METransformNeedInput));
        TRY(SetCodec(api.Get(),force,1));
        TRY(read(list,cookie,{force}));
        TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0));
        TRY(WaitFor(mf.Get(),METransformDrainComplete));
        TRY(read(list,cookie,{force}));
        TRY(m->SetInputType(0,nullptr,0));
    }
    TRY(m->SetOutputType(0,nullptr,0));
    if (jpeg) TRY(read(list,cookie,{mode,gop}));
    else TRY(read(list,cookie,{rate,quality}));
    EXPECT(empty());

    // Saturate the unread queue, then the independent client packet pool.
    for (UINT i=0;i<100;++i) TRY(SetCodec(api.Get(),quality,90+i%2));
    TRY(SetCodec(api.Get(),force,1));
    LONG_PTR held[64]{};
    for (UINT i=0;i<64;++i) {
        TRY(events->GetEvent(&code,&user,&held[i],0));
        EXPECT(code==EC_CODECAPI_EVENT && user==cookie);
    }
    EXPECT(empty());
    TRY(SetCodec(api.Get(),force,0));
    EXPECT(events->GetEvent(&code,&user,&payload,0)==E_OUTOFMEMORY);
    for (UINT i=0;i<64;++i) {
        auto *data=reinterpret_cast<const CodecAPIEventData *>(held[i]);
        EXPECT(data->guid==list && data->dataLength==(i==63 ? 2 : 1)*sizeof(GUID));
        auto *keys=reinterpret_cast<const GUID *>(data+1);
        EXPECT(keys[0]==quality && (i!=63 || keys[1]==force));
        if (i) TRY(events->FreeEventParams(EC_CODECAPI_EVENT,cookie,held[i]));
    }
    TRY(read(list,cookie,{force}));
    TRY(api->UnregisterForEvent(&list));
    TRY(SetCodec(api.Get(),quality,80));
    EXPECT(empty());
    ComPtr<IMFMediaEvent> stray;
    EXPECT(mf->GetEvent(MF_EVENT_FLAG_NO_WAIT,&stray)==MF_E_NO_EVENTS_AVAILABLE);
    HRESULT wake=E_FAIL;
    std::thread waiter([&]() {
        LONG c;
        LONG_PTR u,p;
        wake=events->GetEvent(&c,&u,&p,3000);
    });
    Sleep(20);
    HRESULT shutdown=stop->Shutdown();
    waiter.join();
    TRY(shutdown);
    EXPECT(wake==MF_E_SHUTDOWN && api->RegisterForEvent(&list,0)==MF_E_SHUTDOWN);
    TRY(events->FreeEventParams(EC_CODECAPI_EVENT,cookie,held[0]));
    puts("PASS ICodecAPI property + list events, cookies, ranges, 64 leases, MF isolation and shutdown");
    return S_OK;
}

// Negotiate formats without opening a stream or submitting pictures.
static HRESULT CheckSettings(IMFTransform *m)
{
    ComPtr<ICodecAPI> api;
    TRY(m->QueryInterface(IID_PPV_ARGS(&api)));
    ComPtr<IStream> saved;
    TRY(CreateStreamOnHGlobal(nullptr,TRUE,&saved));
    const auto &quality=CODECAPI_AVEncCommonQuality;
    const auto &rate=CODECAPI_AVEncCommonMeanBitRate;
    const auto &gop=CODECAPI_AVEncMPVGOPSize;
    VARIANT v{};
    V_VT(&v)=VT_UI4;
    V_UI4(&v)=92;
    GUID *list=nullptr;
    ULONG count=0;
    TRY(api->SetValueWithNotify(&quality,&v,&list,&count));
    EXPECT(count==1 && list && list[0]==quality);
    CoTaskMemFree(list);
    list=nullptr;
    TRY(api->SetValueWithNotify(&quality,&v,&list,&count));
    EXPECT(!list && !count);
    V_UI4(&v)=0;
    EXPECT(api->SetValueWithNotify(&quality,&v,&list,&count)==E_INVALIDARG && !list && !count);
    TRY(SetCodec(api.Get(),rate,1200000));
    TRY(SetCodec(api.Get(),gop,6));
    TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR));
    TRY(api->GetAllSettings(saved.Get()));
    TRY(api->SetAllDefaults());
    TRY(saved->Seek({},STREAM_SEEK_SET,nullptr));
    TRY(api->SetAllSettings(saved.Get()));
    TRY(CheckCodec(api.Get(),1200000,6));
    TRY(api->SetAllDefaultsWithNotify(&list,&count));
    EXPECT(count==4 && list);
    CoTaskMemFree(list);
    list=nullptr;
    // No data remains at the end of the stream. A short read is atomic.
    EXPECT(api->SetAllSettingsWithNotify(saved.Get(),&list,&count)==STG_E_READFAULT && !list && !count);
    TRY(api->GetValue(&quality,&v));
    EXPECT(V_UI4(&v)==80);
    TRY(saved->Seek({},STREAM_SEEK_SET,nullptr));
    TRY(api->SetAllSettingsWithNotify(saved.Get(),&list,&count));
    EXPECT(count==4 && list);
    CoTaskMemFree(list);
    list=nullptr;
    TRY(CheckCodec(api.Get(),1200000,6));
    TRY(api->GetValue(&quality,&v));
    EXPECT(V_UI4(&v)==92);
    LARGE_INTEGER off{};
    off.QuadPart=16;
    TRY(saved->Seek(off,STREAM_SEEK_SET,nullptr));
    UINT32 bad=31;
    TRY(saved->Write(&bad,sizeof(bad),nullptr));
    TRY(saved->Seek({},STREAM_SEEK_SET,nullptr));
    EXPECT(api->SetAllSettings(saved.Get())==E_INVALIDARG);
    TRY(CheckCodec(api.Get(),1200000,6));
    TRY(saved->Seek({},STREAM_SEEK_SET,nullptr));
    TRY(saved->Write(&bad,sizeof(bad),nullptr));
    TRY(saved->Seek({},STREAM_SEEK_SET,nullptr));
    EXPECT(api->SetAllSettings(saved.Get())==STG_E_INVALIDHEADER);
    TRY(CheckCodec(api.Get(),1200000,6));
    TRY(api->SetAllDefaults());
    puts("PASS ICodecAPI change lists, settings round-trip, short and invalid streams");
    return S_OK;
}

static HRESULT CheckJpegTypes(IClassFactory *factory)
{
    ComPtr<IMFTransform> m;
    TRY(Activate(factory,&m,false,true));
    TRY(CheckSettings(m.Get()));
    ComPtr<IMFAttributes> attrs;
    TRY(m->GetAttributes(&attrs));
    TRY(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE));
    ComPtr<IMFMediaType> input,output;
    TRY(m->GetInputAvailableType(0,0,&input));
    TRY(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,3840,2160));
    TRY(m->SetInputType(0,input.Get(),0));
    TRY(m->GetOutputAvailableType(0,2,&output));
    GUID subtype{};
    TRY(output->GetGUID(MF_MT_SUBTYPE,&subtype));
    EXPECT(subtype==MFVideoFormat_MJPG && MFGetAttributeUINT32(output.Get(),MF_MT_ALL_SAMPLES_INDEPENDENT,FALSE));
    TRY(output->SetUINT32(SUNXI_VE_VUI_TIMING,TRUE));
    EXPECT(m->SetOutputType(0,output.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
    TRY(output->DeleteItem(SUNXI_VE_VUI_TIMING));
    for (auto key:{MF_MT_MAX_KEYFRAME_SPACING, MF_MT_MPEG2_PROFILE, MF_MT_AVG_BITRATE, SUNXI_VE_RATE_CONTROL_MODE}) {
        TRY(output->SetUINT32(key,2));
        EXPECT(m->SetOutputType(0,output.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
        TRY(output->DeleteItem(key));
    }
    TRY(m->SetOutputType(0,output.Get(),0));
    TRY(input->SetUINT32(SUNXI_VE_DIRECT_TEXTURE,TRUE));
    TRY(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY));
    TRY(input->SetUINT32(SUNXI_VE_MAPPED_UPLOAD,TRUE));
    EXPECT(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
    TRY(input->DeleteItem(SUNXI_VE_DIRECT_TEXTURE));
    TRY(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY));
    TRY(input->SetUINT32(SUNXI_VE_INPLACE,TRUE));
    EXPECT(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
    TRY(input->DeleteItem(SUNXI_VE_MAPPED_UPLOAD));
    TRY(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY));
    TRY(input->DeleteItem(SUNXI_VE_INPLACE));
    TRY(input->SetUINT32(SUNXI_VE_SCAN_RESERVE,TRUE));
    EXPECT(m->SetInputType(0,input.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
    ComPtr<ICodecAPI> api;
    TRY(m.As(&api));
    VARIANT val{};
    EXPECT(api->IsModifiable(&CODECAPI_AVEncCommonQuality)==S_OK);
    EXPECT(api->IsModifiable(&CODECAPI_AVEncCommonMeanBitRate)==S_FALSE);
    for (UINT q=1;q<=100;++q) {
        TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonQuality,q));
        TRY(api->GetValue(&CODECAPI_AVEncCommonQuality,&val));
        EXPECT(V_UI4(&val)==q);
    }
    EXPECT(FAILED(SetCodec(api.Get(),CODECAPI_AVEncCommonQuality,0)));
    EXPECT(FAILED(SetCodec(api.Get(),CODECAPI_AVEncCommonQuality,101)));
    EXPECT(FAILED(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,1000000)));
    // Trial and committed type changes must keep the two sets of controls separate.
    ComPtr<IMFMediaType> avc, hevc;
    TRY(m->GetOutputAvailableType(0,0,&avc));
    TRY(m->GetOutputAvailableType(0,1,&hevc));
    TRY(avc->SetUINT32(MF_MT_MPEG2_PROFILE,100));
    TRY(m->SetOutputType(0,avc.Get(),MFT_SET_TYPE_TEST_ONLY));
    TRY(api->GetValue(&CODECAPI_AVEncCommonQuality,&val));
    EXPECT(V_UI4(&val)==100);
    TRY(m->SetOutputType(0,avc.Get(),0));
    EXPECT(api->IsModifiable(&CODECAPI_AVEncCommonQuality)==S_FALSE);
    TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonMeanBitRate,24000000));
    TRY(SetCodec(api.Get(),CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR));
    TRY(m->SetOutputType(0,output.Get(),0));
    TRY(api->GetValue(&CODECAPI_AVEncCommonQuality,&val));
    EXPECT(V_UI4(&val)==100);
    EXPECT(FAILED(api->GetValue(&CODECAPI_AVEncCommonMeanBitRate,&val)));
    TRY(m->SetOutputType(0,hevc.Get(),0));
    TRY(api->GetValue(&CODECAPI_AVEncCommonMeanBitRate,&val));
    EXPECT(V_UI4(&val)==24000000);
    TRY(m->SetOutputType(0,output.Get(),0));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    const GUID &quality=CODECAPI_AVEncCommonQuality;
    EXPECT(api->IsModifiable(&quality)==S_OK);
    TRY(SetCodec(api.Get(),quality,75));
    EXPECT(SetCodec(api.Get(),quality,0)==E_INVALIDARG);
    EXPECT(SetCodec(api.Get(),quality,101)==E_INVALIDARG);
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    TRY(api->GetValue(&quality,&val));
    EXPECT(V_UI4(&val)==75);
    TRY(input->DeleteItem(SUNXI_VE_SCAN_RESERVE));
    TRY(input->SetUINT32(SUNXI_VE_DIRECT_TEXTURE,TRUE));
    TRY(m->SetInputType(0,input.Get(),0));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    EXPECT(api->IsModifiable(&quality)==S_OK);
    TRY(SetCodec(api.Get(),quality,35));
    TRY(api->GetValue(&quality,&val));
    EXPECT(V_UI4(&val)==35);
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    TRY(api->SetAllDefaults());
    TRY(api->GetValue(&CODECAPI_AVEncCommonQuality,&val));
    EXPECT(V_UI4(&val)==80);
    ComPtr<IMFShutdown> stop;
    TRY(m.As(&stop));
    TRY(stop->Shutdown());
    puts("PASS 4K MJPEG types, independent frames, live and texture quality, reset and invalid combinations");
    return S_OK;
}

static HRESULT CheckTypes(IClassFactory *factory, bool hevc)
{
    ComPtr<IMFTransform> m;
    TRY(Activate(factory,&m,hevc));
    TRY(CheckSettings(m.Get()));
    ComPtr<IMFAttributes> attrs;
    TRY(m->GetAttributes(&attrs));
    TRY(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE));
    ComPtr<IMFMediaType> output;
    TRY(m->GetOutputAvailableType(0,hevc ? 1 : 0,&output));
    GUID subtype{};
    TRY(output->GetGUID(MF_MT_SUBTYPE,&subtype));
    EXPECT(subtype==(hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264));
    ComPtr<ICodecAPI> api;
    TRY(m.As(&api));
    const GUID &force=CODECAPI_AVEncVideoForceKeyFrame;
    EXPECT(api->IsSupported(&force)==S_OK);
    TRY(SetCodec(api.Get(),force,7));
    VARIANT v{};
    TRY(api->GetValue(&force,&v));
    EXPECT(V_UI4(&v)==1);
    EXPECT(m->ProcessInput(1,nullptr,0)==MF_E_INVALIDSTREAMNUMBER);
    TRY(api->GetValue(&force,&v));
    EXPECT(V_UI4(&v)==1);
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    TRY(api->GetValue(&force,&v));
    EXPECT(V_UI4(&v)==0);
    TRY(SetCodec(api.Get(),force,1));
    GUID *changes=nullptr;
    ULONG changed=0;
    TRY(api->SetAllDefaultsWithNotify(&changes,&changed));
    EXPECT(changed==1 && changes && changes[0]==force);
    CoTaskMemFree(changes);
    struct Test { UINT w,h,profile,gop; bool accept; };
    constexpr UINT w=SUNXI_VE_ENC_GOP_MAX_WIDTH,h=SUNXI_VE_ENC_GOP_MAX_HEIGHT;
    const UINT mainProfile=hevc ? 1u : 77u;
    TRY(output->SetUINT32(SUNXI_VE_VUI_TIMING,TRUE));
    const Test tests[]={
        {w,h,mainProfile,2,true},{w,h,mainProfile,30,true},{w,h,mainProfile,3000,true},
        {w+2,h,mainProfile,2,false},{w,h+2,mainProfile,2,false},
        {w,h,66,2,!hevc},{w,h,100,2,!hevc},{w,h,2,1,false},
        {1280,720,mainProfile,30,true},{1920,1080,mainProfile,30,true},{1088,1920,mainProfile,30,true},
        {1280,720,mainProfile,1,true},{1920,1080,mainProfile,1,true},{3840,2160,hevc ? 1u : 100u,1,true}
    };
    for (const auto &t:tests) {
        TRY(MFSetAttributeSize(output.Get(),MF_MT_FRAME_SIZE,t.w,t.h));
        TRY(output->SetUINT32(MF_MT_MPEG2_PROFILE,t.profile));
        TRY(output->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,t.gop));
        HRESULT hr=m->SetOutputType(0,output.Get(),MFT_SET_TYPE_TEST_ONLY);
        if (hr!=(t.accept ? S_OK : MF_E_INVALIDMEDIATYPE)) {
            fprintf(stderr,"%ux%u profile %u GOP %u returned 0x%08lx\n",t.w,t.h,t.profile,t.gop,(DWORD)hr);
            return E_FAIL;
        }
    }
    ComPtr<IMFMediaType> input;
    TRY(m->GetInputAvailableType(0,0,&input));
    TRY(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,320,240));
    TRY(m->SetInputType(0,input.Get(),0));
    TRY(MFSetAttributeSize(output.Get(),MF_MT_FRAME_SIZE,320,240));
    TRY(output->SetUINT32(MF_MT_MPEG2_PROFILE,mainProfile));
    TRY(output->SetUINT32(SUNXI_VE_VUI_TIMING,2));
    EXPECT(m->SetOutputType(0,output.Get(),MFT_SET_TYPE_TEST_ONLY)==MF_E_INVALIDMEDIATYPE);
    TRY(output->SetUINT32(SUNXI_VE_VUI_TIMING,TRUE));
    TRY(output->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,3));
    TRY(output->SetUINT32(MF_MT_AVG_BITRATE,1000000));
    const GUID &rate=CODECAPI_AVEncCommonMeanBitRate;
    for (bool cbr:{false,true}) {
        if (cbr) TRY(output->SetUINT32(SUNXI_VE_RATE_CONTROL_MODE,0));
        TRY(m->SetOutputType(0,output.Get(),0));
        TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
        EXPECT(api->IsModifiable(&rate)==S_OK);
        const GUID &spacing=CODECAPI_AVEncMPVGOPSize;
        EXPECT(api->IsModifiable(&spacing)==S_OK);
        const GUID &mode=CODECAPI_AVEncCommonRateControlMode;
        EXPECT(api->IsModifiable(&mode)==S_OK);
        V_VT(&v)=VT_UI4;
        for (UINT target:{cbr ? 2u : 0u, cbr ? 0u : 2u}) {
            V_UI4(&v)=target;
            changes=nullptr;
            TRY(api->SetValueWithNotify(&mode,&v,&changes,&changed));
            ComPtr<IMediaEventEx> notifications;
            HRESULT eventHr=api->QueryInterface(IID_IMediaEventEx,reinterpret_cast<void **>(notifications.GetAddressOf()));
            EXPECT((eventHr==E_NOINTERFACE || eventHr==S_OK) && changes && changes[0]==mode &&
                   (notifications ? changed==2 && changes[1]==rate : changed==1));
            VARIANT minimum{},maximum{},step{};
            TRY(api->GetParameterRange(&rate,&minimum,&maximum,&step));
            EXPECT(V_UI4(&minimum)==(target ? 1u : 30720u));
            EXPECT(V_UI4(&maximum)==(target ? UINT_MAX : 1006632960u));
            EXPECT(V_UI4(&step)==1);
            CoTaskMemFree(changes);
            changes=nullptr;
            EXPECT(SetCodec(api.Get(),mode,99)==E_INVALIDARG);
            TRY(api->GetValue(&mode,&v));
            EXPECT(V_UI4(&v)==target);
        }
        for (UINT size:{1u,30u,4u,4u}) {
            VARIANT old{};
            TRY(api->GetValue(&spacing,&old));
            V_UI4(&v)=size;
            changes=nullptr;
            TRY(api->SetValueWithNotify(&spacing,&v,&changes,&changed));
            if (V_UI4(&old)==size) EXPECT(!changed && !changes);
            else EXPECT(changed==1 && changes && changes[0]==spacing);
            CoTaskMemFree(changes);
            changes=nullptr;
        }
        // 0 goes back to the media type, and a longer request is a maximum.
        for (UINT size:{0u,31u}) {
            TRY(SetCodec(api.Get(),spacing,size));
            TRY(api->GetValue(&spacing,&v));
            EXPECT(V_UI4(&v)==(size ? SUNXI_VE_ENC_GOP_MAX : 3u));
        }
        TRY(SetCodec(api.Get(),spacing,4));
        EXPECT(api->SetAllDefaults()==MF_E_INVALIDREQUEST);
        TRY(SetCodec(api.Get(),force,1));
        V_VT(&v)=VT_UI4;
        V_UI4(&v)=1500000;
        TRY(api->SetValueWithNotify(&rate,&v,&changes,&changed));
        EXPECT(changed==1 && changes && changes[0]==rate);
        CoTaskMemFree(changes);
        changes=nullptr;
        TRY(api->SetValueWithNotify(&rate,&v,&changes,&changed));
        EXPECT(!changed && !changes);
        EXPECT(FAILED(SetCodec(api.Get(),rate,cbr ? 1u : 0u)));
        TRY(api->GetValue(&rate,&v));
        EXPECT(V_UI4(&v)==1500000);
        TRY(api->GetValue(&force,&v));
        EXPECT(V_UI4(&v)==1);
        ComPtr<IMFMediaType> current;
        TRY(m->GetOutputCurrentType(0,&current));
        EXPECT(MFGetAttributeUINT32(current.Get(),MF_MT_AVG_BITRATE,0)==1500000);
        EXPECT(MFGetAttributeUINT32(current.Get(),MF_MT_MAX_KEYFRAME_SPACING,0)==4);
        EXPECT(MFGetAttributeUINT32(output.Get(),MF_MT_MAX_KEYFRAME_SPACING,0)==3);
        EXPECT(MFGetAttributeUINT32(output.Get(),MF_MT_AVG_BITRATE,0)==1000000);
        TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
        TRY(api->SetAllDefaults());
        TRY(api->GetValue(&rate,&v));
        EXPECT(V_UI4(&v)==1000000);
        TRY(api->GetValue(&spacing,&v));
        EXPECT(V_UI4(&v)==3);
    }
    TRY(input->SetUINT32(SUNXI_VE_SCAN_RESERVE,TRUE));
    TRY(m->SetInputType(0,input.Get(),0));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    EXPECT(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,1)==MF_E_INVALIDMEDIATYPE);
    TRY(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,2));
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    TRY(api->SetAllDefaults());
    TRY(m->SetInputType(0,nullptr,0));
    TRY(MFSetAttributeSize(output.Get(),MF_MT_FRAME_SIZE,1920,1080));
    TRY(output->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,1));
    TRY(m->SetOutputType(0,output.Get(),0));
    TRY(input->DeleteItem(SUNXI_VE_SCAN_RESERVE));
    TRY(MFSetAttributeSize(input.Get(),MF_MT_FRAME_SIZE,1920,1080));
    TRY(m->SetInputType(0,input.Get(),0));
    TRY(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    TRY(SetCodec(api.Get(),CODECAPI_AVEncMPVGOPSize,2));
    TRY(api->GetValue(&CODECAPI_AVEncMPVGOPSize,&v));
    EXPECT(V_UI4(&v)==2);
    TRY(m->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0));
    ComPtr<IMFShutdown> stop;
    TRY(m.As(&stop));
    TRY(stop->Shutdown());
    puts("PASS live VBR, CBR, GOP, scan and HD bounds, invalid update rollback and flush");
    puts("PASS MFT profile, GOP and size limits, including HD and UHD");
    return S_OK;
}

static HRESULT CheckGop()
{
    ULONG n=0;
    auto *id=const_cast<GUID *>(&GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC);
    EXPECT(CM_Get_Device_Interface_List_SizeW(&n,id,nullptr,CM_GET_DEVICE_INTERFACE_LIST_PRESENT)==CR_SUCCESS && n>1);
    std::unique_ptr<WCHAR[]> path(new WCHAR[n]);
    EXPECT(CM_Get_Device_Interface_ListW(id,nullptr,path.get(),n,CM_GET_DEVICE_INTERFACE_LIST_PRESENT)==CR_SUCCESS);
    auto open=[&] { return CreateFileW(path.get(),GENERIC_WRITE,FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr); };
    struct File { HANDLE h; ~File(){ if (h!=INVALID_HANDLE_VALUE) CloseHandle(h); } };
    File a{open()}, b{open()};
    EXPECT(a.h!=INVALID_HANDLE_VALUE && b.h!=INVALID_HANDLE_VALUE);
    constexpr DWORD w=320,h=240,size=w*h*3/2;
    struct Frame { SUNXI_VE_ENC_NV12_IN header; BYTE pixels[size]; };
    std::unique_ptr<Frame> frame(new Frame);
    frame->header={w,h,w,size,26,1,0};
    memset(frame->pixels,128,size);
    std::unique_ptr<BYTE[]> reply(new BYTE[size]);
    auto send=[&](HANDLE file, DWORD flags, DWORD status, DWORD cap=sizeof(Frame)-sizeof(SUNXI_VE_ENC_NV12_IN)) -> HRESULT {
        frame->header.Flags=flags;
        DWORD got=0;
        EXPECT(DeviceIoControl(file,IOCTL_SUNXI_VE_ENC_APP_NV12,frame.get(),sizeof(Frame),
                               reply.get(),cap,&got,nullptr));
        SUNXI_VE_ENC_NV12_OUT result{};
        memcpy(&result,reply.get(),sizeof(result));
        EXPECT(DWORD(result.Status)==status && got==sizeof(result)+result.BitstreamBytes);
        if (status) EXPECT(!result.BitstreamBytes && !result.HeaderBytes);
        else {
            EXPECT(result.BitstreamBytes>=8);
            const bool isP=(flags&SUNXI_VE_ENC_P_FRAME)!=0;
            EXPECT(reply[sizeof(result)+4]==((flags&SUNXI_VE_ENC_HEVC) ?
                   (isP ? 0x02 : 0x40) : (isP ? 0x41 : 0x67)));
        }
        return S_OK;
    };
    constexpr DWORD start=SUNXI_VE_ENC_GOP_START,pred=SUNXI_VE_ENC_P_FRAME;
    constexpr DWORD noRef=0xc0000184u,shortOutput=0xc0000023u;
    TRY(send(a.h,pred,noRef));
    TRY(send(a.h,start,0));
    TRY(send(b.h,pred,noRef));
    for (unsigned i=1;i<SUNXI_VE_ENC_GOP_MAX;++i) TRY(send(a.h,pred,0));
    TRY(send(a.h,pred,noRef));
    TRY(send(a.h,start,0));
    TRY(send(b.h,start,0));
    TRY(send(a.h,pred,noRef));
    TRY(send(b.h,pred,shortOutput,sizeof(SUNXI_VE_ENC_NV12_OUT)));
    TRY(send(b.h,pred,noRef));
    TRY(send(b.h,start,0));
    TRY(send(b.h,0,0));
    TRY(send(b.h,pred,noRef));
    TRY(send(b.h,start,0));
    CloseHandle(b.h);
    b.h=open();
    EXPECT(b.h!=INVALID_HANDLE_VALUE);
    TRY(send(b.h,pred,noRef));
    constexpr DWORD hevc=SUNXI_VE_ENC_HEVC;
    TRY(send(a.h,start,0));
    TRY(send(a.h,hevc|pred,noRef));
    TRY(send(a.h,hevc|start,0));
    TRY(send(a.h,pred,noRef));
    TRY(send(b.h,hevc|pred,noRef));
    for (unsigned i=1;i<SUNXI_VE_ENC_GOP_MAX;++i) TRY(send(a.h,hevc|pred,0));
    TRY(send(a.h,hevc|pred,noRef));
    TRY(send(a.h,hevc|start,0));
    TRY(send(a.h,hevc|pred,shortOutput,sizeof(SUNXI_VE_ENC_NV12_OUT)));
    TRY(send(a.h,hevc|pred,noRef));
    puts("PASS AVC/HEVC reference isolation, handle ownership, frame number wrap, interval limit, short output, IDR reset and reopen");
    return S_OK;
}

static HRESULT CheckAppAccess(bool inplace)
{
    ULONG n=0;
    auto *id=const_cast<GUID *>(&GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC);
    EXPECT(CM_Get_Device_Interface_List_SizeW(&n,id,nullptr,CM_GET_DEVICE_INTERFACE_LIST_PRESENT)==CR_SUCCESS && n>1);
    std::unique_ptr<WCHAR[]> path(new WCHAR[n]);
    EXPECT(CM_Get_Device_Interface_ListW(id,nullptr,path.get(),n,CM_GET_DEVICE_INTERFACE_LIST_PRESENT)==CR_SUCCESS);
    HANDLE h=CreateFileW(path.get(),GENERIC_WRITE,FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
    EXPECT(h!=INVALID_HANDLE_VALUE);
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{h};
    DWORD got=0;
    BYTE reply[4096]{};
    const DWORD restricted[]={IOCTL_SUNXI_VE_ENC_DUMP_REGS,IOCTL_SUNXI_VE_ENC_QUERY,
        IOCTL_SUNXI_VE_ENC_QUERY_CLOCK,IOCTL_SUNXI_VE_ENC_MAP,IOCTL_SUNXI_VE_ENC_MAP_PAIR,
        IOCTL_SUNXI_VE_ENC_UNMAP,IOCTL_SUNXI_VE_ENC_TEST_IDR,IOCTL_SUNXI_VE_ENC_SUBMIT,
        IOCTL_SUNXI_VE_ENC_ENCODE_NV12};
    for (DWORD code:restricted) {
        SUNXI_VE_ENC_MAP_IN dims{64,64};
        EXPECT(!DeviceIoControl(h,code,&dims,sizeof(dims),reply,sizeof(reply),&got,nullptr) &&
               GetLastError()==ERROR_ACCESS_DENIED);
    }
    struct Frame { SUNXI_VE_ENC_NV12_IN header; BYTE pixels[64*64*3/2]; } frame{};
    frame.header={64,64,64,sizeof(frame.pixels),26,0,0};
    memset(frame.pixels,128,sizeof(frame.pixels));
    EXPECT(DeviceIoControl(h,IOCTL_SUNXI_VE_ENC_APP_NV12,&frame,sizeof(frame),reply,sizeof(reply),&got,nullptr));
    SUNXI_VE_ENC_NV12_OUT output{};
    memcpy(&output,reply,sizeof(output));
    EXPECT(!output.Status && output.BitstreamBytes>output.HeaderBytes && got==sizeof(output)+output.BitstreamBytes);
    EXPECT(!output.IrqStatus && !output.AvcStatus && !output.ElapsedUs && !output.LenBits);
    puts("PASS write-only handle: packed NV12 encoded, diagnostic fields zero, nine restricted operations denied");
    if (inplace) {
        BYTE direct[sizeof(output)+sizeof(frame.pixels)]{};
        memcpy(direct+sizeof(output),frame.pixels,sizeof(frame.pixels));
        const DWORD reference=got;
        EXPECT(!DeviceIoControl(h,IOCTL_SUNXI_VE_ENC_APP_INPLACE,&frame.header,sizeof(frame.header),
                                direct,sizeof(direct)-1,&got,nullptr));
        EXPECT(!DeviceIoControl(h,IOCTL_SUNXI_VE_ENC_APP_INPLACE,&frame,sizeof(frame),
                                direct,sizeof(direct),&got,nullptr));
        EXPECT(DeviceIoControl(h,IOCTL_SUNXI_VE_ENC_APP_INPLACE,&frame.header,sizeof(frame.header),
                               direct,sizeof(direct),&got,nullptr));
        EXPECT(got==reference && !memcmp(reply,direct,got));
        puts("PASS in-place direct I/O matches packed submission and rejects incorrect lengths");
    }
    SUNXI_VE_ENC_MAP_IN size{320,240};
    SUNXI_VE_ENC_MAP_OUT maps[2]{};
    EXPECT(DeviceIoControl(h,IOCTL_SUNXI_VE_ENC_APP_STREAM,&size,sizeof(size),maps,sizeof(maps),&got,nullptr));
    EXPECT(got==sizeof(maps) && maps[0].MappingId!=maps[1].MappingId && maps[0].BitstreamVa!=maps[1].BitstreamVa);
    for (const auto &entry:maps) {
        EXPECT(entry.MappingId && SunxiVeMappingFits(entry.BitstreamVa,entry.BitstreamCapacity));
        EXPECT(!entry.InputVa && !entry.InputBytes && !entry.Stride && !entry.UvOffset);
        MEMORY_BASIC_INFORMATION info{};
        EXPECT(VirtualQuery(reinterpret_cast<void *>(static_cast<ULONG_PTR>(entry.BitstreamVa)),&info,sizeof(info)) &&
               (info.Protect&255)==PAGE_READONLY && info.RegionSize>=entry.BitstreamCapacity);
    }
    puts("PASS output-only pair: two read-only streams, no input pages");
    return S_OK;
}

struct EncodeOptions {
    FrameClock clock;
    LiveChanges change;
    ReaderOptions source;
    UINT forceAt=UINT_MAX;
    bool timing=false;
    bool mp4=false, installed=false, hevc=false, jpeg=false, viaApi=false, cbr=false, types=false, events=false;

    bool Parse(int &argc, char **&argv) {
        while (argc>1 && !strncmp(argv[1],"--",2)) {
            const char *option=argv[1];
            if (!strcmp(option,"--mp4")) mp4=true;
            else if (!strcmp(option,"--reader")) source.file=true;
            else if (!strcmp(option,"--camera")) source.camera=true;
            else if (!strcmp(option,"--check-source")) source.file=source.probe=true;
            else if (!strcmp(option,"--frames")) {
                if (argc<3 || source.limit || argv[2][0]<'1' || argv[2][0]>'9') return false;
                char *end=nullptr;
                auto n=strtoull(argv[2],&end,10);
                if (*end || n>UINT_MAX) return false;
                source.limit=UINT(n);
                --argc; ++argv;
            }
            else if (!strcmp(option,"--system")) installed=true;
            else if (!strcmp(option,"--hevc")) hevc=true;
            else if (!strcmp(option,"--mjpeg")) jpeg=true;
            else if (!strcmp(option,"--timing")) timing=true;
            else if (!strcmp(option,"--vui")) change.vui=true;
            else if (!strcmp(option,"--codecapi")) viaApi=true;
            else if (!strcmp(option,"--cbr")) cbr=true;
            else if (!strcmp(option,"--check-types")) types=true;
            else if (!strcmp(option,"--check-events")) types=events=true;
            else if (!strcmp(option,"--realtime")) clock.paced=true;
            else if (!strcmp(option,"--mode-at")) {
                if (argc<4 || change.modeIndex!=UINT_MAX || argv[2][0]<'1' || argv[2][0]>'9') return false;
                char *end=nullptr;
                const auto index=strtoull(argv[2],&end,10);
                if (*end || index>=UINT_MAX || (strcmp(argv[3],"cbr") && strcmp(argv[3],"vbr"))) return false;
                change.modeIndex=UINT(index);
                change.nextCbr=!strcmp(argv[3],"cbr");
                argc-=2; argv+=2;
            }
            else if (!strcmp(option,"--rate-at") || !strcmp(option,"--gop-at") || !strcmp(option,"--quality-at")) {
                const bool spacing=!strcmp(option,"--gop-at"), quality=!strcmp(option,"--quality-at");
                UINT &target=quality ? change.quality : spacing ? change.spacing : change.bps;
                if (argc<4 || target || argv[2][0]<'1' || argv[2][0]>'9' ||
                    argv[3][0]<'1' || argv[3][0]>'9') return false;
                char *end=nullptr;
                const auto index=strtoull(argv[2],&end,10);
                if (*end || index>=UINT_MAX) return false;
                const auto value=strtoull(argv[3],&end,10);
                if (*end || value>(quality ? 100u : spacing ? SUNXI_VE_ENC_GOP_MAX : UINT_MAX)) return false;
                (quality ? change.qualityIndex : spacing ? change.gopIndex : change.index)=UINT(index);
                target=UINT(value);
                argc-=2; argv+=2;
            }
            else if (!strcmp(option,"--force-idr")) {
                if (argc<3 || forceAt!=UINT_MAX || argv[2][0]<'0' || argv[2][0]>'9') return false;
                char *end=nullptr;
                const auto index=strtoull(argv[2],&end,10);
                if (*end || index>=UINT_MAX) return false;
                forceAt=UINT(index);
                --argc; ++argv;
            }
            else if (!strcmp(option,"--fps")) {
                source.explicitFps=true;
                if (argc<3 || !clock.Parse(argv[2])) {
                    fprintf(stderr,"--fps expects N or N/D between 1 and 240 fps\n");
                    return false;
                }
                --argc; ++argv;
            } else {
                fprintf(stderr,"unknown option %s\n",option);
                return false;
            }
            --argc; ++argv;
        }
        if ((source.camera && (source.file || !source.limit)) ||
            (source.probe && (argc!=4 || mp4 || hevc || cbr)) ||
            (source.Enabled() && (clock.paced || (!mp4 && !source.probe))) ||
            (source.limit && !source.Enabled())) return false;
        mp4 |= source.probe;
        if ((mp4 && (viaApi || types)) || (types && argc!=1) || (timing && (types || mp4)) ||
            (jpeg && (hevc || mp4 || viaApi || cbr)) ||
            (change.quality && (!jpeg || types)) ||
            ((change.vui || change.bps || change.spacing || change.modeIndex!=UINT_MAX || forceAt!=UINT_MAX) && (mp4 || jpeg || types))) {
            fprintf(stderr,"invalid combination of encoder options or arguments\n");
            return false;
        }
        installed |= mp4;
        cbr |= viaApi;
        return true;
    }
};

int main(int argc,char **argv)
{
    if (argc==2 && !strcmp(argv[1],"--check-gop")) return FAILED(CheckGop());
    if (argc==2 && !strcmp(argv[1],"--check-access")) return FAILED(CheckAppAccess(false));
    if (argc==2 && !strcmp(argv[1],"--check-inplace")) return FAILED(CheckAppAccess(true));
    EncodeOptions opt;
    if (!opt.Parse(argc,argv)) return 2;
    const bool mp4=opt.mp4, system=opt.installed, hevc=opt.hevc;
    const bool types=opt.types, cbr=opt.cbr, viaApi=opt.viaApi;
    const FrameClock &clock=opt.clock;
    if (opt.jpeg && !types && (argc<5 || argc>10)) {
        fprintf(stderr,"usage: ve-mft-encode [--system] [--timing] --mjpeg [--quality-at INDEX Q] W H in.nv12 out.mjpg [cpu|split|inplace|upload|gpu|warp|dma|hold|texture|texture-map] [quality 1..100] [0 1 repeat]\n");
        return 2;
    }
    if (mp4 && !opt.source.probe && (argc<5 || argc>7)) { fprintf(stderr,"usage: ve-mft-encode --mp4 [--hevc] [--cbr] [--fps N/D] [--realtime|--reader|--camera --frames N] W H input-or-index out.mp4 [gop] [bits/sec]\n"); return 2; }
    if (!types && !mp4 && (argc<5 || argc>10)) { fprintf(stderr,"usage: ve-mft-encode [--system] [--timing] [--vui] [--hevc] [--cbr|--codecapi] [--fps N/D] [--realtime] [--force-idr INDEX] [--rate-at INDEX BPS] [--gop-at INDEX FRAMES] [--mode-at INDEX cbr|vbr] --check-types | --check-events | W H in.nv12 out.h26x [cpu|split|inplace|upload|gpu|warp|dma|dma-scan|hold|texture|texture-map] [1|66|77|100] [bits/sec] [gop] [repeat]\n"); return 2; }
    setvbuf(stdout,nullptr,_IONBF,0);
    if (FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) return 1;
    ComPtr<IClassFactory> factory;
    HRESULT hr=S_OK;
    if (!system) {
        HMODULE dll = LoadLibraryExW(SunxiVeEncoderDll,nullptr,LOAD_LIBRARY_SEARCH_APPLICATION_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) { fprintf(stderr,"load error %lu\n",GetLastError()); return 1; }
        auto create = reinterpret_cast<decltype(&DllGetClassObject)>(GetProcAddress(dll,"DllGetClassObject"));
        hr = create ? create(CLSID_SunxiVeH264Encoder,IID_PPV_ARGS(&factory)) : E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        if (mp4) hr=WriteMp4(argc,argv,hevc,cbr,clock,opt.source);
        else if (opt.events) hr=CheckEvents(factory.Get(),hevc,opt.jpeg);
        else if (types) hr=opt.jpeg ? CheckJpegTypes(factory.Get()) : CheckTypes(factory.Get(),hevc);
        else hr=Run(factory.Get(),argc,argv,hevc,cbr,viaApi,clock,opt.jpeg,opt.timing,opt.forceAt,opt.change);
    }
    factory.Reset();
    MFShutdown();
    CoUninitialize();
    if (FAILED(hr)) printf("FAIL 0x%08lx\n",(DWORD)hr);
    return FAILED(hr);
}

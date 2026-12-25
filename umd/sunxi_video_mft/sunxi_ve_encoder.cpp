/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Asynchronous Media Foundation encoder for A733 VE2. Mapped samples pin
 * their paired input and output pages until the last client releases them. */
#include "ve_encoder_internal.h"
#include "ve_encoder_trace.h"

static EncoderTrace trace;

// Keep the caller's original type separate. Removing overrides must restore
// its exact properties, even after several changes or a rejected trial.
struct CodecSettings {
    UINT32 mode=UINT_MAX, bps=0, gop=0, quality=0;
    // Store overrides only. A zero bitrate/GOP/quality or UINT_MAX mode
    // inherits the negotiated type on the receiving transform.
    bool Valid() const {
        return (mode==UINT_MAX || mode==eAVEncCommonRateControlMode_CBR ||
                mode==eAVEncCommonRateControlMode_UnconstrainedVBR) &&
               gop<=SUNXI_VE_ENC_GOP_MAX && quality<=100;
    }
    HRESULT Apply(IMFMediaType *base, IMFMediaType **type, Format *fmt) const {
        ComPtr<IMFMediaType> copy;
        TRY(MFCreateMediaType(&copy));
        TRY(base->CopyAllItems(copy.Get()));
        // Retain the other codec family's overrides across type changes.
        // Trial negotiation only updates this private copy.
        GUID sub{};
        TRY(copy->GetGUID(MF_MT_SUBTYPE,&sub));
        if (sub==MFVideoFormat_MJPG) {
            TRY(Parse(copy.Get(),true,fmt));
            if (quality) fmt->quality=quality;
            *type=copy.Detach();
            return S_OK;
        }
        if (mode==eAVEncCommonRateControlMode_CBR)
            TRY(copy->SetUINT32(SUNXI_VE_RATE_CONTROL_MODE,mode));
        else if (mode!=UINT_MAX)
            TRY(copy->DeleteItem(SUNXI_VE_RATE_CONTROL_MODE));
        if (bps) TRY(copy->SetUINT32(MF_MT_AVG_BITRATE,bps));
        if (mode!=UINT_MAX && !MFGetAttributeUINT32(copy.Get(),MF_MT_AVG_BITRATE,0))
            TRY(copy->SetUINT32(MF_MT_AVG_BITRATE,4000000));
        if (gop) TRY(copy->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,gop));
        TRY(Parse(copy.Get(),true,fmt));
        // Report the spacing in use, not the one asked for.
        if (fmt->gopSet) TRY(copy->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING,fmt->gop));
        *type=copy.Detach();
        return S_OK;
    }
};

#include "ve_codec_events.h"

class Encoder final : public CodecEvents, public IMFTransform, public ISunxiVeMappedInput, public IMFMediaEventGenerator, public IMFShutdown, public IMFAsyncCallback, public ICodecAPI {
    LONG refs = 1;
    using CodecEvents::Invoke;
    using CodecEvents::GetEvent;
    ComPtr<IMFAttributes> attrs, inputAttrs;
    ComPtr<IMFMediaEventQueue> events;
    ComPtr<IMFMediaType> input, output, baseOutput;
    CodecSettings settings;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFSample> ready, queued;
    IMFAsyncResult *pending = nullptr; // identity only, MF work queue owns this result
    Format in, out, queuedFormat;
    Slot slot;
    bool started = false, requested = false, drain = false;
    // The last request was still open when the drain began. A pipeline that
    // changes the format in mid-stream drains, sets the types and then answers
    // that request, without announcing a new stream.
    bool credit = false;
    bool forceNext = false, forceQueued = false;
    bool marker = false;
    UINT64 markerValue = 0;

    struct State {
        struct Value { UINT32 current, minimum, maximum; };
        Value value[List];
        UINT Diff(const State &next) const {
            UINT mask=0;
            for (UINT i=0;i<List;++i) {
                const auto &a=value[i], &b=next.value[i];
                if (a.current!=b.current || a.minimum!=b.minimum || a.maximum!=b.maximum)
                    mask|=1u<<i;
            }
            return mask;
        }
    };
    // The same snapshot drives queries, synchronous change lists and events.
    // Zero rate/quality and UINT_MAX mode mean no current value.
    State Snapshot(const CodecSettings &cfg,const Format *src,const Format *dst,bool force) const {
        const UINT32 vbr=eAVEncCommonRateControlMode_UnconstrainedVBR;
        const UINT32 cbr=eAVEncCommonRateControlMode_CBR;
        State state{};
        auto *v=state.value;
        v[Mode].current=dst ? (dst->jpeg ? UINT_MAX : dst->cbr ? cbr : vbr) :
                              (cfg.mode==UINT_MAX ? vbr : cfg.mode);
        v[Rate]={dst ? dst->bps : cfg.bps,1,UINT_MAX};
        if (dst && dst->cbr) {
            v[Rate].minimum=UINT32((1024ull*dst->num+dst->den-1)/dst->den);
            UINT64 limit=33554432ull*dst->num/dst->den;
            v[Rate].maximum=limit>UINT_MAX ? UINT_MAX : UINT32(limit);
        }
        bool intraOnly=(src && src->outputQueue) || (dst && (dst->jpeg || dst->profile==66 ||
            dst->w>SUNXI_VE_ENC_GOP_MAX_WIDTH || dst->h>SUNXI_VE_ENC_GOP_MAX_HEIGHT));
        v[Gop]={dst ? dst->gop : cfg.gop ? cfg.gop : SUNXI_VE_ENC_GOP_MAX,src && src->scan ? 2u : 1u,
                intraOnly ? 1u : SUNXI_VE_ENC_GOP_MAX};
        v[Quality]={dst ? (dst->jpeg ? dst->quality : 0u) : cfg.quality ? cfg.quality : 80u,1,100};
        v[Force]={force ? 1u : 0u,0,1};
        return state;
    }
    State Current() const {
        return Snapshot(settings,input ? &in : nullptr,output ? &out : nullptr,forceNext);
    }
    void ClearForce() {
        if (forceNext) {
            forceNext=false;
            Publish(1u<<Force);
        }
    }

    // A client may ask before it unlocks the transform. The transcode API
    // does, and takes a refusal as "this encoder cannot do it".
    HRESULT Alive() const { return stopped ? MF_E_SHUTDOWN : S_OK; }
    HRESULT Check() const
    {
        if (stopped) return MF_E_SHUTDOWN;
        return MFGetAttributeUINT32(attrs.Get(),MF_TRANSFORM_ASYNC_UNLOCK,FALSE) ? S_OK : MF_E_TRANSFORM_ASYNC_LOCKED;
    }
    HRESULT Signal(MediaEventType event)
    {
        ComPtr<IMFMediaEvent> e;
        trace.Write("event %lu",(unsigned long)event);
        TRY(MFCreateMediaEvent(event,GUID_NULL,S_OK,nullptr,&e));
        if (event == METransformNeedInput) TRY(e->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID,0));
        if (event == METransformMarker) TRY(e->SetUINT64(MF_EVENT_MFT_CONTEXT,markerValue));
        return events->QueueEvent(e.Get());
    }
    HRESULT Pump()
    {
        if (pending || ready) return S_OK;
        if (marker) { TRY(Signal(METransformMarker)); marker = false; }
        if (drain) {
            slot.ResetRate();
            ClearForce();
            started = requested = drain = false;
            return Signal(METransformDrainComplete);
        }
        if (started && !requested && input && output) {
            TRY(Signal(METransformNeedInput));
            requested = true;
        }
        return S_OK;
    }
    void Reset()
    {
        pending = nullptr;
        queued.Reset();
        ready.Reset();
        started = drain = requested = marker = credit = false;
        ClearForce();
        forceQueued = false;
        slot.ResetRate();
    }
    // A test may name the format alone. Take the size and rate it leaves out
    // from the types in use, so that the answer is about the format.
    static HRESULT Complete(IMFMediaType *type,const Format &f,IMFMediaType **full) {
        UINT32 w=0,h=0;
        ComPtr<IMFMediaType> copy;
        TRY(MFCreateMediaType(&copy));
        TRY(type->CopyAllItems(copy.Get()));
        if (f.w && MFGetAttributeSize(type,MF_MT_FRAME_SIZE,&w,&h)==MF_E_ATTRIBUTENOTFOUND)
            TRY(MFSetAttributeSize(copy.Get(),MF_MT_FRAME_SIZE,f.w,f.h));
        if (f.w && MFGetAttributeRatio(type,MF_MT_FRAME_RATE,&w,&h)==MF_E_ATTRIBUTENOTFOUND)
            TRY(MFSetAttributeRatio(copy.Get(),MF_MT_FRAME_RATE,f.num,f.den));
        *full=copy.Detach();
        return S_OK;
    }
    HRESULT Set(bool encode, DWORD id, IMFMediaType *type, DWORD flags)
    {
        Guard g(lock);
        TRY(encode ? Alive() : Check());
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~MFT_SET_TYPE_TEST_ONLY) return E_INVALIDARG;
        // A test changes nothing and is answered at any time.
        if (!flags && (pending || ready || started))
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        Format format;
        ComPtr<IMFMediaType> copy, base, full;
        if (type && flags) { TRY(Complete(type,encode ? in : out,&full)); type=full.Get(); }
        if (type) {
            if (encode) {
                TRY(settings.Apply(type,&copy,&format));
                if (!flags) {
                    TRY(MFCreateMediaType(&base));
                    TRY(type->CopyAllItems(base.Get()));
                }
            } else TRY(Parse(type,false,&format));
            const Format &other = encode ? in : out;
            const Format &src = encode ? in : format;
            Format dst = encode ? format : out;
            // The output queue takes IDR pictures only. Give up a GOP nobody asked for.
            if (src.outputQueue && (encode ? input : output) && !dst.gopSet) {
                dst.gop=1;
                if (encode) format.gop=1;
                else if (!flags) out.gop=1;
            }
            if (src.outputQueue && (encode ? input : output) && (dst.jpeg || dst.gop!=1))
                return MF_E_INVALIDMEDIATYPE;
            if (src.scan && (encode ? input : output) && (encode ? format : out).gop<2)
                return MF_E_INVALIDMEDIATYPE;
            if ((encode ? in.texture : format.texture) && (encode ? format.profile : out.profile)==66 &&
                (encode ? input : output)) return MF_E_INVALIDMEDIATYPE;
            if ((encode ? input : output) && (other.w != format.w || other.h != format.h ||
                UINT64(other.num)*format.den != UINT64(format.num)*other.den)) return MF_E_INVALIDMEDIATYPE;
            if (!flags && !encode) { TRY(MFCreateMediaType(&copy)); TRY(type->CopyAllItems(copy.Get())); }
        }
        if (!flags) {
            const auto before=Current();
            slot.Close();
            if (encode) baseOutput=base;
            (encode ? output : input) = copy;
            (encode ? out : in) = format;
            Publish(before.Diff(Current()));
        }
        return S_OK;
    }
    HRESULT Type(bool encode, bool available, DWORD id, DWORD index, IMFMediaType **result)
    {
        Guard g(lock);
        TRY(encode!=available ? Alive() : Check());
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (index && (!encode || !available || index>2))
            return MF_E_NO_MORE_TYPES;
        ComPtr<IMFMediaType> type;
        TRY(MFCreateMediaType(&type));
        if (!available) {
            auto &active = encode ? output : input;
            if (!active) return MF_E_TRANSFORM_TYPE_NOT_SET;
            TRY(active->CopyAllItems(type.Get()));
        } else {
            TRY(type->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video));
            const GUID &codec=index==2 ? MFVideoFormat_MJPG : index==1 ? MFVideoFormat_HEVC : MFVideoFormat_H264;
            // Offer the codec in use as it was set. A pipeline that picks its
            // new type from this list otherwise loses the bitrate and profile.
            GUID current{};
            if (encode && baseOutput && SUCCEEDED(baseOutput->GetGUID(MF_MT_SUBTYPE,&current)) &&
                current==codec)
                TRY(baseOutput->CopyAllItems(type.Get()));
            TRY(type->SetGUID(MF_MT_SUBTYPE,encode ? codec : MFVideoFormat_NV12));
            if (encode && index==2) TRY(type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT,TRUE));
            TRY(type->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive));
            const Format &f = encode ? in : out;
            if (f.w) {
                TRY(MFSetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,f.w,f.h));
                TRY(MFSetAttributeRatio(type.Get(),MF_MT_FRAME_RATE,f.num,f.den));
                TRY(MFSetAttributeRatio(type.Get(),MF_MT_PIXEL_ASPECT_RATIO,1,1));
            }
        }
        *result = type.Detach();
        return S_OK;
    }
public:
    Encoder() { InterlockedIncrement(&objects); }
    ~Encoder() { if (events && !stopped) events->Shutdown(); InterlockedDecrement(&objects); }
    HRESULT Init()
    {
        TRY(MFCreateEventQueue(&events));
        TRY(MFCreateAttributes(&attrs,6));
        TRY(MFCreateAttributes(&inputAttrs,1));
#if SUNXI_MFT_ENABLE_AUTO_BIND_HINT
        TRY(inputAttrs->SetUINT32(MF_SA_D3D11_BINDFLAGS,D3D11_BIND_VIDEO_ENCODER));
#endif
        TRY(attrs->SetUINT32(MF_TRANSFORM_ASYNC, TRUE));
        TRY(attrs->SetUINT32(MF_SA_D3D11_AWARE, TRUE));
        TRY(attrs->SetGUID(MFT_TRANSFORM_CLSID_Attribute,CLSID_SunxiVeH264Encoder));
        return attrs->SetString(MFT_FRIENDLY_NAME_Attribute,L"Allwinner VE2 H.264 / HEVC / MJPEG Encoder");
    }
    STDMETHODIMP QueryInterface(REFIID id, void **p) override
    {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (id == IID_IUnknown || id == __uuidof(IMFTransform)) *p = static_cast<IMFTransform *>(this);
        else if (id == IID_ISunxiVeMappedInput) *p = static_cast<ISunxiVeMappedInput *>(this);
        else if (id == __uuidof(IMFMediaEventGenerator)) *p = static_cast<IMFMediaEventGenerator *>(this);
        else if (id == __uuidof(IMFShutdown)) *p = static_cast<IMFShutdown *>(this);
        else if (id == __uuidof(IMFAsyncCallback)) *p = static_cast<IMFAsyncCallback *>(this);
        else if (id == IID_IMediaEventEx || id == IID_IMediaEvent || id == IID_IDispatch)
            *p = static_cast<IMediaEventEx *>(this);
        else if (id == __uuidof(ICodecAPI)) *p = static_cast<ICodecAPI *>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&refs); if (!r) delete this; return r; }
    static void Ui4(VARIANT *v,UINT32 value) {
        *v={};
        V_VT(v)=VT_UI4;
        V_UI4(v)=value;
    }
    bool Busy() const { return started || pending || ready || drain; }
    HRESULT Configure(const CodecSettings &next, GUID **changed=nullptr, ULONG *count=nullptr,
                      bool defaults=false, bool live=false) {
        if (stopped) return MF_E_SHUTDOWN;
        if (Busy() && (!live || drain)) return MF_E_INVALIDREQUEST;
        if (!next.Valid()) return E_INVALIDARG;
        Format parsed;
        ComPtr<IMFMediaType> type;
        if (baseOutput) TRY(next.Apply(baseOutput.Get(),&type,&parsed));
        if (type && input && in.scan && parsed.gop<2) return MF_E_INVALIDMEDIATYPE;
        if (type && input && in.outputQueue && !parsed.gopSet) parsed.gop=1;
        if (type && input && in.outputQueue && (parsed.jpeg || parsed.gop!=1)) return MF_E_INVALIDMEDIATYPE;
        const UINT mask=Current().Diff(Snapshot(next,input ? &in : nullptr,type ? &parsed : nullptr,
                                                !defaults && forceNext));
        TRY(CopyChanges(mask,changed,count));
        if (baseOutput) {
            if (!live) slot.Close();
            out=parsed;
            output=type;
        }
        settings=next;
        if (defaults) forceNext=false;
        Publish(mask);
        return S_OK;
    }
    STDMETHODIMP IsSupported(const GUID *key) override {
        if (!key) return E_POINTER;
        if (Index(*key)<List) return S_OK;
        trace.Write("property %08lx is not supported",(unsigned long)key->Data1);
        return S_FALSE;
    }
    STDMETHODIMP IsModifiable(const GUID *key) override {
        Guard g(lock);
        if (stopped) return MF_E_SHUTDOWN;
        HRESULT hr=IsSupported(key);
        if (hr!=S_OK) return hr;
        if (*key==CODECAPI_AVEncVideoForceKeyFrame) return drain || (output && out.jpeg) ? S_FALSE : S_OK;
        if (output && (*key==CODECAPI_AVEncCommonQuality) != out.jpeg) return S_FALSE;
        return drain ? S_FALSE : S_OK;
    }
    STDMETHODIMP GetParameterRange(const GUID *key,VARIANT *lo,VARIANT *hi,VARIANT *step) override {
        if (!key || !lo || !hi || !step) return E_POINTER;
        Guard g(lock);
        if (stopped) return MF_E_SHUTDOWN;
        UINT i=Index(*key);
        if (i>=List) return E_NOTIMPL;
        if (i==Mode) return VFW_E_CODECAPI_ENUMERATED;
        const auto value=Current().value[i];
        Ui4(lo,value.minimum); Ui4(hi,value.maximum); Ui4(step,1);
        return S_OK;
    }
    STDMETHODIMP GetParameterValues(const GUID *key,VARIANT **values,ULONG *count) override {
        if (!key || !values || !count) return E_POINTER;
        *values=nullptr; *count=0;
        if (IsSupported(key)!=S_OK) return E_NOTIMPL;
        if (*key!=CODECAPI_AVEncCommonRateControlMode) return VFW_E_CODECAPI_LINEAR_RANGE;
        auto *modes=static_cast<VARIANT *>(CoTaskMemAlloc(2*sizeof(VARIANT)));
        if (!modes) return E_OUTOFMEMORY;
        Ui4(&modes[0],eAVEncCommonRateControlMode_CBR);
        Ui4(&modes[1],eAVEncCommonRateControlMode_UnconstrainedVBR);
        *values=modes; *count=2;
        return S_OK;
    }
    STDMETHODIMP GetDefaultValue(const GUID *key,VARIANT *v) override {
        if (!key || !v) return E_POINTER;
        if (*key==CODECAPI_AVEncCommonRateControlMode) Ui4(v,eAVEncCommonRateControlMode_UnconstrainedVBR);
        else if (*key==CODECAPI_AVEncCommonMeanBitRate) return VFW_E_CODECAPI_NO_DEFAULT;
        else if (*key==CODECAPI_AVEncMPVGOPSize) Ui4(v,1);
        else if (*key==CODECAPI_AVEncCommonQuality) Ui4(v,80);
        else if (*key==CODECAPI_AVEncVideoForceKeyFrame) Ui4(v,0);
        else return E_NOTIMPL;
        return S_OK;
    }
    STDMETHODIMP GetValue(const GUID *key,VARIANT *v) override {
        if (!key || !v) return E_POINTER;
        Guard g(lock);
        if (stopped) return MF_E_SHUTDOWN;
        UINT i=Index(*key);
        if (i>=List) return E_NOTIMPL;
        const auto x=Current().value[i].current;
        if ((i==Mode && x==UINT_MAX) || ((i==Quality || i==Rate) && !x))
            return VFW_E_CODECAPI_NO_CURRENT_VALUE;
        Ui4(v,x);
        return S_OK;
    }
    STDMETHODIMP SetValue(const GUID *key,VARIANT *v) override {
        return Change(key,v,nullptr,nullptr);
    }
    HRESULT Change(const GUID *key,VARIANT *v,GUID **changed,ULONG *count) {
        const HRESULT hr=Apply(key,v,changed,count);
        if (key && v) trace.Write("property %08lx = %lu (vt %u) -> 0x%08lx",(unsigned long)key->Data1,
                                  V_VT(v)==VT_UI4 ? V_UI4(v) : 0ul,V_VT(v),(unsigned long)hr);
        return hr;
    }
    HRESULT Apply(const GUID *key,VARIANT *v,GUID **changed,ULONG *count) {
        if (!key || !v) return E_POINTER;
        if (IsSupported(key)!=S_OK) return E_NOTIMPL;
        if (V_VT(v)!=VT_UI4) return E_INVALIDARG;
        Guard g(lock);
        CodecSettings next=settings;
        UINT32 x=V_UI4(v);
        if (*key==CODECAPI_AVEncVideoForceKeyFrame) {
            if (stopped) return MF_E_SHUTDOWN;
            if (drain) return MF_E_INVALIDREQUEST;
            if (output && out.jpeg) return E_INVALIDARG;
            if (forceNext!=(x!=0)) {
                TRY(CopyChanges(1u<<Force,changed,count));
                forceNext=x!=0;
                Publish(1u<<Force);
            }
            return S_OK;
        }
        if (*key==CODECAPI_AVEncCommonQuality) {
            if (!x || x>100 || (output && !out.jpeg)) return E_INVALIDARG;
            next.quality=x;
        } else if (output && out.jpeg) return E_INVALIDARG;
        else if (*key==CODECAPI_AVEncCommonRateControlMode) {
            if (x!=eAVEncCommonRateControlMode_CBR && x!=eAVEncCommonRateControlMode_UnconstrainedVBR)
                return E_INVALIDARG;
            next.mode=x;
        } else if (*key==CODECAPI_AVEncCommonMeanBitRate) {
            if (!x) return E_INVALIDARG;
            next.bps=x;
        } else {
            // Zero leaves the choice to the encoder. Browsers and recorders
            // ask for seconds between key frames: give the longest we have.
            next.gop=x>SUNXI_VE_ENC_GOP_MAX ? SUNXI_VE_ENC_GOP_MAX : x;
        }
        return Configure(next,changed,count,false,true);
    }
    STDMETHODIMP SetAllDefaults() override { Guard g(lock); return Configure({},nullptr,nullptr,true); }
    STDMETHODIMP RegisterForEvent(const GUID *key,LONG_PTR cookie) override {
        return Subscribe(key,cookie,true);
    }
    STDMETHODIMP UnregisterForEvent(const GUID *key) override { return Subscribe(key,0,false); }
    static HRESULT InitChanges(GUID **changed,ULONG *count) {
        if (changed) *changed=nullptr;
        if (count) *count=0;
        return changed && count ? S_OK : E_POINTER;
    }
    STDMETHODIMP SetValueWithNotify(const GUID *key,VARIANT *v,GUID **changed,ULONG *count) override {
        TRY(InitChanges(changed,count));
        return Change(key,v,changed,count);
    }
    STDMETHODIMP SetAllDefaultsWithNotify(GUID **changed,ULONG *count) override {
        TRY(InitChanges(changed,count));
        Guard g(lock);
        return Configure({},changed,count,true);
    }
    // Private ICodecAPI format: six little-endian words. Never call a
    // caller-supplied stream with the transform lock held.
    static constexpr UINT32 SettingsMagic=0x43324556u; // VE2C
    STDMETHODIMP GetAllSettings(IStream *stream) override {
        if (!stream) return E_POINTER;
        CodecSettings snapshot;
        {
            Guard g(lock);
            if (stopped) return MF_E_SHUTDOWN;
            snapshot=settings;
        }
        const UINT32 words[]={SettingsMagic,1u,snapshot.mode,snapshot.bps,snapshot.gop,snapshot.quality};
        ULONG written=0;
        TRY(stream->Write(words,sizeof(words),&written));
        return written==sizeof(words) ? S_OK : STG_E_WRITEFAULT;
    }
    HRESULT Restore(IStream *stream,GUID **changed,ULONG *count) {
        if (!stream) return E_POINTER;
        {
            Guard g(lock);
            if (stopped) return MF_E_SHUTDOWN;
            if (Busy()) return MF_E_INVALIDREQUEST;
        }
        UINT32 words[6]={};
        ULONG got=0;
        TRY(stream->Read(words,sizeof(words),&got));
        if (got!=sizeof(words)) return STG_E_READFAULT;
        if (words[0]!=SettingsMagic || words[1]!=1u) return STG_E_INVALIDHEADER;
        Guard g(lock);
        return Configure({words[2],words[3],words[4],words[5]},changed,count);
    }
    STDMETHODIMP SetAllSettings(IStream *stream) override { return Restore(stream,nullptr,nullptr); }
    STDMETHODIMP SetAllSettingsWithNotify(IStream *stream,GUID **changed,ULONG *count) override {
        TRY(InitChanges(changed,count));
        return Restore(stream,changed,count);
    }
    STDMETHODIMP GetStreamLimits(DWORD *a,DWORD *b,DWORD *c,DWORD *d) override
    {
        if (!a || !b || !c || !d) return E_POINTER;
        *a = *b = *c = *d = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamCount(DWORD *i,DWORD *o) override
    { if (!i || !o) return E_POINTER; *i = *o = 1; return S_OK; }
    STDMETHODIMP GetStreamIDs(DWORD,DWORD *,DWORD,DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO *i) override
    {
        Guard g(lock); TRY(Check());
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!i) return E_POINTER;
        *i = {};
        i->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES|MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER|MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE;
        i->cbSize = in.pitch * (in.h + in.h/2);
        return S_OK;
    }
    STDMETHODIMP GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO *i) override
    {
        Guard g(lock); TRY(Check());
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!i) return E_POINTER;
        *i = {};
        i->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES|MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER|MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        return S_OK;
    }
    STDMETHODIMP GetAttributes(IMFAttributes **a) override { return attrs.CopyTo(a); }
    STDMETHODIMP GetInputStreamAttributes(DWORD id,IMFAttributes **a) override {
        if (!a) return E_POINTER;
        *a=nullptr;
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        Guard g(lock);
        return stopped ? MF_E_SHUTDOWN : inputAttrs.CopyTo(a);
    }
    STDMETHODIMP GetOutputStreamAttributes(DWORD,IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD,DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputAvailableType(DWORD id,DWORD i,IMFMediaType **t) override { return Type(false,true,id,i,t); }
    STDMETHODIMP GetOutputAvailableType(DWORD id,DWORD i,IMFMediaType **t) override { return Type(true,true,id,i,t); }
    STDMETHODIMP SetInputType(DWORD i,IMFMediaType *t,DWORD f) override {
        const HRESULT hr=Set(false,i,t,f);
        trace.Type("input type",t,f,hr);
        return hr;
    }
    STDMETHODIMP SetOutputType(DWORD i,IMFMediaType *t,DWORD f) override {
        const HRESULT hr=Set(true,i,t,f);
        trace.Type("output type",t,f,hr);
        return hr;
    }
    STDMETHODIMP GetInputCurrentType(DWORD id,IMFMediaType **t) override { return Type(false,false,id,0,t); }
    STDMETHODIMP GetOutputCurrentType(DWORD id,IMFMediaType **t) override { return Type(true,false,id,0,t); }
    STDMETHODIMP GetInputStatus(DWORD id,DWORD *flags) override
    {
        Guard g(lock); TRY(Check());
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!flags) return E_POINTER;
        *flags = (requested || (credit && !drain)) && (!in.outputQueue || slot.CanQueue()) ? MFT_INPUT_STATUS_ACCEPT_DATA : 0;
        return S_OK;
    }
    STDMETHODIMP GetOutputStatus(DWORD *flags) override
    {
        Guard g(lock); TRY(Check());
        if (!flags) return E_POINTER;
        *flags = ready ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        return S_OK;
    }
    STDMETHODIMP SetOutputBounds(LONGLONG,LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD,IMFMediaEvent *) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE msg, ULONG_PTR arg) override
    {
        const HRESULT hr=Message(msg,arg);
        trace.Write("message 0x%08x -> 0x%08lx",(unsigned)msg,(unsigned long)hr);
        return hr;
    }
    HRESULT Message(MFT_MESSAGE_TYPE msg, ULONG_PTR arg)
    {
        Guard g(lock); TRY(Check());
        switch (msg) {
        case MFT_MESSAGE_SET_D3D_MANAGER:
            if (pending || ready) return MF_E_NOTACCEPTING;
            if (!arg) { manager.Reset(); return S_OK; }
            return reinterpret_cast<IUnknown *>(arg)->QueryInterface(IID_PPV_ARGS(manager.ReleaseAndGetAddressOf()));
        case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
            if (!input || !output) return MF_E_TRANSFORM_TYPE_NOT_SET;
            if (drain) return MF_E_NOTACCEPTING;
            started = true; credit = false;
            return Pump();
        case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
            requested = started = false;
            return S_OK;
        case MFT_MESSAGE_NOTIFY_END_STREAMING:
            Reset(); slot.Close(); return S_OK;
        case MFT_MESSAGE_COMMAND_FLUSH:
            Reset(); return S_OK;
        case MFT_MESSAGE_COMMAND_DRAIN:
            credit = requested; requested = false; drain = true; return Pump();
        case MFT_MESSAGE_COMMAND_MARKER:
            if (marker) return MF_E_NOTACCEPTING;
            marker = true; markerValue = arg; return Pump();
        default: return S_OK;
        }
    }
    STDMETHODIMP AcquireInput(IMFMediaBuffer **buffer,UINT *stride,UINT *uv) override
    {
        if (!buffer || !stride || !uv) return E_POINTER;
        *buffer=nullptr;
        Guard g(lock); TRY(Check());
        if (!requested || drain || pending || ready) return MF_E_NOTACCEPTING;
        if (in.texture || in.upload || in.inplace) return MF_E_INVALIDREQUEST;
        Format source=in;
        source.jpeg=out.jpeg;
        return slot.Acquire(source,buffer,stride,uv);
    }
    STDMETHODIMP ProcessInput(DWORD id,IMFSample *s,DWORD flags) override
    {
        const HRESULT hr=Input(id,s,flags);
        if (FAILED(hr)) trace.Write("input sample -> 0x%08lx (requested %d drain %d pending %d ready %d)",
                                    (unsigned long)hr,requested,drain,pending!=nullptr,ready!=nullptr);
        return hr;
    }
    HRESULT Input(DWORD id,IMFSample *s,DWORD flags)
    {
        Guard g(lock); TRY(Check());
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!s) return E_POINTER;
        if (flags) return E_INVALIDARG;
        if (!input || !output) return MF_E_TRANSFORM_TYPE_NOT_SET;
        if ((!requested && !credit) || drain || pending || ready) return MF_E_NOTACCEPTING;
        if (in.outputQueue && !slot.CanQueue()) return MF_E_NOTACCEPTING;
        TRY(slot.Validate(s));
        ComPtr<IMFAsyncResult> job;
        TRY(MFCreateAsyncResult(nullptr,this,nullptr,&job));
        TRY(MFPutWorkItemEx(MFASYNC_CALLBACK_QUEUE_MULTITHREADED,job.Get()));
        // Bind the one-shot request only after accepting this input. A later
        // SetValue applies to the following sample even if Invoke is pending.
        forceQueued = forceNext;
        queuedFormat = out;
        ClearForce();
        requested = credit = false;
        started = true;
        queued = s;
        pending = job.Get();
        return S_OK;
    }
    STDMETHODIMP GetParameters(DWORD *,DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult *job) override
    {
        Guard g(lock);
        if (stopped || job != pending) return S_OK;
        pending = nullptr;
        // Release our input reference before signalling output. MF may keep
        // the work item alive after Invoke, pinning a slot across NeedInput.
        HRESULT hr = slot.Encode(queued.Get(),manager.Get(),in,queuedFormat,forceQueued,&ready);
        forceQueued=false;
        queued.Reset();
        if (SUCCEEDED(hr)) return Signal(METransformHaveOutput);
        Reset();
        slot.Close();
        return events->QueueEventParamVar(MEError,GUID_NULL,hr,nullptr);
    }
    STDMETHODIMP ProcessOutput(DWORD flags,DWORD n,MFT_OUTPUT_DATA_BUFFER *o,DWORD *status) override
    {
        Guard g(lock); TRY(Check());
        if (!o || !status) return E_POINTER;
        if (flags || n != 1 || o->dwStreamID || o->pSample) return E_INVALIDARG;
        *status = o->dwStatus = 0; o->pEvents = nullptr;
        if (!ready) return MF_E_TRANSFORM_NEED_MORE_INPUT;
        o->pSample = ready.Detach();
        return Pump();
    }
    STDMETHODIMP GetEvent(DWORD f,IMFMediaEvent **e) override { return events->GetEvent(f,e); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *c,IUnknown *s) override { return events->BeginGetEvent(c,s); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult *r,IMFMediaEvent **e) override { return events->EndGetEvent(r,e); }
    STDMETHODIMP QueueEvent(MediaEventType t,REFGUID g,HRESULT hr,const PROPVARIANT *p) override
    { return events->QueueEventParamVar(t,g,hr,p); }
    STDMETHODIMP Shutdown() override
    {
        Guard g(lock);
        if (!stopped) {
            StopNotifications();
            Reset();
            slot.Close();
            manager.Reset();
            events->Shutdown();
        }
        return S_OK;
    }
    STDMETHODIMP GetShutdownStatus(MFSHUTDOWN_STATUS *s) override
    {
        Guard g(lock);
        if (!s) return E_POINTER;
        if (!stopped) return MF_E_INVALIDREQUEST;
        *s = MFSHUTDOWN_COMPLETED;
        return S_OK;
    }
};

class Factory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID id,void **p) override
    {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (id != IID_IUnknown && id != IID_IClassFactory) return E_NOINTERFACE;
        *p = static_cast<IClassFactory *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { InterlockedIncrement(&objects); return 2; }
    STDMETHODIMP_(ULONG) Release() override { InterlockedDecrement(&objects); return 1; }
    STDMETHODIMP CreateInstance(IUnknown *outer,REFIID id,void **p) override
    {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        Encoder *enc = new(std::nothrow) Encoder;
        if (!enc) return E_OUTOFMEMORY;
        HRESULT hr = enc->Init();
        if (SUCCEEDED(hr)) hr = enc->QueryInterface(id,p);
        enc->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL enable) override { if (enable) AddRef(); else Release(); return S_OK; }
};
static Factory factory;
extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID cls,REFIID id,void **p)
{
    if (cls != CLSID_SunxiVeH264Encoder) return CLASS_E_CLASSNOTAVAILABLE;
    return factory.QueryInterface(id,p);
}
extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    return InterlockedCompareExchange(&objects,0,0) ? S_FALSE : S_OK;
}

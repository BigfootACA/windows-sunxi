/* SPDX-License-Identifier: GPL-2.0-or-later */
/* VE2 encoder media-type parsing, DMA mapping slot management and picture submission. */
#define VE_ENCODER_DEFINE_GUIDS
#include "ve_encoder_internal.h"

LONG objects = 0;

// APP_NV12, APP_INPLACE and SUBMIT can complete the IOCTL successfully
// while reporting a failed picture in the returned NTSTATUS. Match the
// Win32 error from MAP_PAIR for the same common-buffer allocation failure.
static HRESULT CheckPicture(const SUNXI_VE_ENC_NV12_OUT &reply, ULONG capacity)
{
    constexpr LONG insufficientResources = static_cast<LONG>(0xc000009au);
    if (reply.Status == insufficientResources)
        return HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES);
    if (reply.Status < 0) return HRESULT_FROM_NT(reply.Status);
    if (reply.Status || reply.BitstreamBytes <= reply.HeaderBytes ||
        reply.BitstreamBytes > capacity) return E_FAIL;
    return S_OK;
}

// The spacing is a maximum, so a shorter GOP satisfies any larger request.
// Most applications name none: all-IDR would cost them half the quality.
static void SetGop(IMFMediaType *type, Format *f)
{
    UINT32 spacing=SUNXI_VE_ENC_GOP_MAX;
    f->gopSet=SUCCEEDED(type->GetUINT32(MF_MT_MAX_KEYFRAME_SPACING,&spacing));
    if (!f->gopSet && MFGetAttributeUINT32(type,MF_MT_ALL_SAMPLES_INDEPENDENT,FALSE)) spacing=1;
    if (!spacing || f->profile==66 || f->w>SUNXI_VE_ENC_GOP_MAX_WIDTH || f->h>SUNXI_VE_ENC_GOP_MAX_HEIGHT)
        spacing=1;
    if (spacing>SUNXI_VE_ENC_GOP_MAX) spacing=SUNXI_VE_ENC_GOP_MAX;
    f->gop=spacing;
}

HRESULT Parse(IMFMediaType *type, bool output, Format *f)
{
    GUID major, sub;
    // Decoders label progressive video "mixed", because single frames may be
    // interlaced. Refusing that input makes MF insert a converter in front.
    const UINT32 scan = MFGetAttributeUINT32(type, MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(type->GetMajorType(&major)) || major != MFMediaType_Video ||
        FAILED(type->GetGUID(MF_MT_SUBTYPE, &sub)) || (output ? sub!=MFVideoFormat_H264 &&
            sub!=MFVideoFormat_HEVC && sub!=MFVideoFormat_MJPG : sub!=MFVideoFormat_NV12) ||
        FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &f->w, &f->h)) ||
        f->w < 16 || f->w > SUNXI_VE_ENC_MAX_WIDTH || f->h < 16 || f->h > SUNXI_VE_ENC_MAX_HEIGHT ||
        ((f->w | f->h) & 1) ||
        (scan != MFVideoInterlace_Progressive && (output || scan != MFVideoInterlace_MixedInterlaceOrProgressive)))
        return MF_E_INVALIDMEDIATYPE;
    HRESULT hr = MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &f->num, &f->den);
    if (hr == MF_E_ATTRIBUTENOTFOUND) { f->num = 30; f->den = 1; }
    else if (FAILED(hr) || !f->num || !f->den || f->num > 240ull * f->den) return MF_E_INVALIDMEDIATYPE;
    if (output) {
        f->bps=MFGetAttributeUINT32(type,MF_MT_AVG_BITRATE,0);
        UINT32 vui=0;
        hr=type->GetUINT32(SUNXI_VE_VUI_TIMING,&vui);
        if (hr!=MF_E_ATTRIBUTENOTFOUND && (FAILED(hr) || vui>1)) return MF_E_INVALIDMEDIATYPE;
        if (vui) {
            VE_ENC_RATE timing{};
            if (sub==MFVideoFormat_MJPG || !VeRateTiming(&timing,f->num,f->den))
                return MF_E_INVALIDMEDIATYPE;
            f->vui=true;
        }
        UINT32 mode=0;
        hr=type->GetUINT32(SUNXI_VE_RATE_CONTROL_MODE,&mode);
        if (sub==MFVideoFormat_MJPG) {
            if (hr!=MF_E_ATTRIBUTENOTFOUND || f->bps ||
                MFGetAttributeUINT32(type,MF_MT_MAX_KEYFRAME_SPACING,1)>1 ||
                MFGetAttributeUINT32(type,MF_MT_MPEG2_PROFILE,0)) return MF_E_INVALIDMEDIATYPE;
            f->jpeg=true;
            f->profile=0;
            return S_OK;
        }
        if (hr!=MF_E_ATTRIBUTENOTFOUND) {
            VE_ENC_RATE rate{};
            if (FAILED(hr) || mode!=0 || !VeRateInit(&rate,f->bps,f->num,f->den))
                return MF_E_INVALIDMEDIATYPE;
            f->cbr=true;
        }
        if (sub==MFVideoFormat_HEVC) {
            f->hevc=true;
            f->profile=MFGetAttributeUINT32(type,MF_MT_MPEG2_PROFILE,1);
            if (f->profile!=1) return MF_E_INVALIDMEDIATYPE;
            SetGop(type,f);
            return S_OK;
        }
        f->profile = MFGetAttributeUINT32(type, MF_MT_MPEG2_PROFILE, 77);
        if (f->profile != 66 && f->profile != 77 && f->profile != 100) return MF_E_INVALIDMEDIATYPE;
        SetGop(type,f);
    } else {
        UINT32 texture=0;
        hr=type->GetUINT32(SUNXI_VE_DIRECT_TEXTURE,&texture);
        if (hr!=MF_E_ATTRIBUTENOTFOUND && (FAILED(hr) || texture>1)) return MF_E_INVALIDMEDIATYPE;
        f->texture=texture!=0;
        f->allowBinding=hr==MF_E_ATTRIBUTENOTFOUND;
        UINT32 queue=0;
        hr=type->GetUINT32(SUNXI_VE_OUTPUT_QUEUE,&queue);
        if (hr!=MF_E_ATTRIBUTENOTFOUND && (FAILED(hr) || queue>1)) return MF_E_INVALIDMEDIATYPE;
        if (queue && (!f->texture || f->w>1920 || f->h>1088)) return MF_E_INVALIDMEDIATYPE;
        f->outputQueue=queue!=0;
        f->scan=MFGetAttributeUINT32(type,SUNXI_VE_SCAN_RESERVE,FALSE)!=0;
        f->upload=MFGetAttributeUINT32(type,SUNXI_VE_MAPPED_UPLOAD,FALSE)!=0;
        f->timing=MFGetAttributeUINT32(type,SUNXI_VE_TIMING,FALSE)!=0;
        f->inplace=MFGetAttributeUINT32(type,SUNXI_VE_INPLACE,FALSE)!=0;
        if (f->inplace && (f->texture || f->upload || f->scan)) return MF_E_INVALIDMEDIATYPE;
        if ((f->scan && f->texture) || (f->upload && (f->texture || f->scan))) return MF_E_INVALIDMEDIATYPE;
        f->pitch = MFGetAttributeUINT32(type, MF_MT_DEFAULT_STRIDE, f->w);
        if (f->pitch < f->w || f->pitch > SUNXI_VE_ENC_MAX_STRIDE) return MF_E_INVALIDMEDIATYPE;
    }
    return S_OK;
}

bool Slot::Window(unsigned i, bool queued, DWORD &offset) const
{
    offset=0;
    if (InterlockedCompareExchange(&owner->pins[i],0,0)) return false;
    if (!InterlockedCompareExchange(&owner->readers[i],0,0)) return true;
    if (!queued || cursor[i]>owner->maps[i].BitstreamCapacity-SUNXI_VE_ENC_QUEUE_TAIL)
        return false;
    offset=cursor[i];
    return true;
}

// A generic MF client may pass either CPU memory or a DXGI surface.
// Trust the decoder for the padded bottom rows only when it marked
// that exact slice safe. Untagged textures must need no padding.
bool Slot::BoundTexture(IMFSample *sample, const Format &f, const Format &out)
{
#if !SUNXI_MFT_ENABLE_AUTO_BIND_HINT
    (void)sample;
    (void)f;
    (void)out;
    return false;
#else
    if (!f.allowBinding || f.upload || f.inplace || f.scan || out.profile==66 ||
        (f.w&15u) || (f.h&7u) || !GetModuleHandleW(SunxiVeGpuUmd)) return false;
    if ((f.h&15u) && MFGetAttributeUINT32(sample,SUNXI_VIDEO_DIRECT_OUTPUT,0)!=2) return false;
    DWORD count=0;
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFDXGIBuffer> dx;
    ComPtr<ID3D11Texture2D> image;
    UINT slice;
    if (FAILED(sample->GetBufferCount(&count)) || count!=1 ||
        FAILED(sample->GetBufferByIndex(0,&buffer)) || FAILED(buffer.As(&dx)) ||
        FAILED(dx->GetResource(IID_PPV_ARGS(&image))) || FAILED(dx->GetSubresourceIndex(&slice)))
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    image->GetDesc(&desc);
    return desc.Format==DXGI_FORMAT_NV12 && desc.MipLevels==1 && slice<desc.ArraySize &&
           desc.SampleDesc.Count==1 && desc.Width==f.w && desc.Height==((f.h+15u)&~15u) &&
           (desc.BindFlags&D3D11_BIND_VIDEO_ENCODER);
#endif
}

HRESULT Slot::Select(const Format &f, bool pair)
{
    if (!owner) TRY(Open(f,pair));
    if (pair && owner->count!=2) return MF_E_INVALIDREQUEST;
    for (unsigned i=0;i<owner->count;++i) {
        DWORD offset;
        if (!Window(i,f.outputQueue,offset)) continue;
        index=i;
        map=owner->maps[i];
        streamOffset=offset;
        map.MappingId+=offset/SUNXI_VE_ENC_QUEUE_PAGE;
        map.BitstreamCapacity-=offset;
        return S_OK;
    }
    return MF_E_NOTACCEPTING;
}

HRESULT Slot::Open(const Format &f, bool pair)
{
    ComPtr<Mapping> mapping;
    mapping.Attach(new(std::nothrow) Mapping);
    if (!mapping) return E_OUTOFMEMORY;
    HANDLE &handle=mapping->handle;
    ULONG n = 0;
    auto *id = const_cast<GUID *>(&GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC);
    if (CM_Get_Device_Interface_List_SizeW(&n,id,nullptr,CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        n < 2) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    WCHAR *path = new(std::nothrow) WCHAR[n];
    if (!path) return E_OUTOFMEMORY;
    if (CM_Get_Device_Interface_ListW(id,nullptr,path,n,CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !*path) {
        delete[] path;
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    }
    // Only CPU-writable input mappings require a read/write handle.
    const bool app=!pair;
    const bool writeOnly=app || f.texture;
    handle = CreateFileW(path,writeOnly ? GENERIC_WRITE : GENERIC_READ|GENERIC_WRITE,
                         writeOnly ? FILE_SHARE_WRITE : 0,nullptr,OPEN_EXISTING,0,nullptr);
    DWORD error = GetLastError();
    delete[] path;
    if (handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(error);
    if (app) {
        auto &entry=mapping->maps[0];
        entry.Stride=f.w;
        entry.UvOffset=f.w*f.h;
        entry.InputBytes=entry.UvOffset*3/2;
        entry.BitstreamCapacity=SUNXI_VE_ENC_MAX_BITSTREAM;
        if (!f.inplace) {
            mapping->raw.reset(new(std::nothrow) BYTE[sizeof(SUNXI_VE_ENC_NV12_IN)+entry.InputBytes]);
            if (!mapping->raw) return E_OUTOFMEMORY;
        }
        const ULONG capacity = f.inplace && entry.InputBytes > entry.BitstreamCapacity ?
            entry.InputBytes : entry.BitstreamCapacity;
        mapping->coded.reset(new(std::nothrow) BYTE[sizeof(SUNXI_VE_ENC_NV12_OUT)+capacity]);
        if (!mapping->coded) return E_OUTOFMEMORY;
        entry.BitstreamVa=reinterpret_cast<ULONG_PTR>(mapping->coded.get()+sizeof(SUNXI_VE_ENC_NV12_OUT));
        entry.InputVa=f.inplace ? entry.BitstreamVa :
            reinterpret_cast<ULONG_PTR>(mapping->raw.get()+sizeof(SUNXI_VE_ENC_NV12_IN));
        mapping->count=1;
        owner=mapping;
        return S_OK;
    }
    SUNXI_VE_ENC_JPEG_MAP_IN dims{{f.w, f.h},f.quality};
    DWORD got = 0;
    DWORD count=pair ? 2 : 1;
    DWORD size=count*sizeof(SUNXI_VE_ENC_MAP_OUT);
    const DWORD code=f.outputQueue ? (f.hevc ? IOCTL_SUNXI_VE_ENC_HEVC_QUEUE : IOCTL_SUNXI_VE_ENC_AVC_QUEUE) :
                     f.texture ? (f.jpeg ? IOCTL_SUNXI_VE_ENC_JPEG_STREAM :
                                  f.hevc ? IOCTL_SUNXI_VE_ENC_HEVC_STREAM : IOCTL_SUNXI_VE_ENC_APP_STREAM)
                               : f.jpeg ? IOCTL_SUNXI_VE_ENC_JPEG_PAIR : IOCTL_SUNXI_VE_ENC_MAP_PAIR;
    if (!DeviceIoControl(handle,code,
                         &dims,code==IOCTL_SUNXI_VE_ENC_JPEG_STREAM ? sizeof(dims) : sizeof(dims.Dimensions),
                         mapping->maps,size,&got,nullptr))
        return HRESULT_FROM_WIN32(GetLastError());
    if (f.texture && f.jpeg) mapping->jpegQuality=f.quality;
    mapping->count=count;
    if (got!=size) return E_UNEXPECTED;
    for (UINT i=0;i<count;++i) {
        const auto &entry=mapping->maps[i];
        if (!entry.MappingId || !SunxiVeMappingFits(entry.BitstreamVa,entry.BitstreamCapacity) ||
            entry.BitstreamCapacity > SUNXI_VE_ENC_MAX_BITSTREAM) return E_UNEXPECTED;
        if (f.outputQueue && entry.BitstreamCapacity!=SUNXI_VE_ENC_MAX_BITSTREAM) return E_UNEXPECTED;
        if (f.texture) {
            if (entry.InputVa || entry.Stride || entry.UvOffset || entry.InputBytes) return E_UNEXPECTED;
        } else if (!SunxiVeMappingFits(entry.InputVa,entry.InputBytes) || entry.Stride != ((f.w + 15) & ~15u) ||
                   entry.UvOffset != entry.Stride * ((f.h + 15) & ~15u) ||
                   entry.InputBytes < entry.UvOffset + entry.Stride * (f.h/2)) return E_UNEXPECTED;
    }
    owner=mapping;
    return S_OK;
}

HRESULT Slot::Texture(IMFDXGIBuffer *dx, IMFDXGIDeviceManager *mgr, const Format &f)
{
    ComPtr<ID3D11Texture2D> image;
    TRY(dx->GetResource(IID_PPV_ARGS(&image)));
    UINT slice = 0;
    TRY(dx->GetSubresourceIndex(&slice));
    D3D11_TEXTURE2D_DESC desc{};
    image->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || desc.MipLevels != 1 || slice >= desc.ArraySize ||
        desc.SampleDesc.Count != 1 || desc.Width < f.w || desc.Height < f.h ||
        desc.Width > ((f.w + 255u)&~255u) || desc.Height > ((f.h + 255u)&~255u)) return MF_E_INVALIDMEDIATYPE;
    ComPtr<ID3D11Device> device;
    image->GetDevice(&device);
    if (!mgr) return MF_E_NOT_INITIALIZED;
    HANDLE token = nullptr;
    TRY(mgr->OpenDeviceHandle(&token));
    ComPtr<ID3D11Device> current;
    HRESULT hr = mgr->LockDevice(token, IID_PPV_ARGS(&current), TRUE);
    if (SUCCEEDED(hr)) {
        hr = current.Get() == device.Get() ? ReadTexture(device.Get(), image.Get(), desc, slice, f) : MF_E_INVALIDREQUEST;
        mgr->UnlockDevice(token, FALSE);
    }
    mgr->CloseDeviceHandle(token);
    return hr;
}

HRESULT Slot::ReadTexture(ID3D11Device *device, ID3D11Texture2D *image, D3D11_TEXTURE2D_DESC desc,
                          UINT slice, const Format &f)
{
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) return E_FAIL;
    if (staging) {
        D3D11_TEXTURE2D_DESC old{};
        staging->GetDesc(&old);
        ComPtr<ID3D11Device> stagingDevice;
        staging->GetDevice(&stagingDevice);
        if (old.Width != desc.Width || old.Height != desc.Height || stagingDevice.Get() != device) staging.Reset();
    }
    if (!staging) {
        desc.BindFlags = desc.MiscFlags = 0;
        desc.ArraySize = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        TRY(device->CreateTexture2D(&desc, nullptr, &staging));
    }
    ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, image, slice, nullptr);
    D3D11_MAPPED_SUBRESOURCE resource{};
    TRY(ctx->Map(staging.Get(),0,D3D11_MAP_READ,0,&resource));
    HRESULT hr = Destination(f).Copy(static_cast<BYTE *>(resource.pData),
        size_t(resource.RowPitch)*(desc.Height + desc.Height/2),resource.RowPitch,desc.Height);
    ctx->Unmap(staging.Get(),0);
    return hr;
}

HRESULT Slot::Load(IMFSample *s, IMFDXGIDeviceManager *mgr, const Format &f)
{
    ComPtr<IMFMediaBuffer> buffer;
    TRY(s->GetBufferByIndex(0,&buffer));
    ComPtr<IMFDXGIBuffer> dx;
    if (SUCCEEDED(buffer.As(&dx))) return Texture(dx.Get(),mgr,f);
    return Destination(f).Load(s,f.pitch);
}

void Slot::Close()
{
    staging.Reset();
    bridge.Reset();
    reservation.Reset();
    owner.Reset();
    map = {};
    cursor[0]=cursor[1]=streamOffset=0;
    bindUnavailable=false;
    intraOnly=false;
    ResetRate();
}

HRESULT Slot::Acquire(const Format &f, IMFMediaBuffer **buffer, UINT *stride, UINT *uv)
{
    if (owner && owner->autoTexture) Close();
    if (reservation) {
        if (lookahead) return MF_E_NOTACCEPTING;
        const UINT next=index^1u;
        if (InterlockedCompareExchange(&owner->pins[next],0,0)) return MF_E_NOTACCEPTING;
        lookahead.Attach(new(std::nothrow) DmaBuffer(owner.Get(),next,0));
        if (!lookahead) return E_OUTOFMEMORY;
        *stride=owner->maps[next].Stride;
        *uv=owner->maps[next].UvOffset;
        return lookahead.CopyTo(buffer);
    }
    TRY(Select(f,true));
    reservation.Attach(new(std::nothrow) DmaBuffer(owner.Get(),index,0));
    if (!reservation) return E_OUTOFMEMORY;
    *stride=map.Stride;
    *uv=map.UvOffset;
    return reservation.CopyTo(buffer);
}

HRESULT Slot::Validate(IMFSample *s)
{
    if (!reservation) return S_OK;
    // Input and bitstream use disjoint allocations. Filling the next
    // input is safe during readback, submitting it must wait.
    if (InterlockedCompareExchange(&owner->readers[index],0,0)) return MF_E_NOTACCEPTING;
    DWORD count, length;
    ComPtr<IMFMediaBuffer> b;
    TRY(s->GetBufferCount(&count));
    if (count!=1) return E_INVALIDARG;
    TRY(s->GetBufferByIndex(0,&b));
    if (b.Get()!=reservation.Get()) return E_INVALIDARG;
    TRY(b->GetCurrentLength(&length));
    return length==map.InputBytes ? S_OK : MF_E_BUFFERTOOSMALL;
}

HRESULT Slot::SubmitTexture(IMFSample *sample, IMFDXGIDeviceManager *mgr, const Format &f,
                            const SUNXI_VE_ENC_SUBMIT_IN &req, SUNXI_VE_ENC_NV12_OUT &reply)
{
    if (!mgr) return MF_E_NOT_INITIALIZED;
    ComPtr<IMFMediaBuffer> buf;
    ComPtr<IMFDXGIBuffer> dx;
    ComPtr<ID3D11Texture2D> image;
    UINT slice;
    TRY(sample->GetBufferByIndex(0,&buf));
    TRY(buf.As(&dx));
    TRY(dx->GetResource(IID_PPV_ARGS(&image)));
    TRY(dx->GetSubresourceIndex(&slice));
    D3D11_TEXTURE2D_DESC desc{};
    image->GetDesc(&desc);
    if (desc.Format!=DXGI_FORMAT_NV12 || desc.MipLevels!=1 || slice>=desc.ArraySize ||
        desc.SampleDesc.Count!=1 || desc.Width!=((f.w+15u)&~15u) || desc.Height!=((f.h+15u)&~15u) ||
        !(desc.BindFlags&D3D11_BIND_VIDEO_ENCODER)) return MF_E_INVALIDMEDIATYPE;
    ComPtr<ID3D11Device> dev, current;
    image->GetDevice(&dev);
    HANDLE token;
    TRY(mgr->OpenDeviceHandle(&token));
    HRESULT hr=mgr->LockDevice(token,IID_PPV_ARGS(&current),TRUE);
    if (FAILED(hr)) { mgr->CloseDeviceHandle(token); return hr; }
    struct Unlock {
        IMFDXGIDeviceManager *mgr; HANDLE token;
        ~Unlock() { mgr->UnlockDevice(token,FALSE); mgr->CloseDeviceHandle(token); }
    } unlock{mgr,token};
    if (current.Get()!=dev.Get() || !GetModuleHandleW(SunxiVeGpuUmd)) return MF_E_INVALIDREQUEST;
    if (bridge) {
        ComPtr<ID3D11Device> old;
        bridge->GetDevice(&old);
        if (old.Get()!=dev.Get()) bridge.Reset();
    }
    if (!bridge) {
        ComPtr<ID3D11VideoDevice> video;
        TRY(dev.As(&video));
        D3D11_VIDEO_DECODER_DESC decoder={{0x1b81be68,0xa0c7,0x11d3,{0xb9,0x84,0,0xc0,0x4f,0x2e,0x73,0xc5}},
                                           320,240,DXGI_FORMAT_NV12};
        D3D11_VIDEO_DECODER_CONFIG config{};
        TRY(video->GetVideoDecoderConfig(&decoder,0,&config));
        TRY(video->CreateVideoDecoder(&decoder,&config,&bridge));
    }
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoContext> vc;
    dev->GetImmediateContext(&ctx);
    TRY(ctx.As(&vc));
    struct { UINT64 id; UINT slice,width,height,qp,flags,reserved; }
        in{req.MappingId,slice,desc.Width,desc.Height,req.Qp,req.Flags,0};
    struct { UINT pitch,rows,bytes,headers; } out{};
    ID3D11Resource *resource=image.Get();
    D3D11_VIDEO_DECODER_EXTENSION ext{0x32455653,&in,sizeof(in),&out,sizeof(out),1,&resource};
    TRY(vc->DecoderExtension(bridge.Get(),&ext));
    if (out.rows!=desc.Height || out.pitch<desc.Width || (out.pitch&15u)) return E_UNEXPECTED;
    reply.BitstreamBytes=out.bytes;
    reply.HeaderBytes=out.headers;
    return S_OK;
}

HRESULT Slot::Encode(IMFSample *input, IMFDXGIDeviceManager *mgr, Format f, const Format &out,
                     bool forceKey, IMFSample **result)
{
    LONGLONG time, duration;
    TRY(input->GetSampleTime(&time));
    if (FAILED(input->GetSampleDuration(&duration))) duration = 10000000LL * f.den / f.num;
    const bool direct=reservation!=nullptr;
    LARGE_INTEGER t0{},t1{},t2{},t3{},t4{};
    if (f.timing) QueryPerformanceCounter(&t0);
    if (f.scan && (!direct || out.gop<2)) return MF_E_INVALIDREQUEST;
    if (direct) {
        TRY(Validate(input));
    } else {
        // Auto-bound sessions never export mapped bitstream pages.
        // A later CPU sample can therefore close this mapping safely.
        const bool automatic=mgr && !bindUnavailable && (!owner || owner->autoTexture || owner->coded) &&
                             BoundTexture(input,f,out);
        if (owner && owner->autoTexture && !automatic) Close();
        if (automatic && owner && owner->coded) Close();
        Format source=f;
        source.hevc=out.hevc;
        source.jpeg=out.jpeg;
        source.quality=out.quality;
        if (automatic && !owner) {
            source.texture=true;
            // Retry only a failed allocation, never a submitted picture.
            if (SUCCEEDED(Open(source,true))) owner->autoTexture=true;
            else {
                bindUnavailable=true;
                source.texture=false;
            }
        }
        if (owner && owner->autoTexture) f.texture=source.texture=true;
        TRY(Select(source,f.texture || f.upload));
    }
    if (f.timing) QueryPerformanceCounter(&t1);
    if (!direct && !f.texture) TRY(Load(input,mgr,f));
    if (f.timing) QueryPerformanceCounter(&t2);
    HANDLE handle=owner->handle;
    MemoryBarrier();
    SUNXI_VE_ENC_SUBMIT_IN req{map.MappingId, qp, ULONG(out.profile != 66),
                                out.profile == 100 ? SUNXI_VE_ENC_NV12_HIGH_PROFILE : 0u, 0};
    const bool discontinuity=MFGetAttributeUINT32(input,MFSampleExtension_Discontinuity,FALSE)!=0;
    // RATE resets the per-handle reference and HRD budget. Restart with
    // parameter sets on that very picture without losing either DMA slot.
    const bool modeChange=owner->cbr!=out.cbr;
    const bool resetRate=modeChange || (out.cbr && (activeBps!=out.bps || discontinuity)) ||
                         (out.vui && !activeGop);
    // Compare successive accepted formats. Changing spacing starts an
    // IDR without resetting the rate budget or reconfiguring DMA slots.
    if (discontinuity || forceKey || resetRate || activeGop!=out.gop) position=0;
    if (activeBps!=out.bps || discontinuity || modeChange) debt=0;
    if (modeChange) req.Qp=qp=26;
    const bool predicted=position!=0;
    UINT gop=intraOnly ? 1u : out.gop;
    // An IDR is the reference of its whole GOP. Give it a better QP.
    const bool reference=gop>1 && !predicted;
    if (reference && out.bps && !out.cbr) req.Qp=qp>2 ? qp-2 : 0;
    if (out.jpeg) {
        // Only the worker touches the mapped quality. SetValue may
        // already describe the following frame when this one starts.
        if (f.texture && owner->jpegQuality!=out.quality) {
            SUNXI_VE_ENC_JPEG_QUALITY_IN update{owner->maps[0].MappingId,out.quality,0};
            static_assert(sizeof(update)==16,"JPEG quality ABI");
            DWORD returned=0;
            if (!DeviceIoControl(handle,IOCTL_SUNXI_VE_ENC_JPEG_QUALITY,&update,sizeof(update),
                                 nullptr,0,&returned,nullptr))
                return HRESULT_FROM_WIN32(GetLastError());
            if (returned) return E_UNEXPECTED;
            owner->jpegQuality=out.quality;
        }
        req.Qp=f.texture ? 0u : out.quality;
        req.Cabac=0;
        req.Flags=f.texture ? 0u : SUNXI_VE_ENC_JPEG;
    }
    if (out.hevc && !f.texture) req.Flags |= SUNXI_VE_ENC_HEVC;
    if (f.scan) req.Flags |= SUNXI_VE_ENC_SCAN_RESERVE;
    if (gop>1) req.Flags |= predicted ? SUNXI_VE_ENC_P_FRAME : SUNXI_VE_ENC_GOP_START;
    SUNXI_VE_ENC_NV12_OUT reply{};
    DWORD got = 0;
    if (resetRate) {
        // An all-zero RATE disables kernel padding and HRD for VBR.
        SUNXI_VE_ENC_RATE_IN rate{};
        if (out.cbr) rate={out.bps,out.num,out.den};
        else if (out.vui) rate={0,out.num,out.den};
        if (!DeviceIoControl(handle,IOCTL_SUNXI_VE_ENC_RATE,&rate,sizeof(rate),nullptr,0,&got,nullptr))
            return HRESULT_FROM_WIN32(GetLastError());
        owner->cbr=out.cbr;
    }
    const auto submit=[&]() -> HRESULT {
    if (f.texture) {
        TRY(SubmitTexture(input,mgr,f,req,reply));
    } else if (owner->coded) {
        SUNXI_VE_ENC_NV12_IN nv{f.w,f.h,f.w,map.InputBytes,req.Qp,req.Cabac,req.Flags};
        if (f.inplace) {
            const ULONG capacity=map.InputBytes>map.BitstreamCapacity ? map.InputBytes : map.BitstreamCapacity;
            if (!DeviceIoControl(handle,IOCTL_SUNXI_VE_ENC_APP_INPLACE,&nv,sizeof(nv),
                                 owner->coded.get(),DWORD(sizeof(reply)+capacity),&got,nullptr))
                return HRESULT_FROM_WIN32(GetLastError());
        } else {
            memcpy(owner->raw.get(),&nv,sizeof(nv));
            if (!DeviceIoControl(handle,IOCTL_SUNXI_VE_ENC_APP_NV12,
                                 owner->raw.get(),DWORD(sizeof(nv)+map.InputBytes),
                                 owner->coded.get(),DWORD(sizeof(reply)+map.BitstreamCapacity),&got,nullptr))
                return HRESULT_FROM_WIN32(GetLastError());
        }
        if (got<sizeof(reply)) return E_UNEXPECTED;
        memcpy(&reply,owner->coded.get(),sizeof(reply));
        if (reply.BitstreamBytes!=got-sizeof(reply)) return E_UNEXPECTED;
    } else {
        if (!DeviceIoControl(handle, IOCTL_SUNXI_VE_ENC_SUBMIT, &req,sizeof(req),&reply,sizeof(reply),&got,nullptr))
            return HRESULT_FROM_WIN32(GetLastError());
        if (got!=sizeof(reply)) return E_UNEXPECTED;
    }
    return CheckPicture(reply,map.BitstreamCapacity);
    };
    HRESULT sent=submit();
    // A 4K reference needs 14 MB more. Without an IOMMU that may not exist
    // in one piece, but the stream is still valid with IDR pictures only.
    if (sent==HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES) && reference && (f.w>1920 || f.h>1088)) {
        intraOnly=true;
        gop=1;
        req.Flags&=~SUNXI_VE_ENC_GOP_START;
        reply={};
        sent=submit();
    }
    TRY(sent);
    activeBps=out.bps;
    activeGop=out.gop;
    if (f.timing) QueryPerformanceCounter(&t3);
    const DWORD bytes = reply.BitstreamBytes;
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> bits;
    TRY(MFCreateSample(&sample));
    if (f.texture) TRY(sample->SetUINT32(SUNXI_VE_DIRECT_TEXTURE,TRUE));
    if (direct || (f.texture && !owner->autoTexture) || f.upload) {
        if (f.outputQueue) {
            constexpr DWORD page=SUNXI_VE_ENC_QUEUE_PAGE;
            cursor[index]=((streamOffset+bytes+page-1u)&~(page-1u))+page;
            TRY(sample->SetUINT32(SUNXI_VE_OUTPUT_QUEUE,TRUE));
        }
        bits.Attach(new(std::nothrow) DmaBuffer(owner.Get(),index,bytes,streamOffset));
        if (!bits) return E_OUTOFMEMORY;
        reservation.Attach(lookahead.Detach());
        if (reservation) {
            index^=1u;
            map=owner->maps[index];
        }
    } else {
        TRY(MFCreateMemoryBuffer(bytes,&bits));
        BYTE *dst;
        TRY(bits->Lock(&dst,nullptr,nullptr));
        memcpy(dst,reinterpret_cast<const BYTE *>(static_cast<ULONG_PTR>(map.BitstreamVa)),bytes);
        bits->Unlock();
        TRY(bits->SetCurrentLength(bytes));
    }
    TRY(sample->AddBuffer(bits.Get()));
    TRY(sample->SetSampleTime(time));
    TRY(sample->SetSampleDuration(duration));
    TRY(sample->SetUINT32(MFSampleExtension_CleanPoint, !predicted));
    if (f.timing) {
        QueryPerformanceCounter(&t4);
        const SunxiVeTiming timing{UINT64(t1.QuadPart-t0.QuadPart),UINT64(t2.QuadPart-t1.QuadPart),
                                   UINT64(t3.QuadPart-t2.QuadPart),UINT64(t4.QuadPart-t3.QuadPart)};
        TRY(sample->SetBlob(SUNXI_VE_TIMING,reinterpret_cast<const BYTE *>(&timing),sizeof(timing)));
    }
    if (++position>=gop) position=0;
    if (discontinuity)
        TRY(sample->SetUINT32(MFSampleExtension_Discontinuity,TRUE));
    if (out.bps && !out.cbr) {
        const double fps = double(f.num)/f.den, target = out.bps / (8*fps);
        debt = fmax(-target*fps, fmin(target*fps, debt + bytes - target));
        // The size of an IDR says little about the P pictures after it.
        // They return its extra bytes over half a second.
        if (!reference) {
            const double budget = fmax(0.25*target, fmin(2*target, target - 2*debt/fps));
            const double limit = gop>1 ? 3 : 6;
            const double step = fmax(-limit, fmin(limit, round(6*log2(bytes/budget))));
            // Below 10 a picture only grows.
            qp = ULONG(fmax(10.0, fmin(51.0, qp + step)));
        }
    }
    *result = sample.Detach();
    return S_OK;
}
